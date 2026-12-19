#pragma once

#include "Utils/F0Timeline.h"
#include "Utils/PitchCurve.h"

namespace OpenTune {

inline bool timeSpanHasVoicedFrames(const PitchCurveSnapshot& pitch, double start, double end)
{
    const auto& f0 = pitch.getOriginalF0();
    const auto timeline = F0Timeline::forCurve(pitch);
    const auto range = timeline.rangeForTimes(start, end);
    for (int i = range.startFrame; i < range.endFrameExclusive && i < static_cast<int>(f0.size()); ++i)
        if (f0[static_cast<size_t>(i)] > 0.0f && std::isfinite(f0[static_cast<size_t>(i)])
            && timeline.timeAtFrame(i + 1) > start)
            return true;
    return false;
}

}
