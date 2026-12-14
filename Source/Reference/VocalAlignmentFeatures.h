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

// 分析視窗的長度上限。更長的重疊區間會在 analyzeVocalAlignment 內部分段，
// 逐段跑 DTW 再縫合 landmark，因此重疊長度不再設上限。
inline constexpr double maximumVocalAnalysisSeconds = 120.0;

TimingCorrespondences analyzeVocalAlignment(const VocalAlignmentInput& target,
                                           const VocalAlignmentInput& guide);

} // namespace OpenTune
