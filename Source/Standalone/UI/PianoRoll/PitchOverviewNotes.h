#pragma once

#include "PianoRollTimeMap.h"
#include "Utils/Note.h"

namespace OpenTune {

template <typename Visitor>
void visitOverviewNotePitches(const std::vector<Note>& notes, const PianoRollTimeMap& map,
                              double visibleStart, double visibleEnd, Visitor&& visit)
{
    const auto& projection = map.projection;
    const double start = std::max(visibleStart, projection.timelineStartSeconds);
    const double end = std::min(visibleEnd, projection.timelineEndSeconds());
    if (!projection.isValid() || end <= start)
        return;

    const double sourceStart = map.timelineToSource(start);
    const double sourceEnd = map.timelineToSource(end);
    for (const auto& note : notes) {
        if (note.startTime >= sourceEnd)
            break;
        if (note.endTime <= sourceStart)
            continue;
        const float pitch = note.getAdjustedPitch();
        if (std::isfinite(pitch) && pitch > 0.0f)
            visit(map.coords.freqToMidi(pitch));
    }
}

} // namespace OpenTune
