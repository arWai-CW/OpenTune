#include "Utils/DrawNoteEdit.h"
#include "Utils/NoteDraftEdit.h"
#include "Utils/PitchUtils.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

#include "TestAssert.h"

namespace {

using namespace OpenTune;

Note makeNote(double start, double end, float pitch)
{
    Note note;
    note.startTime = start;
    note.endTime = end;
    note.pitch = pitch;
    note.originalPitch = pitch;
    note.pitchOffset = 0.25f;
    note.retuneSpeed = 0.42f;
    note.vibratoDepth = 0.11f;
    note.vibratoRate = 5.3f;
    note.pitchDriftScale = 0.8f;
    note.dirty = true;
    return note;
}

Note makeDrawnNote(double start, double end, float pitch)
{
    Note note;
    note.startTime = start;
    note.endTime = end;
    note.pitch = pitch;
    note.originalPitch = pitch;
    note.retuneSpeed = 0.42f;
    note.vibratoDepth = 0.11f;
    note.vibratoRate = 5.3f;
    note.dirty = true;
    return note;
}

bool near(float left, float right)
{
    return OpenTune::TestSupport::nearlyEqual(left, right, 0.001);
}

bool sameNote(const Note& left, const Note& right)
{
    return left.startTime == right.startTime
        && left.endTime == right.endTime
        && near(left.pitch, right.pitch)
        && near(left.originalPitch, right.originalPitch)
        && near(left.pitchOffset, right.pitchOffset)
        && near(left.retuneSpeed, right.retuneSpeed)
        && near(left.vibratoDepth, right.vibratoDepth)
        && near(left.vibratoRate, right.vibratoRate)
        && near(left.pitchDriftScale, right.pitchDriftScale)
        && near(left.outputGainDb, right.outputGainDb)
        && left.isVoiced == right.isVoiced
        && left.dirty == right.dirty
        && left.eq == right.eq;
}

bool sameNotes(const std::vector<Note>& left, const std::vector<Note>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (!sameNote(left[index], right[index]))
            return false;
    }
    return true;
}

EditableContentSnapshot makeSnapshot(std::vector<Note> notes = {})
{
    EditableContentSnapshot snapshot;
    snapshot.notesRevision = 12;
    snapshot.notes = std::move(notes);
    return snapshot;
}

DrawNoteEditInput makeInput(double start, double end, float pitch = 440.0f)
{
    return { start, end, pitch, 0.42f, 0.11f, 5.3f };
}

bool checkNoOverlapAndNoteOnlyPatch()
{
    auto snapshot = makeSnapshot({ makeNote(0.0, 1.0, 220.0f), makeNote(4.0, 5.0, 246.0f) });
    const auto plan = planDrawNoteEdit(snapshot, makeInput(2.0, 3.0), snapshot.notesRevision);
    const std::vector<Note> expected = {
        makeNote(0.0, 1.0, 220.0f),
        makeDrawnNote(2.0, 3.0, 440.0f),
        makeNote(4.0, 5.0, 246.0f)
    };
    return plan.status == DrawNotePlanStatus::Ready
        && !plan.pitchCurveEdited
        && sameNotes(plan.afterNotes, expected)
        && plan.beforePatch.affectedRange.startSeconds == 2.0
        && plan.beforePatch.affectedRange.endSeconds == 3.0
        && plan.beforePatch.afterNotesInRange.empty()
        && sameNotes(plan.afterPatch.afterNotesInRange, { expected[1] });
}

bool checkNoChangeWhenComparedFieldsMatch()
{
    auto existing = makeDrawnNote(2.0, 3.0, 440.0f);
    existing.originalPitch = 220.0f;
    existing.dirty = false;
    const auto snapshot = makeSnapshot({ existing });
    const auto plan = planDrawNoteEdit(snapshot, makeInput(2.0, 3.0), snapshot.notesRevision);

    return plan.status == DrawNotePlanStatus::NoChange
        && plan.afterNotes.size() == 1
        && plan.afterNotes[0].startTime == 2.0
        && plan.afterNotes[0].endTime == 3.0
        && plan.beforePatch.affectedRange.startSeconds == 0.0
        && plan.beforePatch.affectedRange.endSeconds == 0.0
        && plan.beforePatch.afterNotesInRange.empty()
        && plan.afterPatch.affectedRange.startSeconds == 0.0
        && plan.afterPatch.affectedRange.endSeconds == 0.0
        && plan.afterPatch.afterNotesInRange.empty();
}

bool checkOverlapSplitsAndBoundaryContact()
{
    const auto leftPlan = planDrawNoteEdit(
        makeSnapshot({ makeNote(0.0, 3.0, 220.0f) }), makeInput(2.0, 4.0), 12);
    if (!sameNotes(leftPlan.afterNotes, {
            makeNote(0.0, 2.0, 220.0f), makeDrawnNote(2.0, 4.0, 440.0f) }))
        return false;

    const auto rightPlan = planDrawNoteEdit(
        makeSnapshot({ makeNote(3.0, 6.0, 220.0f) }), makeInput(2.0, 4.0), 12);
    if (!sameNotes(rightPlan.afterNotes, {
            makeDrawnNote(2.0, 4.0, 440.0f), makeNote(4.0, 6.0, 220.0f) }))
        return false;

    const auto bothPlan = planDrawNoteEdit(
        makeSnapshot({ makeNote(0.0, 8.0, 220.0f) }), makeInput(2.0, 6.0), 12);
    if (!sameNotes(bothPlan.afterNotes, {
            makeNote(0.0, 2.0, 220.0f),
            makeDrawnNote(2.0, 6.0, 440.0f),
            makeNote(6.0, 8.0, 220.0f) }))
        return false;

    const auto touchingPlan = planDrawNoteEdit(
        makeSnapshot({ makeNote(0.0, 2.0, 220.0f) }), makeInput(2.0, 4.0), 12);
    return sameNotes(touchingPlan.afterNotes, {
            makeNote(0.0, 2.0, 220.0f), makeDrawnNote(2.0, 4.0, 440.0f) })
        && touchingPlan.beforePatch.afterNotesInRange.empty();
}

bool checkPipFallbackAndQuantization()
{
    auto fallback = planDrawNoteEdit(makeSnapshot(), makeInput(1.0, 2.0, 445.0f), 12);
    if (!near(fallback.insertedNote.pitch, 445.0f)
        || !near(fallback.insertedNote.originalPitch, 445.0f)
        || fallback.insertedNote.pitchOffset != 0.0f)
        return false;

    auto unvoicedSnapshot = makeSnapshot();
    unvoicedSnapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(4, 0.0f), std::vector<float>(4, 0.0f),
        std::vector<PitchCorrectionSegment>{}, 1, 1.0);
    const auto unvoiced = planDrawNoteEdit(
        unvoicedSnapshot, makeInput(1.0, 2.0, 445.0f), 12);
    if (!near(unvoiced.insertedNote.pitch, 445.0f)
        || !near(unvoiced.insertedNote.originalPitch, 445.0f)
        || unvoiced.insertedNote.pitchOffset != 0.0f)
        return false;

    auto snapshot = makeSnapshot();
    snapshot.pitchShiftSettings.semitone = 12;
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>{ 0.0f, 440.0f, 440.0f, 660.0f, 880.0f },
        std::vector<float>(5, 0.0f),
        std::vector<PitchCorrectionSegment>{}, 1, 1.0);
    const auto plan = planDrawNoteEdit(snapshot, makeInput(1.0, 5.0, 1320.0f), 12);
    const float targetMidi = PitchUtils::freqToMidi(1320.0f);
    return near(plan.insertedNote.originalPitch, 1320.0f)
        && near(plan.insertedNote.pitch, PitchUtils::midiToFreq(88.0f))
        && near(plan.insertedNote.pitchOffset, targetMidi - 88.0f)
        && near(plan.insertedNote.retuneSpeed, 0.42f)
        && near(plan.insertedNote.vibratoDepth, 0.11f)
        && near(plan.insertedNote.vibratoRate, 5.3f)
        && plan.insertedNote.dirty;
}

bool checkSortedSequenceNormalization()
{
    const auto snapshot = makeSnapshot({ makeNote(0.0, 4.0, 220.0f), makeNote(3.0, 7.0, 246.0f) });
    const auto plan = planDrawNoteEdit(snapshot, makeInput(9.0, 10.0), 12);
    return plan.afterNotes.size() == 3
        && plan.afterNotes[0].startTime == 0.0 && plan.afterNotes[0].endTime == 3.0
        && plan.afterNotes[1].startTime == 3.0 && plan.afterNotes[1].endTime == 7.0
        && plan.afterNotes[2].startTime == 9.0 && plan.afterNotes[2].endTime == 10.0;
}

bool checkPitchRangePlanAndEmptyCurveNotePatch()
{
    auto snapshot = makeSnapshot({ makeNote(1.0, 2.0, 220.0f) });
    std::vector<float> originalF0(40, 440.0f);
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        originalF0, std::vector<float>(40, 0.0f),
        std::vector<PitchCorrectionSegment>{}, 1, 1.0);
    const auto plan = planDrawNoteEdit(snapshot, makeInput(10.0, 12.0, 493.88f), 12);
    const F0Timeline timeline(1, 1.0, 40);
    const auto correction = ContentEditCommands::planNoteCorrectionInRanges(
        snapshot, plan.afterNotes, NoteIndex::build(plan.afterNotes),
        { timeline.rangeForTimes(10.0, 12.0) }, plan.noteRanges, 0.42f);
    if (!plan.pitchCurveEdited
        || plan.affectedRange.startFrame != 10
        || plan.affectedRange.endFrameExclusive != 12
        || !correction
        || correction->segments.size() != 1
        || correction->segments[0].startFrame != 10
        || correction->segments[0].endFrame != 12
        || correction->segments[0].f0Data.size() != 2
        || correction->segments[0].source != PitchCorrectionSegment::Source::NoteBased
        || plan.segmentsToCommit.size() != 1
        || plan.segmentsToCommit[0].startFrame != 10
        || plan.segmentsToCommit[0].endFrame != 12
        || plan.segmentsToCommit[0].f0Data.size() != 2
        || plan.segmentsToCommit[0].source != PitchCorrectionSegment::Source::NoteBased)
        return false;

    // 手工段整体跨过音符帧体：写区扩到整段，段不被切开。
    auto manualSnapshot = snapshot;
    PitchCorrectionSegment manual(
        0, 40, std::vector<float>(40, 440.0f), PitchCorrectionSegment::Source::HandDraw);
    manualSnapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        originalF0, std::vector<float>(40, 0.0f),
        std::vector<PitchCorrectionSegment>{ manual }, 1, 1.0);
    const auto manualPlan = planDrawNoteEdit(
        manualSnapshot, makeInput(10.0, 12.0, 493.88f), 12);
    if (manualPlan.affectedRange.startFrame != 0
        || manualPlan.affectedRange.endFrameExclusive != 40
        || manualPlan.segmentsToCommit.size() != 1
        || manualPlan.segmentsToCommit[0].startFrame != 0
        || manualPlan.segmentsToCommit[0].endFrame != 40
        || manualPlan.segmentsToCommit[0].source != PitchCorrectionSegment::Source::HandDraw)
        return false;

    auto emptyCurveSnapshot = makeSnapshot();
    emptyCurveSnapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>{}, std::vector<float>{}, std::vector<PitchCorrectionSegment>{}, 1, 1.0);
    const auto noteOnly = planDrawNoteEdit(emptyCurveSnapshot, makeInput(10.0, 12.0), 12);
    if (!(!noteOnly.pitchCurveEdited
        && noteOnly.beforePatch.affectedRange.startSeconds == 10.0
        && noteOnly.beforePatch.affectedRange.endSeconds == 12.0
        && noteOnly.afterPatch.afterNotesInRange.size() == 1))
        return false;

    // 音符字段完全相同的重画仍必须重算 F0：锚点/手绘改过曲线后，重画不能 NoChange。
    auto sameNoteSnapshot = makeSnapshot({ makeDrawnNote(2.0, 3.0, 440.0f) });
    sameNoteSnapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(400, 440.0f), std::vector<float>(400, 0.0f),
        std::vector<PitchCorrectionSegment>{
            PitchCorrectionSegment(0, 400, std::vector<float>(400, 440.0f),
                                   PitchCorrectionSegment::Source::LineAnchor) },
        10, 1000.0);
    const auto sameNote = planDrawNoteEdit(sameNoteSnapshot, makeInput(2.0, 3.0), 12);
    const auto sameNoteStale = planDrawNoteEdit(sameNoteSnapshot, makeInput(2.0, 3.0), 13);
    return sameNote.status == DrawNotePlanStatus::Ready
        && sameNote.pitchCurveEdited
        && sameNote.noteRanges.empty()
        && !sameNote.segmentsToCommit.empty()
        && sameNoteStale.status == DrawNotePlanStatus::Ready
        && sameNoteStale.pitchCurveEdited
        && sameNoteStale.noteRanges.empty()
        && !sameNoteStale.segmentsToCommit.empty();
}

bool checkStaleRevision()
{
    const auto plan = planDrawNoteEdit(makeSnapshot(), makeInput(1.0, 2.0), 13);
    return plan.status == DrawNotePlanStatus::StaleRevision;
}

// 新画 [10.6,15.1) 压掉旧音 [15.05,25) 的头：写区来自新音符帧体 [11,16)
//（帧周期 1 秒），N 覆盖旧记录秒区，提交后旧音尾巴 [15.1,25) 逐字段保留。
bool testDrawKeepsTruncatedNeighborTail()
{
    auto snapshot = makeSnapshot({ makeNote(15.05, 25.0, 220.0f) });
    snapshot.pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(40, 440.0f), std::vector<float>(40, 0.0f),
        std::vector<PitchCorrectionSegment>{}, 1, 1.0);
    const auto plan = planDrawNoteEdit(snapshot, makeInput(10.6, 15.1), snapshot.notesRevision);
    if (plan.status != DrawNotePlanStatus::Ready || !plan.pitchCurveEdited)
        return false;
    if (plan.affectedRange.startFrame != 11 || plan.affectedRange.endFrameExclusive != 16)
        return false;
    if (plan.afterNotes.size() != 2)
        return false;
    if (!sameNote(plan.afterNotes[0], makeDrawnNote(10.6, 15.1, 440.0f)))
        return false;
    const Note expectedTail = makeNote(15.1, 25.0, 220.0f);
    if (!sameNote(plan.afterNotes[1], expectedTail))
        return false;
    // N 必须覆盖旧记录 [15.05,25)：提交按 N 替换，尾巴因此按规划值落库而不是丢字段。
    return std::any_of(plan.noteRanges.begin(), plan.noteRanges.end(),
                       [](const NoteRangeSeconds& range) {
                           return range.startSeconds <= 15.05 && range.endSeconds >= 25.0;
                       });
}

bool checkMixDrawNotePrecedence()
{
    using Source = PitchCorrectionSegment::Source;
    auto snapshot = makeSnapshot({makeNote(16.0, 38.0, 220.0f)});
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(1);
    curve->setSampleRate(1.0);
    std::vector<float> f0(64, 220.0f);
    f0[26] = 0.0f;
    curve->setOriginalF0(f0);
    curve->setManualCorrectionRange(5, 28, std::vector<float>(23, 330.0f), Source::HandDraw);
    snapshot.pitchCurve = curve->setManualCorrectionRange(
        28, 49, std::vector<float>(21, 360.0f), Source::LineAnchor);

    auto input = makeInput(23.25, 32.0, 440.0f);
    input.preserveManualOutsideEdits = true;
    const auto plan = planDrawNoteEdit(snapshot, input, 12);
    auto segments = replaceSegmentsInFrameRanges(
        snapshot.pitchCurve->getCorrectionSegments(), plan.segmentsToCommit,
        {plan.affectedRange});
    const auto sourceAt = [](const auto& corrections, int frame) {
        for (const auto& segment : corrections)
            if (segment.startFrame <= frame && frame < segment.endFrame)
                return segment.source;
        return Source::None;
    };
    if (plan.status != DrawNotePlanStatus::Ready || plan.afterNotes.size() != 3
        || sourceAt(segments, 6) != Source::HandDraw
        || sourceAt(segments, 23) != Source::HandDraw
        || sourceAt(segments, 24) != Source::NoteBased
        || sourceAt(segments, 26) != Source::None
        || sourceAt(segments, 31) != Source::NoteBased
        || sourceAt(segments, 32) != Source::LineAnchor
        || sourceAt(segments, 48) != Source::LineAnchor)
        return false;

    curve->replaceCorrectionSegments(segments);
    const auto lineAfter = curve->setManualCorrectionRange(24, 29, std::vector<float>(5, 390.0f), Source::LineAnchor);
    const auto handAfter = curve->setManualCorrectionRange(24, 25, {410.0f}, Source::HandDraw);
    return sourceAt(lineAfter->getCorrectionSegments(), 24) == Source::LineAnchor
        && sourceAt(handAfter->getCorrectionSegments(), 24) == Source::HandDraw
        && sourceAt(handAfter->getCorrectionSegments(), 26) == Source::None
        && sourceAt(handAfter->getCorrectionSegments(), 28) == Source::LineAnchor
        && sourceAt(handAfter->getCorrectionSegments(), 30) == Source::NoteBased;
}

bool checkDisjointTransitionAndDrawWrites()
{
    auto snapshot = makeSnapshot({makeNote(0.0, 0.1, 220.0f), makeNote(0.5, 0.95, 330.0f)});
    snapshot.notes.front().outgoingTransitionSeconds = 0.49;
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    snapshot.pitchCurve = curve.getSnapshot();
    const auto plan = planDrawNoteEdit(snapshot, makeInput(0.8, 0.9, 440.0f), snapshot.notesRevision);
    if (!plan.pitchCurveEdited || plan.writes.size() != 2
        || plan.writes[0].startFrame > 30 || plan.writes[1].endFrameExclusive < 90
        || plan.writes[0].endFrameExclusive >= plan.writes[1].startFrame) {
        std::cerr << "Draw note dropped its own write range when a separate transition was affected\n";
        return false;
    }
    std::cout << "Draw note retains both disjoint correction ranges.\n";
    return true;
}

bool checkMixDisjointNoteChanges()
{
    using Source = PitchCorrectionSegment::Source;
    PitchCurve curve;
    curve.setHopSize(1);
    curve.setSampleRate(1.0);
    curve.setOriginalF0(std::vector<float>(100, 220.0f));
    const auto manual = curve.setManualCorrectionRange(8, 92, std::vector<float>(84, 333.0f), Source::LineAnchor);
    const std::vector<Note> before{
        makeNote(24.0, 32.0, 220.0f), makeNote(42.0, 49.0, 220.0f), makeNote(63.0, 74.0, 220.0f)
    };
    auto after = before;
    after.front().pitchOffset = 2.0f;
    after.back().pitchOffset = 4.0f;
    const auto exactRanges = changedNoteFrameRanges(before, after, F0Timeline{1, 1.0, 100});
    if (exactRanges.size() != 2 || exactRanges[0].startFrame != 24
        || exactRanges[0].endFrameExclusive != 32 || exactRanges[1].startFrame != 63
        || exactRanges[1].endFrameExclusive != 74)
        return false;

    NoteCorrectionParams params;
    params.sourcePitchRatio = 1.0f;
    params.followGlobalRetuneSpeed = 0.42f;
    PitchCorrectionSegment::ParameterSnapshot explicitParams;
    explicitParams.retuneSpeed = 0.42f;
    explicitParams.vibratoDepth = 0.0f;
    explicitParams.vibratoRate = 7.5f;
    explicitParams.pitchDriftScale = 1.0f;
    params.explicitParameters = explicitParams;
    std::vector<std::size_t> allCandidates(after.size());
    for (std::size_t i = 0; i < after.size(); ++i)
        allCandidates[i] = i;
    const auto mix = curve.applyCorrectionToRange(after, allCandidates, 24, 74, params, &exactRanges);
    const auto normal = PitchCurve::fromSnapshot(manual)->applyCorrectionToRange(after, allCandidates, 24, 74, params);
    auto noteOnlyCurve = PitchCurve::fromSnapshot(manual);
    noteOnlyCurve->replaceCorrectionSegments({});
    const auto noteOnly = noteOnlyCurve->applyCorrectionToRange(after, allCandidates, 24, 74, params);
    const auto effectiveAt = [](const PitchCurveSnapshot& snapshot, int frame) {
        float value = -1.0f;
        snapshot.forEachEffectiveF0Span(frame, frame + 1, 1.0f, [&](int, const float* values, int, float gain) {
            value = values[0] * gain;
        });
        return value;
    };
    for (const int frame : {9, 23, 32, 45, 62, 74, 91})
        if (!near(effectiveAt(*mix, frame), 333.0f))
            return false;
    const auto& segments = mix->getCorrectionSegments();
    for (const auto& segment : segments)
        if (segment.source == Source::LineAnchor && segment.baseF0Data != segment.f0Data)
            return false;
    return near(effectiveAt(*mix, 27), effectiveAt(*noteOnly, 27))
        && near(effectiveAt(*mix, 68), effectiveAt(*noteOnly, 68))
        && near(effectiveAt(*normal, 27), 333.0f)
        && near(effectiveAt(*normal, 68), 333.0f);
}

} // namespace

int main()
{
    if (!checkDisjointTransitionAndDrawWrites())
        return 1;
    if (!checkMixDrawNotePrecedence() || !checkMixDisjointNoteChanges()) {
        std::cerr << "Mix note/manual precedence failed\n";
        return 1;
    }
    if (!checkNoOverlapAndNoteOnlyPatch()) {
        std::cerr << "Draw note no-overlap/note-only patch failed\n";
        return 1;
    }
    if (!checkNoChangeWhenComparedFieldsMatch()) {
        std::cerr << "Draw note identical-content NoChange failed\n";
        return 1;
    }
    if (!checkOverlapSplitsAndBoundaryContact()) {
        std::cerr << "Draw note overlap splitting/boundary behavior failed\n";
        return 1;
    }
    if (!checkPipFallbackAndQuantization()) {
        std::cerr << "Draw note PIP construction failed\n";
        return 1;
    }
    if (!checkSortedSequenceNormalization()) {
        std::cerr << "Draw note sequence normalization failed\n";
        return 1;
    }
    if (!checkPitchRangePlanAndEmptyCurveNotePatch()) {
        std::cerr << "Draw note pitch-range/note-only plan failed\n";
        return 1;
    }
    if (!checkStaleRevision()) {
        std::cerr << "Draw note stale revision check failed\n";
        return 1;
    }
    if (!testDrawKeepsTruncatedNeighborTail()) {
        std::cerr << "Draw note truncated neighbour tail check failed\n";
        return 1;
    }
    return 0;
}
