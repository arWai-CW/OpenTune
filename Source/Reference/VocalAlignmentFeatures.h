#pragma once

#include "TimingAlignment.h"

namespace OpenTune {

struct VocalAlignmentInput
{
    const juce::AudioBuffer<float>& audio;
    double sampleRate;
    const TimeGridSnapshot& grid;
    ContentTimelineProjection placement;
};

inline constexpr double maximumVocalAnalysisSeconds = 180.0;

TimingCorrespondences analyzeVocalAlignment(const VocalAlignmentInput& target,
                                           const VocalAlignmentInput& guide);

} // namespace OpenTune
