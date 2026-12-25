#pragma once

#include "Utils/F0GapFill.h"

namespace OpenTune {

struct VocoderPitchConditioning
{
    std::vector<float> f0;
    std::vector<float> voiced;
};

inline VocoderPitchConditioning makeVocoderPitchConditioning(
    const F0Timeline& timeline, const std::vector<float>& effectiveF0,
    const std::vector<F0FrameRange>& erasedRanges,
    double inferenceStartSeconds, double hopSeconds, int frameCount)
{
    VocoderPitchConditioning result{
        std::vector<float>(static_cast<size_t>(frameCount), 0.0f),
        std::vector<float>(static_cast<size_t>(frameCount), 0.0f)};
    if (timeline.isEmpty())
        return result;

    auto filledF0 = effectiveF0;
    fillF0GapsForVocoder(filledF0, 0, erasedRanges, static_cast<int>(effectiveF0.size()),
                         [&effectiveF0](int frame) { return effectiveF0[static_cast<size_t>(frame)]; });
    const auto isErased = [&](int frame) {
        return std::any_of(erasedRanges.begin(), erasedRanges.end(),
            [frame](const F0FrameRange& range) { return frame >= range.startFrame && frame < range.endFrameExclusive; });
    };

    const double timelineStart = timeline.originSeconds();
    const int lastFrame = timeline.endFrameExclusive() - 1;
    const double timelineEnd = timeline.timeAtFrame(lastFrame + 1);
    for (int i = 0; i < frameCount; ++i)
    {
        const double time = TimeCoordinate::stepsToSeconds(i, hopSeconds, inferenceStartSeconds);
        if (time < timelineStart || time >= timelineEnd)
            continue;
        const int frame = timeline.frameAtOrBefore(time);
        const int nextFrame = std::min(frame + 1, lastFrame);
        if (isErased(frame) || isErased(nextFrame))
            continue;

        const auto index = static_cast<size_t>(frame);
        const auto nextIndex = static_cast<size_t>(nextFrame);
        const auto outputIndex = static_cast<size_t>(i);
        const float f0 = filledF0[index];
        const float nextF0 = filledF0[nextIndex];
        if (f0 > 0.0f && nextF0 > 0.0f)
        {
            const double fraction = TimeCoordinate::secondsToStepPosition(
                time - timeline.timeAtFrame(frame), timeline.secondsPerFrame());
            result.f0[outputIndex] =
                static_cast<float>(std::exp(std::log(f0) * (1.0 - fraction) + std::log(nextF0) * fraction));
        }
        else
            result.f0[outputIndex] = f0 > 0.0f ? f0 : nextF0;
        result.voiced[outputIndex] = (effectiveF0[index] > 0.0f || effectiveF0[nextIndex] > 0.0f)
            ? 1.0f : 0.0f;
    }
    return result;
}

} // namespace OpenTune
