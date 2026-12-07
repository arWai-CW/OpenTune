#include "StandaloneHarmonyHumanize.h"
#include "HarmonyHumanize.h"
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
    const std::vector<Note>& baseline, const std::shared_ptr<const PitchCurveSnapshot>& baselineCurve,
    const std::optional<HumanizeRoll>& roll)
{
    PitchShiftEditState pitch{live.pitchShiftSettings, baseline, {}};
    const auto& grid = *live.timeGrid;
    const double clipStart = grid.tauForward(placement.clipInSeconds);
    const double clipEnd = clipStart + placement.durationSeconds;
    bool changed = false;
    for (std::size_t index = 0; index < pitch.notes.size(); ++index) {
        auto& note = pitch.notes[index];
        if (!note.isVoiced)
            continue;
        const double outputDuration = std::min(clipEnd, grid.tauForward(note.endTime))
            - std::max(clipStart, grid.tauForward(note.startTime));
        const auto vibrato = humanizedVibrato({note.vibratoDepth, note.vibratoRate}, roll,
            std::min(note.endTime - note.startTime, outputDuration), placement.placementId, index);
        changed |= vibrato.depth != note.vibratoDepth || vibrato.rate != note.vibratoRate;
        note.vibratoDepth = vibrato.depth;
        note.vibratoRate = vibrato.rate;
    }
    if (!changed) {
        if (live.pitchCurve == baselineCurve)
            return std::nullopt;
        pitch.segments = baselineCurve->getCorrectionSegments();
        return pitch;
    }

    using Parameters = std::tuple<float, float, float, float>;
    std::map<Parameters, std::vector<F0FrameRange>> ranges;
    for (const auto& segment : baselineCurve->getCorrectionSegments()) {
        if (segment.source != Segment::Source::NoteBased)
            continue;
        const auto& p = segment.parameterSnapshot;
        ranges[{p.retuneSpeed, p.vibratoDepth, p.vibratoRate, p.pitchDriftScale}]
            .push_back({segment.startFrame, segment.endFrame});
    }
    auto curve = PitchCurve::fromSnapshot(baselineCurve);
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
    const auto found = tracks_.find(arrangement->getTrackIdentity(track));
    if (found == tracks_.end())
        return false;
    bool available = false;
    forEachPlacement(*arrangement, track, [&](const Placement& placement) {
        const auto entry = found->second.find(placement.placementId);
        available |= entry != found->second.end() && entry->second.key == placement.contentKey;
    });
    return available;
}

bool StandaloneHarmonyHumanize::apply(int track, bool reset)
{
    auto* arrangement = processor_.getStandaloneArrangement();
    if (!arrangement)
        return false;
    const auto identity = arrangement->getTrackIdentity(track);
    if (identity == 0 || (reset && tracks_.count(identity) == 0))
        return false;

    const auto uses = contentUses(*arrangement);
    auto& saved = tracks_[identity];
    std::optional<HumanizeRoll> roll;
    if (!reset)
        roll.emplace(static_cast<std::uint64_t>(juce::Random::getSystemRandom().nextInt64()));

    struct Timing {
        Placement placement;
        Baseline* baseline;
    };
    std::vector<Timing> timing;
    bool pitchChanged = false;
    forEachPlacement(*arrangement, track, [&](const Placement& placement) {
        const auto snapshot = processor_.getContentSnapshot(placement.contentKey);
        auto entry = saved.find(placement.placementId);
        if (entry == saved.end()) {
            if (reset || uses.at(placement.contentKey) != 1 || !snapshot || !isTuned(*snapshot))
                return;
            entry = saved.emplace(placement.placementId, Baseline{placement.contentKey,
                placement.timelineStartSeconds, placement.timelineStartSeconds, snapshot->notes,
                snapshot->pitchCurve, snapshot->pitchCurve, snapshot->notesRevision}).first;
        }
        auto& baseline = entry->second;
        if (baseline.key != placement.contentKey)
            return;

        if (placement.timelineStartSeconds == baseline.lastStart)
            timing.push_back({placement, &baseline});

        if (uses.at(placement.contentKey) != 1 || !snapshot || !snapshot->pitchCurve
            || snapshot->notesRevision != baseline.lastNotesRevision
            || snapshot->pitchCurve != baseline.lastCurve.lock())
            return;
        const auto pitch = rollPitch(*snapshot, placement, baseline.notes, baseline.curve, roll);
        if (pitch && processor_.applyContentPitchShiftState(placement.contentKey, *pitch)) {
            const auto updated = processor_.getContentSnapshot(placement.contentKey);
            baseline.lastNotesRevision = updated->notesRevision;
            baseline.lastCurve = updated->pitchCurve;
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
    if (reset || saved.empty())
        tracks_.erase(identity);
    if (pitchChanged || moved == StandaloneArrangement::PlacementMoveResult::Applied) {
        processor_.getUndoManager().clearRedo();
        processor_.notifyPlacementChanged();
        return true;
    }
    return false;
}

} // namespace OpenTune::Harmony
