#include "StandaloneHarmonyHumanize.h"
#include "PluginProcessor.h"
#include "StandaloneArrangement.h"

#include <optional>
#include <tuple>

namespace OpenTune::Harmony {
namespace {

using Placement = StandaloneArrangement::Placement;
using Segment = PitchCorrectionSegment;

bool isTuned(const EditableContentSnapshot& snapshot)
{
    return snapshot.hasUsableOriginalF0() && !snapshot.notes.empty()
        && std::any_of(snapshot.pitchCurve->getCorrectionSegments().begin(),
                       snapshot.pitchCurve->getCorrectionSegments().end(),
                       [](const Segment& segment) { return segment.source == Segment::Source::NoteBased; });
}

template <typename Visit>
void forEachPlacement(const StandaloneArrangement& arrangement, int track, Visit visit)
{
    const auto count = arrangement.getNumPlacements(track);
    for (int index = 0; index < count; ++index) {
        Placement placement;
        if (arrangement.getPlacementByIndex(track, index, placement))
            visit(placement);
    }
}

std::map<ContentKey, int> contentUses(const StandaloneArrangement& arrangement)
{
    std::map<ContentKey, int> counts;
    for (int track = 0; track < arrangement.getNumTracks(); ++track)
        forEachPlacement(arrangement, track, [&](const Placement& placement) { ++counts[placement.contentKey]; });
    return counts;
}

std::optional<PitchShiftEditState> rollPitch(const EditableContentSnapshot& live, const Placement& placement,
    std::vector<TrackedVibrato>& tracked,
    const std::optional<HumanizeRoll>& roll)
{
    if (live.notes.size() != tracked.size())
        return std::nullopt;
    PitchShiftEditState pitch{live.pitchShiftSettings, live.notes, {}};
    const auto& grid = *live.timeGrid;
    const double clipStart = grid.tauForward(placement.clipInSeconds);
    const double clipEnd = clipStart + placement.durationSeconds;
    bool changed = false;
    for (std::size_t index = 0; index < pitch.notes.size(); ++index) {
        auto& note = pitch.notes[index];
        const double outputDuration = std::min(clipEnd, grid.tauForward(note.endTime))
            - std::max(clipStart, grid.tauForward(note.startTime));
        changed |= tracked[index].apply(note, roll,
            std::min(note.endTime - note.startTime, outputDuration), placement.placementId, index);
    }
    if (!changed)
        return std::nullopt;

    using Parameters = std::tuple<float, float, float, float>;
    std::map<Parameters, std::vector<F0FrameRange>> ranges;
    for (const auto& segment : live.pitchCurve->getCorrectionSegments()) {
        if (segment.source != Segment::Source::NoteBased)
            continue;
        const auto& p = segment.parameterSnapshot;
        ranges[{p.retuneSpeed, p.vibratoDepth, p.vibratoRate, p.pitchDriftScale}]
            .push_back({segment.startFrame, segment.endFrame});
    }
    auto curve = PitchCurve::fromSnapshot(live.pitchCurve);
    for (const auto& [params, spans] : ranges) {
        const auto [retune, depth, rate, drift] = params;
        curve->applyCorrectionToRanges(pitch.notes, spans, static_cast<float>(pitch.settings.getPitchRatio()),
                                       retune, depth, rate, drift);
    }
    pitch.segments = curve->copyCorrectionSegments();
    return pitch;
}

} // namespace

bool StandaloneHarmonyHumanize::canApply(int track) const
{
    const auto* arrangement = processor_.getStandaloneArrangement();
    if (!arrangement || arrangement->getNumPlacements(track) == 0)
        return false;
    const auto uses = contentUses(*arrangement);
    bool available = false;
    forEachPlacement(*arrangement, track, [&](const Placement& placement) {
        if (!available && uses.at(placement.contentKey) == 1) {
            const auto snapshot = processor_.getContentSnapshot(placement.contentKey);
            available = snapshot && isTuned(*snapshot);
        }
    });
    return available;
}

bool StandaloneHarmonyHumanize::canReset(int track) const
{
    const auto* arrangement = processor_.getStandaloneArrangement();
    if (!arrangement)
        return false;
    bool available = false;
    forEachPlacement(*arrangement, track, [&](const Placement& placement) {
        const auto entry = baselines_.find(placement.placementId);
        available |= entry != baselines_.end() && entry->second.key == placement.contentKey;
    });
    return available;
}

bool StandaloneHarmonyHumanize::apply(int track, bool reset)
{
    auto* arrangement = processor_.getStandaloneArrangement();
    if (!arrangement)
        return false;
    if (arrangement->getTrackIdentity(track) == 0)
        return false;

    const auto uses = contentUses(*arrangement);
    std::optional<HumanizeRoll> roll;
    if (!reset)
        roll.emplace(static_cast<std::uint64_t>(juce::Random::getSystemRandom().nextInt64()));

    struct Timing {
        Placement placement;
        Baseline* baseline;
    };
    std::vector<Timing> timing;
    std::vector<std::uint64_t> resetIds;
    bool pitchChanged = false;
    forEachPlacement(*arrangement, track, [&](const Placement& placement) {
        const auto snapshot = processor_.getContentSnapshot(placement.contentKey);
        auto entry = baselines_.find(placement.placementId);
        if (entry == baselines_.end()) {
            if (reset || uses.at(placement.contentKey) != 1 || !snapshot || !isTuned(*snapshot))
                return;
            const std::vector<TrackedVibrato> vibrato(snapshot->notes.begin(), snapshot->notes.end());
            entry = baselines_.emplace(placement.placementId, Baseline{placement.contentKey,
                placement.timelineStartSeconds, placement.timelineStartSeconds, vibrato}).first;
        }
        auto& baseline = entry->second;
        if (baseline.key != placement.contentKey)
            return;

        if (reset)
            resetIds.push_back(placement.placementId);
        else if (placement.timelineStartSeconds != baseline.lastStart)
            baseline.start = baseline.lastStart = placement.timelineStartSeconds;
        if (placement.timelineStartSeconds == baseline.lastStart)
            timing.push_back({placement, &baseline});

        if (uses.at(placement.contentKey) != 1 || !snapshot || !snapshot->pitchCurve)
            return;
        auto tracked = baseline.vibrato;
        const auto pitch = rollPitch(*snapshot, placement, tracked, roll);
        if (pitch && processor_.applyContentPitchShiftState(placement.contentKey, *pitch)) {
            baseline.vibrato = std::move(tracked);
            pitchChanged = true;
        }
    });

    std::sort(timing.begin(), timing.end(), [](const Timing& a, const Timing& b) {
        return std::tie(a.baseline->start, a.placement.placementId)
             < std::tie(b.baseline->start, b.placement.placementId);
    });
    std::vector<StandaloneArrangement::PlacementMove> moves;
    if (!timing.empty()) {
        const double earliest = timing.front().baseline->start;
        double phraseEnd = earliest;
        std::uint64_t phrase = timing.front().placement.placementId;
        for (const auto& clip : timing) {
            const double start = clip.baseline->start;
            if (start - phraseEnd > 0.006)
                phrase = clip.placement.placementId;
            phraseEnd = std::max(phraseEnd, start + clip.placement.durationSeconds);
            moves.push_back({track, track, clip.placement.placementId, humanizedStart(start, roll, phrase, earliest)});
        }
    }
    const auto moved = arrangement->applyPlacementMoves(moves);
    if (moved == StandaloneArrangement::PlacementMoveResult::Applied)
        for (std::size_t i = 0; i < moves.size(); ++i)
            timing[i].baseline->lastStart = moves[i].newTimelineStartSeconds;
    for (auto id : resetIds)
        baselines_.erase(id);
    if (pitchChanged || moved == StandaloneArrangement::PlacementMoveResult::Applied) {
        processor_.getUndoManager().clearRedo();
        processor_.notifyPlacementChanged();
        return true;
    }
    return false;
}

} // namespace OpenTune::Harmony
