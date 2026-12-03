#include "NoteDraftEdit.h"

#include "../Content/ContentPatchGeometry.h"
#include <algorithm>

namespace OpenTune {

namespace {

template <typename AddRange>
void forEachChangedNoteRange(const std::vector<Note>& baselineNotes,
                            const std::vector<Note>& workingNotes,
                            AddRange addRange)
{
    const auto notesContentEqual = [](const Note& left, const Note& right) {
        return left.endTime == right.endTime
            && left.pitch == right.pitch
            && left.pitchOffset == right.pitchOffset
            && left.retuneSpeed == right.retuneSpeed
            && left.outgoingTransitionSeconds == right.outgoingTransitionSeconds
            && left.flexTuneCents == right.flexTuneCents
            && left.humanize == right.humanize
            && left.pitchDriftScale == right.pitchDriftScale
            && left.vibratoDepth == right.vibratoDepth
            && left.vibratoRate == right.vibratoRate
            && left.eq == right.eq;
    };

    const auto noteChangedRange = [&addRange](const Note& note) {
        addRange(note.startTime, note.endTime);
    };
    std::size_t beforeIndex = 0;
    std::size_t workingIndex = 0;
    while (beforeIndex < baselineNotes.size() || workingIndex < workingNotes.size()) {
        const bool hasBefore = beforeIndex < baselineNotes.size();
        const bool hasWorking = workingIndex < workingNotes.size();
        if (hasBefore && hasWorking
            && baselineNotes[beforeIndex].startTime == workingNotes[workingIndex].startTime) {
            if (!notesContentEqual(baselineNotes[beforeIndex], workingNotes[workingIndex]))
                addRange(baselineNotes[beforeIndex].startTime,
                         std::max(baselineNotes[beforeIndex].endTime, workingNotes[workingIndex].endTime));
            ++beforeIndex;
            ++workingIndex;
        } else if (!hasWorking
                   || (hasBefore && baselineNotes[beforeIndex].startTime
                       < workingNotes[workingIndex].startTime)) {
            noteChangedRange(baselineNotes[beforeIndex]);
            ++beforeIndex;
        } else {
            noteChangedRange(workingNotes[workingIndex]);
            ++workingIndex;
        }
    }
}

} // namespace

std::vector<F0FrameRange> changedNoteFrameRanges(const std::vector<Note>& baselineNotes,
                                                const std::vector<Note>& workingNotes,
                                                const F0Timeline& timeline)
{
    std::vector<F0FrameRange> ranges;
    if (!timeline.isEmpty())
        forEachChangedNoteRange(baselineNotes, workingNotes, [&](double start, double end) {
            const F0FrameRange range{timeline.exclusiveFrameAt(start), timeline.exclusiveFrameAt(end)};
            if (!range.isEmpty())
                ranges.push_back(range);
        });
    return ranges;
}

NoteDraftEditPlan planNoteDraftEdit(const std::vector<Note>& baselineNotes,
                                    const std::vector<Note>& workingNotes)
{
    NoteDraftEditPlan plan;
    double dirtyStartTime = 1e30;
    double dirtyEndTime = -1e30;
    std::vector<NoteRangeSeconds> changedRanges;
    forEachChangedNoteRange(baselineNotes, workingNotes, [&](double start, double end) {
        dirtyStartTime = std::min(dirtyStartTime, start);
        dirtyEndTime = std::max(dirtyEndTime, end);
        changedRanges.push_back({start, end});
    });

    if (dirtyEndTime <= dirtyStartTime)
        return plan;

    // N = 变动记录各条秒区按相交/相接合并，未改动的间隙不进入 N。
    std::sort(changedRanges.begin(), changedRanges.end(),
              [](const NoteRangeSeconds& a, const NoteRangeSeconds& b) {
                  return a.startSeconds < b.startSeconds;
              });
    for (const auto& range : changedRanges) {
        if (range.endSeconds <= range.startSeconds)
            continue;
        if (!plan.changedNoteRanges.empty()
            && range.startSeconds <= plan.changedNoteRanges.back().endSeconds) {
            plan.changedNoteRanges.back().endSeconds =
                std::max(plan.changedNoteRanges.back().endSeconds, range.endSeconds);
        } else {
            plan.changedNoteRanges.push_back(range);
        }
    }

    plan.status = NoteDraftEditStatus::Ready;
    plan.beforePatch.affectedRange = { dirtyStartTime, dirtyEndTime };
    plan.afterPatch.affectedRange = plan.beforePatch.affectedRange;
    plan.beforePatch.afterNotesInRange = filterNotesToRange(
        baselineNotes, dirtyStartTime, dirtyEndTime);
    plan.afterPatch.afterNotesInRange = filterNotesToRange(
        workingNotes, dirtyStartTime, dirtyEndTime);
    return plan;
}

} // namespace OpenTune
