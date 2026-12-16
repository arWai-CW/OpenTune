#include "../Source/PluginProcessor.h"

#include <algorithm>
#include <iostream>

namespace {

using namespace OpenTune;
using Status = OpenTuneAudioProcessor::NoteDraftCommitStatus;

Note makeNote(double start, double end, float pitch)
{
    Note note;
    note.startTime = start;
    note.endTime = end;
    note.pitch = pitch;
    note.originalPitch = pitch;
    return note;
}

bool expect(bool condition, const char* message)
{
    if (!condition)
        std::cerr << message << '\n';
    return condition;
}

bool runTransactions()
{
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto& repository = *processor.getStandaloneContentRepository();
    auto& history = processor.getUndoManager();
    const auto key = repository.createClip();
    const auto otherKey = repository.createClip();
    const std::vector<Note> original{
        makeNote(0.125, 0.375, 220.0f),
        makeNote(0.625, 0.875, 330.0f),
        makeNote(1.125, 1.375, 440.0f)
    };
    repository.findClip(key)->applyNotes(original);
    repository.findClip(otherKey)->applyNotes({makeNote(2.125, 2.375, 550.0f)});
    const auto initial = processor.getContentSnapshot(key);

    auto changed = original;
    changed[1].pitch = 660.0f;
    changed[1].endTime = 0.9375;
    auto result = processor.commitNoteBasedCorrectionDraft(key, initial->notesRevision, changed, {}, NoteGeneratorParams{}, "Change draft");
    if (!expect(result.status == Status::Applied && history.size() == 1
                    && result.contentSnapshot->notes[1].pitch == 660.0f
                    && result.contentSnapshot->notes[1].endTime == 0.9375
                    && result.contentSnapshot->notes.front().startTime == original.front().startTime
                    && result.contentSnapshot->notes.back().endTime == original.back().endTime,
                "Draft modification must commit one scoped transaction"))
        return false;

    const auto changedSnapshot = result.contentSnapshot;
    auto staleWorking = original;
    staleWorking[0].pitch = 880.0f;
    result = processor.commitNoteBasedCorrectionDraft(key, initial->notesRevision, staleWorking, {}, NoteGeneratorParams{}, "Stale draft");
    if (!expect(result.status == Status::StaleRevision && history.size() == 1
                    && result.contentSnapshot->notesRevision == changedSnapshot->notesRevision
                    && result.contentSnapshot->notes[0].pitch == original[0].pitch
                    && result.contentSnapshot->notes[1].pitch == 660.0f,
                "Stale draft must return current content and preserve committed notes"))
        return false;

    // A newer edit of a different content key changes the editing context.
    const auto otherBefore = processor.getContentSnapshot(otherKey);
    auto otherWorking = otherBefore->notes;
    otherWorking[0].pitch = 770.0f;
    result = processor.commitNoteBasedCorrectionDraft(otherKey, otherBefore->notesRevision, otherWorking, {}, NoteGeneratorParams{}, "Other content");
    if (!expect(result.status == Status::Applied && history.size() == 2,
                "Second content must have an independent transaction"))
        return false;
    history.undo();
    history.undo();
    if (!expect(processor.getContentSnapshot(key)->notes[1].pitch == original[1].pitch
                    && processor.getContentSnapshot(key)->notes[1].endTime == original[1].endTime
                    && processor.getContentSnapshot(otherKey)->notes[0].pitch == 550.0f,
                "Undo must retain each transaction's original content key"))
        return false;
    const auto undone = processor.getContentSnapshot(key);
    result = processor.commitNoteBasedCorrectionDraft(key, undone->notesRevision, undone->notes, {}, NoteGeneratorParams{}, "Unchanged after undo");
    if (!expect(result.status == Status::NoChange && history.size() == 2,
                "NoChange after undo must preserve the redo branch"))
        return false;
    history.redo();
    history.redo();
    return expect(processor.getContentSnapshot(key)->notes[1].pitch == 660.0f
                      && processor.getContentSnapshot(otherKey)->notes[0].pitch == 770.0f,
                  "Redo must restore each original content independently");
}

bool runCorrectionDraftTransaction()
{
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto& repository = *processor.getStandaloneContentRepository();
    auto& history = processor.getUndoManager();
    const auto key = repository.createClip();
    auto* clip = repository.findClip(key);
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(256);
    curve->setSampleRate(44100.0);
    curve->setOriginalF0(std::vector<float>(128, 220.0f));
    clip->applyPitchCurve(std::move(curve));
    clip->applyNotes({makeNote(0.125, 0.375, 220.0f)});
    const auto baseline = processor.getContentSnapshot(key);
    auto working = baseline->notes;
    working[0].pitchOffset = 3.0f;

    auto external = baseline->notes;
    external[0].pitch = 330.0f;
    const auto newer = processor.commitNoteBasedCorrectionDraft(key, baseline->notesRevision, external, {}, NoteGeneratorParams{}, "External edit");
    const auto* expectedUndo = history.peekUndo();
    const NoteGeneratorParams params;
    const F0FrameRange range{0, 128};
    const auto stale = processor.commitNoteBasedCorrectionDraft(
        key, baseline->notesRevision, working, {range}, params, "Old pitch draft");
    if (!expect(stale.status == Status::StaleRevision
                    && stale.contentSnapshot->notes[0].pitch == 330.0f
                    && stale.contentSnapshot->pitchRevision == newer.contentSnapshot->pitchRevision
                    && history.peekUndo() == expectedUndo && history.size() == 1,
                "A full correction draft must preserve the newer edit and its history"))
        return false;

    history.undo();
    const auto undone = processor.getContentSnapshot(key);
    const auto* expectedRedo = history.peekRedo();
    const auto unchanged = processor.commitNoteBasedCorrectionDraft(
        key, undone->notesRevision, undone->notes, {range}, params, "Unchanged pitch draft");
    if (!expect(unchanged.status == Status::NoChange
                    && history.cursor() == 0 && history.peekRedo() == expectedRedo,
                "An unchanged correction draft must preserve redo"))
        return false;

    const auto applied = processor.commitNoteBasedCorrectionDraft(
        key, undone->notesRevision, working, {range}, params, "Pitch draft");
    if (!expect(applied.status == Status::Applied && history.size() == 1
                    && applied.contentSnapshot->notes[0].pitchOffset == 3.0f
                    && !applied.contentSnapshot->pitchCurve->getCorrectionSegments().empty(),
                "A current correction draft must commit notes and segments in one action"))
        return false;
    history.undo();
    const auto restored = processor.getContentSnapshot(key);
    if (!expect(restored->notes[0].pitchOffset == 0.0f
                    && restored->pitchCurve->getCorrectionSegments().empty(),
                "Correction undo must restore notes and segments together"))
        return false;
    history.redo();
    return expect(processor.getContentSnapshot(key)->notes[0].pitchOffset == 3.0f,
                  "Correction redo must restore the committed draft");
}

bool runInsertionAndDeletionTransactions()
{
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto& repository = *processor.getStandaloneContentRepository();
    auto& history = processor.getUndoManager();
    const auto key = repository.createClip();
    const std::vector<Note> original{
        makeNote(0.125, 0.375, 220.0f),
        makeNote(0.625, 0.875, 330.0f)
    };
    repository.findClip(key)->applyNotes(original);

    const auto initial = processor.getContentSnapshot(key);
    auto inserted = initial->notes;
    inserted.push_back(makeNote(1.125, 1.375, 440.0f));
    auto result = processor.commitNoteBasedCorrectionDraft(key, initial->notesRevision, inserted, {}, NoteGeneratorParams{}, "Insert draft note");
    if (!expect(result.status == Status::Applied && result.contentSnapshot->notes.size() == 3
                    && history.size() == 1,
                "Draft insertion must commit as one transaction"))
        return false;

    history.undo();
    if (!expect(processor.getContentSnapshot(key)->notes.size() == 2,
                "Draft insertion undo must remove the inserted note"))
        return false;
    history.redo();
    const auto afterInsert = processor.getContentSnapshot(key);
    if (!expect(afterInsert->notes.size() == 3 && afterInsert->notes.back().pitch == 440.0f,
                "Draft insertion redo must restore the inserted note"))
        return false;

    auto deleted = afterInsert->notes;
    deleted.erase(deleted.begin() + 1);
    result = processor.commitNoteBasedCorrectionDraft(key, afterInsert->notesRevision, deleted, {}, NoteGeneratorParams{}, "Delete draft note");
    if (!expect(result.status == Status::Applied && result.contentSnapshot->notes.size() == 2
                    && result.contentSnapshot->notes[1].pitch == 440.0f && history.size() == 2,
                "Draft deletion must commit the remaining notes as one transaction"))
        return false;

    history.undo();
    if (!expect(processor.getContentSnapshot(key)->notes.size() == 3
                    && processor.getContentSnapshot(key)->notes[1].pitch == 330.0f,
                "Draft deletion undo must restore the removed note"))
        return false;
    history.redo();
    const auto afterDelete = processor.getContentSnapshot(key);
    return expect(afterDelete->notes.size() == 2 && afterDelete->notes[1].pitch == 440.0f,
                  "Draft deletion redo must retain the remaining notes");
}

bool runMixAutoSnapScope()
{
    using Source = PitchCorrectionSegment::Source;
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    PitchCurve curve;
    curve.setHopSize(1);
    curve.setSampleRate(128.0);
    curve.setOriginalF0(std::vector<float>(64, 220.0f));
    curve.setManualCorrectionRange(0, 20, std::vector<float>(20, 220.0f), Source::NoteBased);
    curve.setManualCorrectionRange(20, 40, std::vector<float>(20, 350.0f), Source::LineAnchor);
    EditableContentSnapshot snapshot;
    snapshot.pitchCurve = curve.setManualCorrectionRange(
        40, 64, std::vector<float>(24, 220.0f), Source::NoteBased);
    snapshot.notes = {makeNote(10.0 / 128, 20.0 / 128, 220.0f),
                      makeNote(20.0 / 128, 40.0 / 128, 220.0f),
                      makeNote(40.0 / 128, 50.0 / 128, 220.0f)};
    const auto commands = processor.getContentCommands();
    const auto snapOuterNotes = commands->planAutoSnap(
        snapshot, std::vector<std::size_t>{0, 2}, ScaleSnapConfig{}, NoteGeneratorParams{}, true);
    const auto snapDrawnNote = commands->planAutoSnap(
        snapshot, std::vector<std::size_t>{1}, ScaleSnapConfig{}, NoteGeneratorParams{}, true);
    using SnapStatus = ContentAutoSnapPlan::Status;
    // 上游 6c6ce7e3 刻意移除了 no-op 短路：覆盖段的存在不证明 F0 等于目标，
    // Snap 一律 Commit 重算（对齐上游 testSnapRecomputesEvenWhenStoredFieldsMatch）。
    // 关键是写区语义：snap 目标之间的手绘段不被重算波及，snap 目标上的手绘段被替换。
    if (!expect(snapOuterNotes.status == SnapStatus::Commit && snapOuterNotes.correction.curve,
                "Snapping aligned notes still commits (coverage does not prove correctness)")
        || !expect(snapDrawnNote.status == SnapStatus::Commit && snapDrawnNote.correction.curve,
                   "Snapping the drawn note must commit"))
        return false;

    const auto& outerSegments = snapOuterNotes.correction.curve->getCorrectionSegments();
    const auto& drawnSegments = snapDrawnNote.correction.curve->getCorrectionSegments();
    return expect(std::any_of(outerSegments.begin(), outerSegments.end(), [](const auto& segment) {
                      return segment.source == Source::LineAnchor && segment.startFrame == 20
                          && segment.endFrame == 40 && segment.f0Data == std::vector<float>(20, 350.0f);
                  }), "Snapping the outer notes must preserve the drawing between them")
        && expect(std::none_of(drawnSegments.begin(), drawnSegments.end(), [](const auto& segment) {
                      return segment.source == Source::LineAnchor && segment.startFrame < 40 && segment.endFrame > 20;
                  })
                  && std::any_of(drawnSegments.begin(), drawnSegments.end(), [](const auto& segment) {
                      return segment.source == Source::NoteBased && segment.startFrame == 20 && segment.endFrame == 40;
                  }), "A drawing on the selected note must be replaced by Snap");
}

bool runMixParameterUndoRestoresLineBase()
{
    using Source = PitchCorrectionSegment::Source;
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto& repository = *processor.getStandaloneContentRepository();
    const auto key = repository.createClip();
    auto* clip = repository.findClip(key);
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(1);
    curve->setSampleRate(128.0);
    curve->setOriginalF0(std::vector<float>(512, 220.0f));
    std::vector<float> line(448);
    for (std::size_t i = 0; i < line.size(); ++i)
        line[i] = 300.0f + static_cast<float>(i);
    curve->setManualCorrectionRange(1, 449, line, Source::LineAnchor);
    clip->applyPitchCurve(std::move(curve));
    clip->applyNotes({makeNote(240.0 / 128, 265.0 / 128, 220.0f)});

    const auto before = processor.getContentSnapshot(key);
    const auto edit = processor.editSelectedNoteParameter(
        key, {0}, before->notesRevision, AudioEditingScheme::ParameterId::RetuneSpeed,
        0.8f, 0.15f, "Mix Retune", true);
    if (!expect(edit.changed && edit.contentSnapshot && !edit.affectedRanges.empty(),
                "The parameter edit must commit a curve change"))
        return false;

    const auto segmentAt = [](const PitchCurveSnapshot& snapshot, int frame) -> const PitchCorrectionSegment* {
        for (const auto& segment : snapshot.getCorrectionSegments()) {
            if (segment.startFrame <= frame && frame < segment.endFrame)
                return &segment;
        }
        return nullptr;
    };
    const auto drawingMatches = [&](const PitchCurveSnapshot& snapshot, int frame) {
        const auto* segment = segmentAt(snapshot, frame);
        if (segment == nullptr || segment->source != Source::LineAnchor)
            return false;
        const auto offset = static_cast<std::size_t>(frame - segment->startFrame);
        return offset < segment->baseF0Data.size()
            && segment->baseF0Data[offset] == line[static_cast<std::size_t>(frame - 1)];
    };
    constexpr int editedFrame = 247;
    const auto& edited = *edit.contentSnapshot->pitchCurve;
    const auto* replacement = segmentAt(edited, editedFrame);
    if (!expect(replacement != nullptr && replacement->source == Source::NoteBased
                    && drawingMatches(edited, 239) && drawingMatches(edited, 265),
                "The parameter edit must replace only the drawing inside the selected note"))
        return false;

    const auto* action = processor.getUndoManager().undo();
    const auto restored = processor.getContentSnapshot(key);
    return expect(action != nullptr && drawingMatches(*restored->pitchCurve, editedFrame),
                  "Undo must restore the drawing's base frequency at its original frame");
}

// Reset Drawn Pitch / Reset All 的核心语义：音符未变化（plan.changedPositions 为空）时，
// 显式 manualReplacementRanges 仍会清除目标音符帧区内的手绘/线锚段并重建 NoteBased，
// 帧区外的手工部分裁断保留。两种 preserveManualOutsideEdits 模式都必须成立。
bool runDrawnPitchReset(bool preserveManualOutsideEdits)
{
    using Source = PitchCorrectionSegment::Source;
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto& repository = *processor.getStandaloneContentRepository();
    auto& history = processor.getUndoManager();
    const auto key = repository.createClip();
    auto* clip = repository.findClip(key);
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(1);
    curve->setSampleRate(128.0);
    curve->setOriginalF0(std::vector<float>(512, 220.0f));
    // 跨越写区左界的手工段，跨出的左半必须保留。
    curve->setManualCorrectionRange(0, 60, std::vector<float>(60, 400.0f), Source::LineAnchor);
    // 完全落在音符帧区内的手工段，必须被清除。
    curve->setManualCorrectionRange(90, 120, std::vector<float>(30, 420.0f), Source::HandDraw);
    // 跨越写区右界的手工段，跨出的右半必须保留。
    curve->setManualCorrectionRange(240, 280, std::vector<float>(40, 440.0f), Source::LineAnchor);
    clip->applyPitchCurve(std::move(curve));
    clip->applyNotes({makeNote(50.0 / 128, 150.0 / 128, 220.0f),
                      makeNote(150.0 / 128, 250.0 / 128, 220.0f)});

    const auto baseline = processor.getContentSnapshot(key);
    // 目标音符帧区合并为 [50, 250)；音符原样传入（pitch == originalPitch，无变化）。
    const std::vector<F0FrameRange> replacement{{50, 250}};
    const auto result = processor.commitNoteBasedCorrectionDraft(
        key, baseline->notesRevision, baseline->notes, replacement, NoteGeneratorParams{},
        "Reset Drawn Pitch", preserveManualOutsideEdits, nullptr, &replacement);
    if (!expect(result.status == Status::Applied && history.size() == 1,
                preserveManualOutsideEdits
                    ? "DrawnPitch reset must commit even with unchanged notes (mix mode)"
                    : "DrawnPitch reset must commit even with unchanged notes (legacy mode)"))
        return false;

    const auto& segments = result.contentSnapshot->pitchCurve->getCorrectionSegments();
    const auto manualAt = [&](int frame) {
        for (const auto& segment : segments)
            if (segment.startFrame <= frame && frame < segment.endFrame && isManualCorrectionSource(segment.source))
                return true;
        return false;
    };
    const auto noteBasedAt = [&](int frame, float* value = nullptr) {
        for (const auto& segment : segments) {
            if (segment.startFrame <= frame && frame < segment.endFrame && segment.source == Source::NoteBased) {
                if (value != nullptr) {
                    const auto offset = static_cast<std::size_t>(frame - segment.startFrame);
                    *value = offset < segment.f0Data.size() ? segment.f0Data[offset] : 0.0f;
                }
                return true;
            }
        }
        return false;
    };

    bool ok = true;
    ok &= expect(!manualAt(95) && !manualAt(110),
                 preserveManualOutsideEdits
                     ? "Manual segment inside the note frames must be cleared (mix mode)"
                     : "Manual segment inside the note frames must be cleared (legacy mode)");
    ok &= expect(manualAt(30),
                 preserveManualOutsideEdits
                     ? "Manual segment outside the note frames must survive, left of the edit range (mix mode)"
                     : "Manual segment outside the note frames must survive, left of the edit range (legacy mode)");
    ok &= expect(manualAt(270),
                 preserveManualOutsideEdits
                     ? "Manual segment outside the note frames must survive, right of the edit range (mix mode)"
                     : "Manual segment outside the note frames must survive, right of the edit range (legacy mode)");
    ok &= expect(!manualAt(50) && !manualAt(60) && !manualAt(240),
                 "Manual pieces overlapping the note frames must not survive inside the write range");
    float value = 0.0f;
    ok &= expect(noteBasedAt(100, &value) && value > 0.0f,
                 preserveManualOutsideEdits
                     ? "NoteBased correction must be regenerated inside the cleared frames (mix mode)"
                     : "NoteBased correction must be regenerated inside the cleared frames (legacy mode)");
    // 跨界手工段在写区内的帧须由生成的 NoteBased 覆盖（生成段在这些帧不得为零洞）。
    value = 0.0f;
    ok &= expect(noteBasedAt(245, &value) && value > 0.0f,
                 "The boundary-crossing manual piece inside the write range must be regenerated");
    ok &= expect(result.contentSnapshot->notes[0].pitchOffset == 0.0f
                    && result.contentSnapshot->notes.size() == 2,
                 "Note properties must be preserved by the drawn-pitch reset");
    if (!ok)
        return false;

    history.undo();
    const auto undone = processor.getContentSnapshot(key);
    const auto& undoneSegments = undone->pitchCurve->getCorrectionSegments();
    const auto undoneManualAt = [&](int frame) {
        for (const auto& segment : undoneSegments)
            if (segment.startFrame <= frame && frame < segment.endFrame && isManualCorrectionSource(segment.source))
                return true;
        return false;
    };
    if (!expect(undoneManualAt(95) && undoneManualAt(30) && undoneManualAt(270) && undoneManualAt(250),
                "Undo must restore all original manual segments including the cleared inside one"))
        return false;
    history.redo();
    const auto redone = processor.getContentSnapshot(key);
    const auto& redoneSegments = redone->pitchCurve->getCorrectionSegments();
    const auto redoneManualAt = [&](int frame) {
        for (const auto& segment : redoneSegments)
            if (segment.startFrame <= frame && frame < segment.endFrame && isManualCorrectionSource(segment.source))
                return true;
        return false;
    };
    return expect(!redoneManualAt(95) && redoneManualAt(30) && redoneManualAt(270),
                  preserveManualOutsideEdits
                      ? "Redo must re-apply the drawn-pitch reset (mix mode)"
                      : "Redo must re-apply the drawn-pitch reset (legacy mode)");
}

bool runVocalCleanupEditNotification()
{
    using namespace VocalCleanup;
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto& repository = *processor.getStandaloneContentRepository();
    const auto key = repository.createClip();
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 44100);
    audio->clear();
    repository.findClip(key)->applyAudioBuffer(audio, 44100.0);
    std::vector<ContentKey> completed;
    processor.setContentEditCompletedCallback([&](ContentKey edited) { completed.push_back(edited); });

    Regions regions{{0.1, 0.2, Kind::Breath, -10.0f}};
    const auto commands = processor.getContentCommands();
    const auto scan = commands->commitVocalCleanup(key, regions);
    regions.front().gainDb = -15.0f;
    const auto gainEdit = commands->commitVocalCleanup(key, regions);
    const auto noChange = commands->commitVocalCleanup(key, regions);
    processor.setContentEditCompletedCallback({});
    return expect(scan && gainEdit && !noChange && completed == std::vector<ContentKey>{key, key},
                  "Standalone cleanup scan and gain edit must notify project dirty state; no-op must not");
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    return runTransactions() && runCorrectionDraftTransaction() && runInsertionAndDeletionTransactions()
        && runMixAutoSnapScope() && runMixParameterUndoRestoresLineBase()
        && runDrawnPitchReset(true) && runDrawnPitchReset(false)
        && runVocalCleanupEditNotification()
        ? 0 : 1;
}
