#include "StandaloneVocalAlignment.h"

#include "TimingAlignmentPreview.h"
#include "VocalAlignmentFeatures.h"
#include "Editor/ConfirmDialogContent.h"
#include "PluginProcessor.h"
#include "StandaloneArrangement.h"
#include "Utils/AppLogger.h"
#include "Utils/LocalizationManager.h"
#include "Utils/TimeGridEditAction.h"

#include <array>
#include <exception>
#include <set>

namespace OpenTune {
namespace {

struct Clip
{
    StandaloneArrangement::TrackIdentity track;
    StandaloneArrangement::Placement placement;
    std::shared_ptr<const EditableContentSnapshot> snapshot;
    ContentTimelineProjection projection;
};

TimingOutputRange outputRange(const ContentTimelineProjection& projection)
{
    return {projection.contentStartSeconds, projection.contentStartSeconds + projection.contentDurationSeconds};
}

std::vector<Clip> loadTrack(OpenTuneAudioProcessor& processor, int track, bool selectedOnly)
{
    const auto* arrangement = processor.getStandaloneArrangement();
    if (!arrangement || track < 0 || track >= arrangement->getNumTracks())
        return {};
    const auto identity = arrangement->getTrackIdentity(track);
    const auto selection = selectedOnly ? arrangement->getSelectedPlacements()
                                        : std::set<StandaloneArrangement::PlacementSelectionKey>{};
    const bool useSelection = std::any_of(selection.begin(), selection.end(),
        [track](const auto& item) { return item.trackId == track; });
    std::vector<Clip> clips;
    for (int i = 0; i < arrangement->getNumPlacements(track); ++i) {
        StandaloneArrangement::Placement placement;
        if (!arrangement->getPlacementByIndex(track, i, placement) || !placement.isValid()
            || (useSelection && selection.count({track, placement.placementId, identity}) == 0))
            continue;
        auto snapshot = processor.getContentSnapshot(placement.contentKey);
        if (!snapshot || !snapshot->audioBuffer || !snapshot->timeGrid || snapshot->timeGrid->empty())
            continue;
        auto projection = standaloneTimingProjection(*snapshot->timeGrid, placement.timelineStartSeconds,
                                                      placement.clipInSeconds, placement.durationSeconds);
        clips.push_back({identity, std::move(placement), std::move(snapshot), projection});
    }
    return clips;
}

std::vector<TimingOutputRange> protectSiblings(OpenTuneAudioProcessor& processor, const Clip& clip,
                                              const TimeGridSnapshot& grid)
{
    std::vector<TimingOutputRange> protectedRanges;
    const auto* arrangement = processor.getStandaloneArrangement();
    for (int track = 0; track < arrangement->getNumTracks(); ++track) {
        const auto identity = arrangement->getTrackIdentity(track);
        for (int index = 0; index < arrangement->getNumPlacements(track); ++index) {
            StandaloneArrangement::Placement placement;
            if (!arrangement->getPlacementByIndex(track, index, placement) || !placement.isValid()
                || placement.contentKey != clip.placement.contentKey
                || (identity == clip.track && placement.placementId == clip.placement.placementId))
                continue;
            protectedRanges.push_back(outputRange(standaloneTimingProjection(grid, placement.timelineStartSeconds,
                placement.clipInSeconds, placement.durationSeconds)));
        }
    }
    return protectedRanges;
}

bool unchanged(OpenTuneAudioProcessor& processor, const Clip& clip)
{
    const auto* arrangement = processor.getStandaloneArrangement();
    if (!arrangement)
        return false;
    StandaloneArrangement::Placement placement;
    const auto track = arrangement->findTrackIndexByIdentity(clip.track);
    if (track < 0 || !arrangement->getPlacementById(track, clip.placement.placementId, placement)
        || placement.contentKey != clip.placement.contentKey
        || placement.clipInSeconds != clip.placement.clipInSeconds
        || placement.timelineStartSeconds != clip.placement.timelineStartSeconds
        || placement.durationSeconds != clip.placement.durationSeconds)
        return false;
    const auto snapshot = processor.getContentSnapshot(placement.contentKey);
    return snapshot && snapshot->audioRevision == clip.snapshot->audioRevision
        && snapshot->audioBuffer == clip.snapshot->audioBuffer
        && snapshot->timeGridRevision == clip.snapshot->timeGridRevision;
}

auto findChange(std::vector<TimeGridChange>& changes, ContentKey key)
{
    return std::find_if(changes.begin(), changes.end(), [key](const auto& change) { return change.key == key; });
}

VocalAlignmentInput featuresFor(const Clip& clip)
{
    return {*clip.snapshot->audioBuffer, clip.snapshot->audioSampleRate, *clip.snapshot->timeGrid, clip.projection};
}

struct Target
{
    Clip clip;
    size_t guide = 0;
    std::vector<TimingOutputRange> protectedRanges;
    TimingCorrespondences analysis;
    std::array<TimingAlignment, 10> probes;

    TimingAlignment plan(const TimeGridSnapshot& grid, double strength,
                         const std::vector<TimingOutputRange>& ranges) const
    {
        return planVocalAlignment(analysis, grid, clip.projection, strength, ranges);
    }
};

} // namespace

StandaloneVocalAlignment::StandaloneVocalAlignment(OpenTuneAudioProcessor& processor, juce::Component& parent)
    : processor_(processor), parent_(parent)
{
}

StandaloneVocalAlignment::~StandaloneVocalAlignment()
{
    masterReference.clear();
    preview_.reset();
    worker_.reset();
}

bool StandaloneVocalAlignment::hasAudio(int track) const
{
    return !loadTrack(processor_, track, false).empty();
}

void StandaloneVocalAlignment::align(int targetTrack, int guideTrack)
{
    if (running_ || preview_ || targetTrack == guideTrack)
        return;
    auto guides = loadTrack(processor_, guideTrack, false);
    auto clips = loadTrack(processor_, targetTrack, true);
    const auto title = LOC(kAlignTimingToReference);
    if (clips.empty() || guides.empty()) {
        ConfirmDialogContent::showMessage(&parent_, title, LOC(kNoTimingClips));
        return;
    }

    std::vector<Target> targets;
    for (auto& clip : clips) {
        auto ranges = protectSiblings(processor_, clip, *clip.snapshot->timeGrid);
        targets.push_back({std::move(clip), 0, std::move(ranges), {}, {}});
    }

    if (!worker_)
        worker_ = std::make_unique<juce::ThreadPool>(1);
    running_ = true;
    const juce::WeakReference<StandaloneVocalAlignment> safe(this);
    worker_->addJob([safe, title, count = clips.size(), guides = std::move(guides), targets = std::move(targets)]() mutable {
        juce::StringArray diagnostics;
        size_t aligned = 0;
        try {
            for (auto& target : targets) {
                std::vector<ContentTimelineProjection> projections;
                for (const auto& guide : guides)
                    projections.push_back(guide.placement.contentKey == target.clip.placement.contentKey
                        ? ContentTimelineProjection{} : guide.projection);
                const char* rejection = nullptr;
                const auto chosen = firstMatchingTimingGuide(target.clip.projection, projections,
                    maximumVocalAnalysisSeconds, [&](size_t guide) {
                        target.analysis = analyzeVocalAlignment(featuresFor(target.clip), featuresFor(guides[guide]));
                        for (size_t i = 0; i < target.probes.size(); ++i)
                            target.probes[i] = target.plan(*target.clip.snapshot->timeGrid,
                                static_cast<double>(i + 1) / target.probes.size(), target.protectedRanges);
                        const auto& tight = target.probes.back();
                        if (tight.alreadyAligned)
                            ++aligned;
                        if (!rejection)
                            rejection = tight.rejection;
                        return tight.alreadyAligned || std::any_of(target.probes.begin(), target.probes.end(),
                            [](const auto& plan) { return plan.grid != nullptr; });
                    });
                if (chosen)
                    target.guide = *chosen;
                else if (rejection)
                    diagnostics.add(target.clip.placement.name + ": " + rejection);
            }
        } catch (const std::exception& error) {
            AppLogger::warn("Timing alignment: " + juce::String(error.what()));
            diagnostics.add("Analysis could not finish; see the OpenTune log.");
            targets.clear();
        }
        targets.erase(std::remove_if(targets.begin(), targets.end(), [](const auto& target) {
            return std::none_of(target.probes.begin(), target.probes.end(),
                [](const auto& result) { return result.grid != nullptr; });
        }), targets.end());

        juce::MessageManager::callAsync([safe, title, count, aligned, diagnostics = std::move(diagnostics),
                                      guides = std::move(guides), targets = std::move(targets)]() mutable {
            if (safe == nullptr)
                return;
            safe->running_ = false;
            if (targets.empty()) {
                if (aligned == count)
                    ConfirmDialogContent::showMessage(&safe->parent_, title,
                        LOC(kTimingAlreadyAligned));
                else
                    ConfirmDialogContent::showDiagnostic(&safe->parent_, title, LOC_RAW("No reliable timing changes."),
                                                        diagnostics.joinIntoString("\n"));
                return;
            }

            auto detail = LOC(kTimingStrengthInstructions);
            if (count != targets.size())
                detail += "\n" + Loc::format(LOC_RAW("{0} selected clips have no safe alignment and will be skipped."),
                                              juce::String(static_cast<int>(count - targets.size())));
            const auto inputs = std::make_shared<const std::vector<Target>>(std::move(targets));
            std::vector<TimingPreviewRow> rows;
            for (size_t i = 0; i < inputs->size(); ++i) {
                const auto& target = (*inputs)[i];
                const auto label = target.clip.placement.name + " @ "
                    + juce::String(target.clip.placement.timelineStartSeconds, 2) + " s";
                rows.push_back({label, target.probes, [inputs, i](double strength) {
                    const auto& input = (*inputs)[i];
                    return input.plan(*input.clip.snapshot->timeGrid, strength, input.protectedRanges);
                }});
            }
            safe->preview_ = std::make_unique<TimingAlignmentPreview>(safe->parent_, title, detail,
                                                                     std::move(rows), safe->lastStrength_);
            safe->preview_->show([safe, title, inputs, guides = std::move(guides)](std::vector<TimingPreviewChoice> choices) {
                if (safe == nullptr)
                    return;
                safe->preview_.reset();
                const auto stale = [&] {
                    ConfirmDialogContent::showMessage(&safe->parent_, title,
                        LOC_RAW("A clip or the reference changed. Run timing alignment again."));
                };
                std::vector<TimeGridChange> changes;
                int lastStrength = 0;
                for (size_t i = 0; i < choices.size(); ++i) {
                    const auto& choice = choices[i];
                    if (!choice.grid)
                        continue;
                    const auto& target = (*inputs)[i];
                    auto& processor = safe->processor_;
                    if (!unchanged(processor, target.clip) || !unchanged(processor, guides[target.guide])) {
                        stale();
                        return;
                    }
                    const auto key = target.clip.placement.contentKey;
                    const auto previous = findChange(changes, key);
                    const auto& grid = previous == changes.end() ? target.clip.snapshot->timeGrid : previous->after;
                    const auto ranges = protectSiblings(processor, target.clip, *grid);
                    auto combined = target.plan(*grid, choice.strengthPercent / 100.0, ranges);
                    if (!combined.grid || !preservesTimingAudioInRange(*choice.grid, *combined.grid,
                                                                       outputRange(target.clip.projection))) {
                        stale();
                        return;
                    }
                    if (previous == changes.end())
                        changes.push_back({key, grid, std::move(combined.grid)});
                    else
                        previous->after = std::move(combined.grid);
                    lastStrength = choice.strengthPercent;
                }
                if (!changes.empty()) {
                    if (safe->processor_.commitTimeGridEdits(changes, title))
                        safe->lastStrength_ = lastStrength;
                    else
                        stale();
                }
            });
        });
    });
}

void StandaloneVocalAlignment::restore(int targetTrack)
{
    if (running_ || preview_)
        return;
    const auto title = LOC(kRestoreOriginalTiming);
    std::vector<TimeGridChange> changes;
    for (const auto& clip : loadTrack(processor_, targetTrack, true)) {
        const auto key = clip.placement.contentKey;
        const auto previous = findChange(changes, key);
        const auto& grid = previous == changes.end() ? clip.snapshot->timeGrid : previous->after;
        const auto range = outputRange(clip.projection);
        auto restored = restoreOriginalTimingInRange(*grid, range, protectSiblings(processor_, clip, *grid));
        if (!restored)
            continue;
        if (previous == changes.end())
            changes.push_back({key, grid, std::move(restored)});
        else
            previous->after = std::move(restored);
    }
    if (changes.empty() || !processor_.commitTimeGridEdits(changes, title))
        ConfirmDialogContent::showMessage(&parent_, title, LOC(kNoTimingRestore));
}

} // namespace OpenTune
