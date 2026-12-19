#pragma once

#include "ShortSpanStretch.h"
#include "Utils/F0Timeline.h"
#include "Utils/PitchCurve.h"
#include "Utils/TimeGrid.h"

namespace OpenTune {

inline double minimumVoicedDragGap(const TimeHandle& left, const TimeHandle& right,
                                   const PitchCurveSnapshot* pitch)
{
    if (pitch == nullptr)
        return 0.0;
    const auto& f0 = pitch->getOriginalF0();
    const auto timeline = F0Timeline::forCurve(*pitch);
    const auto range = timeline.rangeForTimes(left.source_seconds, right.source_seconds);
    for (int i = range.startFrame; i < range.endFrameExclusive && i < static_cast<int>(f0.size()); ++i)
        if (f0[static_cast<size_t>(i)] > 0.0f && std::isfinite(f0[static_cast<size_t>(i)])
            && timeline.timeAtFrame(i + 1) > left.source_seconds)
            return std::min(kSafeVoicedDragSpanSeconds, right.output_seconds - left.output_seconds);
    return 0.0;
}

}
