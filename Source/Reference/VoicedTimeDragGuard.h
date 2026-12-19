#pragma once

#include "ShortSpanStretch.h"
#include "TimeSpanVoicing.h"
#include "Utils/TimeGrid.h"

namespace OpenTune {

inline double minimumVoicedDragGap(const TimeHandle& left, const TimeHandle& right,
                                   const PitchCurveSnapshot* pitch)
{
    return pitch != nullptr && timeSpanHasVoicedFrames(*pitch, left.source_seconds, right.source_seconds)
        ? std::min(kSafeVoicedDragSpanSeconds, right.output_seconds - left.output_seconds) : 0.0;
}

}
