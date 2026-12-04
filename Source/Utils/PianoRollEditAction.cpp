#include "PianoRollEditAction.h"
#include "Content/ContentEditCommands.h"
#include <limits>

namespace OpenTune {

PianoRollEditAction::PianoRollEditAction(std::shared_ptr<ContentEditCommands> commands,
                                         ContentKey key,
                                         juce::String description,
                                         std::vector<Note> beforeNotesInRange,
                                         std::vector<Note> afterNotesInRange,
                                         std::vector<PitchCorrectionSegment> beforeSegments,
                                         std::vector<PitchCorrectionSegment> afterSegments,
                                         std::vector<ContentEditRangeFrames> writes,
                                         std::vector<NoteRangeSeconds> beforeNoteRanges,
                                         std::vector<NoteRangeSeconds> afterNoteRanges,
                                         std::vector<int> beforeJoinAt,
                                         std::vector<int> afterJoinAt,
                                         std::vector<float> beforeOriginalF0InRange,
                                         std::vector<float> afterOriginalF0InRange,
                                         std::vector<F0FrameRange> beforeErasedRanges,
                                         std::vector<F0FrameRange> afterErasedRanges)
    : commands_(commands)
    , contentKey_(key)
    , description_(std::move(description))
    , beforeNotes_(std::move(beforeNotesInRange))
    , afterNotes_(std::move(afterNotesInRange))
    , beforeSegments_(std::move(beforeSegments))
    , afterSegments_(std::move(afterSegments))
    , beforeNoteRanges_(std::move(beforeNoteRanges))
    , afterNoteRanges_(std::move(afterNoteRanges))
    , beforeJoinAt_(std::move(beforeJoinAt))
    , afterJoinAt_(std::move(afterJoinAt))
    , beforeOriginalF0_(std::move(beforeOriginalF0InRange))
    , afterOriginalF0_(std::move(afterOriginalF0InRange))
    , beforeErasedRanges_(std::move(beforeErasedRanges))
    , afterErasedRanges_(std::move(afterErasedRanges))
    , writes_(std::move(writes))
{
    jassert(!writes_.empty() || !beforeNoteRanges_.empty() || !afterNoteRanges_.empty());
    for (const auto& write : writes_) {
        jassert(write.startFrame >= 0);
        jassert(write.endFrameExclusive >= write.startFrame);
    }
    jassert((beforeOriginalF0_.empty() && afterOriginalF0_.empty() && !hasErasedRangePatch_)
            || writes_.size() == 1);
}

void PianoRollEditAction::undo()
{
    tryReplay(true);
}

void PianoRollEditAction::redo()
{
    tryReplay(false);
}

bool PianoRollEditAction::tryReplay(bool isUndo)
{
    const auto replaceGrid = [&](bool undo) {
        const auto& [before, after] = *timeGridPatch_;
        return commands_->replaceTimeGridIfCurrent(contentKey_, undo ? after : before, undo ? before : after);
    };
    if (timeGridPatch_) {
        const auto result = replaceGrid(isUndo);
        if (result != TimeGridReplayResult::Applied)
            return result == TimeGridReplayResult::Missing;
    }

    const auto& notes = isUndo ? beforeNotes_ : afterNotes_;
    const auto& segments = isUndo ? beforeSegments_ : afterSegments_;
    const auto& ranges = isUndo ? beforeNoteRanges_ : afterNoteRanges_;
    const auto& originalF0 = isUndo ? beforeOriginalF0_ : afterOriginalF0_;
    const auto& erased = isUndo ? beforeErasedRanges_ : afterErasedRanges_;
    const auto& joins = isUndo ? beforeJoinAt_ : afterJoinAt_;
    const auto edited = !originalF0.empty() || hasErasedRangePatch_
        ? commands_->commitNotesAndSegmentsWithOriginalF0(
            contentKey_, notes, segments, writes_.front(), ranges, originalF0, erased, joins)
        : commands_->commitNotesAndSegmentsInRanges(contentKey_, notes, segments, writes_, ranges, joins);
    if (timeGridPatch_ && !edited) {
        replaceGrid(!isUndo);
        return false;
    }
    if (volumeEnvelopePatch_)
        commands_->commitVolumeEnvelope(contentKey_, isUndo ? volumeEnvelopePatch_->first : volumeEnvelopePatch_->second);
    return true;
}

} // namespace OpenTune
