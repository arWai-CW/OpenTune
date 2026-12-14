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
    const std::optional<HumanizeRoll>& roll, const PitchCurveSnapshot* resetCurve)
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

    if (resetCurve) {
        pitch.segments = resetCurve->getCorrectionSegments();
        return pitch;
    }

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
        NoteCorrectionParams correctionParams;
        correctionParams.sourcePitchRatio = static_cast<float>(pitch.settings.getPitchRatio());
        correctionParams.followGlobalRetuneSpeed = retune;
        PitchCorrectionSegment::ParameterSnapshot explicitParams;
        explicitParams.retuneSpeed = retune;
        explicitParams.vibratoDepth = depth;
        explicitParams.vibratoRate = rate;
        explicitParams.pitchDriftScale = drift;
        correctionParams.explicitParameters = explicitParams;
        curve->applyCorrectionToRanges(pitch.notes, spans, correctionParams);
    }
    pitch.segments = curve->copyCorrectionSegments();
    return pitch;
}

} // namespace

class StandaloneHarmonyHumanize::EditAction final : public UndoAction {
public:
    struct Change {
        std::uint64_t id;
        ContentKey key;
        double beforeStart;
        double afterStart;
        std::optional<Baseline> beforeBaseline;
        std::optional<Baseline> afterBaseline;
        std::optional<PitchShiftEditState> beforePitch;
        std::optional<PitchShiftEditState> afterPitch;
        bool exactCurveReset;
    };

    EditAction(OpenTuneAudioProcessor& processor, StandaloneArrangement::TrackIdentity track,
               std::weak_ptr<Baselines> baselines, std::vector<Change> changes, juce::String description)
        : processor_(processor), track_(track), baselines_(std::move(baselines)),
          changes_(std::move(changes)), description_(std::move(description)) {}

    juce::String getDescription() const override { return description_; }
    void undo() override { tryReplay(true); }
    void redo() override { tryReplay(false); }

    bool dependsOnContent(ContentKey key) const override
    {
        return std::any_of(changes_.begin(), changes_.end(), [key](const auto& change) { return change.key == key; });
    }

    bool replayStructure(UndoReplayState& state, bool) const override
    {
        if (state.trackIdentities.count(track_) == 0)
            return false;
        return std::all_of(changes_.begin(), changes_.end(), [&](const auto& change) {
            const auto found = state.placements.find(change.id);
            return found != state.placements.end() && found->second.active
                && found->second.ownerTrackIdentity == track_;
        });
    }

    bool tryReplay(bool undo) override
    {
        auto* arrangement = processor_.getStandaloneArrangement();
        if (!arrangement)
            return false;
        const int track = arrangement->findTrackIndexByIdentity(track_);
        if (track < 0)
            return false;

        struct PitchChange {
            ContentKey key;
            PitchShiftEditState before;
            PitchShiftEditState after;
        };
        std::vector<PitchChange> pitches;
        std::vector<StandaloneArrangement::PlacementMove> moves;
        for (const auto& change : changes_) {
            const double expectedStart = undo ? change.afterStart : change.beforeStart;
            const double targetStart = undo ? change.beforeStart : change.afterStart;
            Placement placement;
            if (!arrangement->getPlacementById(track, change.id, placement) || placement.contentKey != change.key)
                return false;
            if (expectedStart != targetStart) {
                if (placement.timelineStartSeconds != expectedStart)
                    return false;
                moves.push_back({track, track, change.id, targetStart});
            }

            const auto& expectedPitch = undo ? change.afterPitch : change.beforePitch;
            const auto& targetPitch = undo ? change.beforePitch : change.afterPitch;
            if (!targetPitch)
                continue;
            const auto live = processor_.getContentSnapshot(change.key);
            if (!live || !live->pitchCurve || live->pitchShiftSettings != expectedPitch->settings)
                return false;
            auto notes = live->notes;
            if (!replayVibrato(notes, expectedPitch->notes, targetPitch->notes))
                return false;
            pitches.push_back({change.key,
                {live->pitchShiftSettings, live->notes, live->pitchCurve->getCorrectionSegments()},
                {targetPitch->settings, std::move(notes), targetPitch->segments}});
        }

        std::size_t applied = 0;
        const auto rollback = [&] {
            while (applied > 0) {
                const auto& pitch = pitches[--applied];
                processor_.applyContentPitchShiftState(pitch.key, pitch.before);
            }
        };
        for (const auto& pitch : pitches) {
            if (!processor_.applyContentPitchShiftState(pitch.key, pitch.after)) {
                rollback();
                return false;
            }
            ++applied;
        }
        if (arrangement->applyPlacementMoves(moves) == StandaloneArrangement::PlacementMoveResult::Rejected) {
            rollback();
            return false;
        }

        if (const auto baselines = baselines_.lock())
            for (const auto& change : changes_) {
                auto baseline = undo ? change.beforeBaseline : change.afterBaseline;
                if (!baseline) {
                    baselines->erase(change.id);
                    continue;
                }
                if (change.afterPitch) {
                    baseline->lastCurve.reset();
                    if (change.exactCurveReset)
                        if (const auto live = processor_.getContentSnapshot(change.key))
                            baseline->lastCurve = live->pitchCurve;
                } else if (const auto entry = baselines->find(change.id); entry != baselines->end()) {
                    baseline->lastCurve = entry->second.lastCurve;
                }
                baselines->insert_or_assign(change.id, std::move(*baseline));
            }
        return true;
    }

private:
    OpenTuneAudioProcessor& processor_;
    StandaloneArrangement::TrackIdentity track_;
    std::weak_ptr<Baselines> baselines_;
    std::vector<Change> changes_;
    juce::String description_;
};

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
        const auto entry = baselines_->find(placement.placementId);
        available |= entry != baselines_->end() && entry->second.key == placement.contentKey;
    });
    return available;
}

bool StandaloneHarmonyHumanize::apply(int track, bool reset)
{
    auto* arrangement = processor_.getStandaloneArrangement();
    if (!arrangement)
        return false;
    const auto identity = arrangement->getTrackIdentity(track);
    if (identity == 0)
        return false;

    const auto uses = contentUses(*arrangement);
    std::optional<HumanizeRoll> roll;
    if (!reset)
        roll.emplace(static_cast<std::uint64_t>(juce::Random::getSystemRandom().nextInt64()));

    struct Timing {
        std::size_t change;
        double start;
        double duration;
    };
    std::vector<EditAction::Change> changes;
    std::vector<Timing> timing;
    forEachPlacement(*arrangement, track, [&](const Placement& placement) {
        const auto snapshot = processor_.getContentSnapshot(placement.contentKey);
        const auto entry = baselines_->find(placement.placementId);
        std::optional<Baseline> before;
        std::optional<Baseline> after;
        if (entry == baselines_->end()) {
            if (reset || uses.at(placement.contentKey) != 1 || !snapshot || !isTuned(*snapshot))
                return;
            after = Baseline{placement.contentKey, placement.timelineStartSeconds, placement.timelineStartSeconds,
                {snapshot->notes.begin(), snapshot->notes.end()}, snapshot->pitchCurve, snapshot->pitchCurve};
        } else {
            if (entry->second.key != placement.contentKey)
                return;
            before = after = entry->second;
        }

        auto& baseline = *after;
        if (!reset && placement.timelineStartSeconds != baseline.lastStart)
            baseline.start = baseline.lastStart = placement.timelineStartSeconds;
        if (placement.timelineStartSeconds == baseline.lastStart)
            timing.push_back({changes.size(), baseline.start, placement.durationSeconds});

        const bool exactCurveReset = snapshot && baseline.curve
            && snapshot->pitchCurve == baseline.lastCurve.lock()
            && snapshot->notes.size() == baseline.vibrato.size()
            && std::equal(snapshot->notes.begin(), snapshot->notes.end(), baseline.vibrato.begin(),
                [](const Note& note, const TrackedVibrato& tracked) {
                    return tracked.matchesLast(note);
                });
        EditAction::Change change{placement.placementId, placement.contentKey,
            placement.timelineStartSeconds, placement.timelineStartSeconds,
            std::move(before), std::nullopt, std::nullopt, std::nullopt, exactCurveReset};
        if (uses.at(placement.contentKey) == 1 && snapshot && snapshot->pitchCurve) {
            change.afterPitch = rollPitch(*snapshot, placement, baseline.vibrato, roll,
                reset && exactCurveReset ? baseline.curve.get() : nullptr);
            if (change.afterPitch)
                change.beforePitch = PitchShiftEditState{snapshot->pitchShiftSettings, snapshot->notes,
                    snapshot->pitchCurve->getCorrectionSegments()};
        }
        if (!reset)
            change.afterBaseline = std::move(after);
        changes.push_back(std::move(change));
    });

    std::sort(timing.begin(), timing.end(), [&](const Timing& a, const Timing& b) {
        return std::tie(a.start, changes[a.change].id) < std::tie(b.start, changes[b.change].id);
    });
    if (!timing.empty()) {
        const double earliest = timing.front().start;
        double phraseEnd = earliest;
        std::uint64_t phrase = changes[timing.front().change].id;
        for (const auto& clip : timing) {
            auto& change = changes[clip.change];
            if (clip.start - phraseEnd > 0.006)
                phrase = change.id;
            phraseEnd = std::max(phraseEnd, clip.start + clip.duration);
            change.afterStart = humanizedStart(clip.start, roll, phrase, earliest);
            if (change.afterBaseline)
                change.afterBaseline->lastStart = change.afterStart;
        }
    }
    if (changes.empty())
        return false;

    const auto description = reset ? LOC(kResetHarmonyHumanize)
        : canReset(track) ? LOC(kRerollHarmonyHumanize) : LOC(kHarmonyHumanize);
    auto action = std::make_unique<EditAction>(processor_, identity, baselines_, std::move(changes), description);
    if (!action->tryReplay(false))
        return false;
    processor_.getUndoManager().addAction(std::move(action));
    processor_.notifyPlacementChanged();
    return true;
}

} // namespace OpenTune::Harmony
