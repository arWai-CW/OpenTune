#include "UI/PianoRollComponent.h"

#include "Content/ContentEditCommands.h"
#include "Reference/PitchReferenceSnapshot.h"
#include "UI/PianoRoll/PianoRollToolHandler.h"
#include "Utils/LocalizationManager.h"

#include <algorithm>
#include <cmath>

namespace OpenTune {

PianoRollComponent::AutoTuneApplyResult PianoRollComponent::tuneToPitchReference()
{
    if (contentCommands_ == nullptr || editedContentKey_.domainKind != DomainKind::ARAAudioModification)
        return { AutoTuneApplyStatus::NoContent };

    const auto snapshot = readEditedSnapshot();
    if (snapshot == nullptr || snapshot->originalF0State != OriginalF0State::Ready
        || !snapshot->hasUsableOriginalF0())
        return { AutoTuneApplyStatus::OriginalF0NotReady };

    if (pitchReferences_.empty())
        return { AutoTuneApplyStatus::NoAnalyzedReferencePitch };

    std::vector<F0FrameRange> ranges;
    const auto selection = toolHandler_->collectSelectedFrameRanges(snapshot.get());
    for (const auto& [start, end] : selection.ranges)
        ranges.push_back({start, end});
    if (ranges.empty())
        ranges.push_back({0, static_cast<int>(snapshot->pitchCurve->size())});

    auto plan = planPitchReferenceCorrection(
        {activeContentProjection(), snapshot->timeGrid, snapshot->pitchCurve,
         static_cast<float>(snapshot->pitchShiftSettings.getPitchRatio()), snapshot->notes},
        pitchReferences_, ranges);
    if (!plan.hasClipOverlap)
        return { AutoTuneApplyStatus::NoReferenceClipOverlap };
    if (!plan.hasVoicedOverlap)
        return { AutoTuneApplyStatus::NoVoicedReferenceOverlap };
    if (plan.segments.empty())
        return { AutoTuneApplyStatus::NoChange };

    std::vector<ContentEditRangeFrames> affected;
    affected.reserve(plan.segments.size());
    for (const auto& segment : plan.segments)
        affected.push_back({segment.startFrame, segment.endFrame});
    auto edit = contentCommands_->commitNotesAndSegmentsUndoableInRanges(
        editedContentKey_, {}, std::move(plan.segments), affected, {}, LOC(kTuneToPitchReference));
    if (edit.snapshot == nullptr)
        return { AutoTuneApplyStatus::NoContent };

    applyCommittedContentEditSync(edit.snapshot);
    pendingUndoDescription_ = {};
    return { AutoTuneApplyStatus::Applied };
}

PianoRollComponent::AutoTuneApplyResult PianoRollComponent::moveTuneToPitchReference()
{
    if (contentCommands_ == nullptr || editedContentKey_.domainKind != DomainKind::ARAAudioModification)
        return { AutoTuneApplyStatus::NoContent };

    const auto snapshot = readEditedSnapshot();
    if (snapshot == nullptr || snapshot->originalF0State != OriginalF0State::Ready
        || !snapshot->hasUsableOriginalF0())
        return { AutoTuneApplyStatus::OriginalF0NotReady };

    if (pitchReferences_.empty())
        return { AutoTuneApplyStatus::NoAnalyzedReferencePitch };

    std::vector<F0FrameRange> selectionRanges;
    const auto selection = toolHandler_->collectSelectedFrameRanges(snapshot.get());
    for (const auto& [start, end] : selection.ranges)
        selectionRanges.push_back({start, end});
    if (selectionRanges.empty())
        selectionRanges.push_back({0, static_cast<int>(snapshot->pitchCurve->size())});

    const auto autoTuneParams = getCurrentAutoTuneParams();
    auto notePlan = planPitchReferenceNoteCorrection(
        {activeContentProjection(), snapshot->timeGrid, snapshot->pitchCurve,
         static_cast<float>(snapshot->pitchShiftSettings.getPitchRatio()), snapshot->notes},
        pitchReferences_, selectionRanges, autoTuneParams.retuneSpeed);
    if (!notePlan.hasClipOverlap)
        return { AutoTuneApplyStatus::NoReferenceClipOverlap };
    if (!notePlan.hasVoicedOverlap)
        return { AutoTuneApplyStatus::NoVoicedReferenceOverlap };
    if (notePlan.plans.empty())
        return { AutoTuneApplyStatus::NoChange };

    // 音符拓撲不變，只有參數/音高偏移：N = 各被改音符的秒區（舊新相同），
    // 寫區 = 各被改音符的精確幀體（planner 內會擴展到交接區與手工段）。
    std::vector<std::size_t> changedPositions;
    std::vector<NoteRangeSeconds> noteRanges;
    changedPositions.reserve(notePlan.plans.size());
    noteRanges.reserve(notePlan.plans.size());
    for (const auto& plan : notePlan.plans) {
        changedPositions.push_back(plan.noteIndex);
        const auto& note = notePlan.notes[plan.noteIndex];
        noteRanges.push_back({note.startTime, note.endTime});
    }

    const auto ranges = ContentEditCommands::noteFrameRanges(
        *snapshot->pitchCurve, notePlan.notes, changedPositions);
    if (ranges.empty()) {
        // 無曲線寫區（極端短音）：純音符提交。
        auto edit = contentCommands_->commitNotesAndSegmentsUndoableInRanges(
            editedContentKey_, notePlan.notes, {}, {}, noteRanges,
            LOC(kMoveTuneToPitchReference));
        if (edit.snapshot == nullptr)
            return { AutoTuneApplyStatus::NoContent };
        applyCommittedContentEditSync(edit.snapshot);
        pendingUndoDescription_ = {};
        return { AutoTuneApplyStatus::Applied };
    }

    // shiftManualWithPitchMoves=true：被移動音符內的既有手動修正段（HandDraw/
    // LineAnchor）隨音符 pitchOffset 變化整體平移——planner 在重算前先平移
    // （跨界段在 span 邊界切分，見 ContentPatchGeometry.h 的
    // collectNotePitchShiftSpans/shiftManualCorrectionSegments，該機制本就
    // 為本功能預留），避免手畫線與音符目標音高脫節，保留混用體驗。
    auto correction = ContentEditCommands::planNoteCorrectionInRanges(
        *snapshot, notePlan.notes, ranges, noteRanges, autoTuneParams,
        /*preserveManualOutsideEdits=*/false, nullptr,
        /*shiftManualWithPitchMoves=*/true);
    if (!correction)
        return { AutoTuneApplyStatus::NoChange };

    std::vector<ContentEditRangeFrames> writes;
    writes.reserve(correction->writes.size());
    for (const auto& write : correction->writes)
        writes.push_back({write.startFrame, write.endFrameExclusive});
    auto edit = contentCommands_->commitNotesAndSegmentsUndoableInRanges(
        editedContentKey_, std::move(notePlan.notes), std::move(correction->segments),
        writes, noteRanges, LOC(kMoveTuneToPitchReference), correction->joinAt);
    if (edit.snapshot == nullptr)
        return { AutoTuneApplyStatus::NoContent };

    applyCommittedContentEditSync(edit.snapshot);
    pendingUndoDescription_ = {};
    return { AutoTuneApplyStatus::Applied };
}

} // namespace OpenTune
