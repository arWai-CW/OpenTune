#pragma once

#include "Utils/F0Timeline.h"
#include "Utils/PitchUtils.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace OpenTune::Harmony {

template <typename VisitSpans>
int representativeMidi(const F0Timeline& timeline, double start, double end, float fallbackHz,
                       VisitSpans&& visitSpans)
{
    const int first = timeline.exclusiveFrameAt(start);
    const int last = timeline.exclusiveFrameAt(end);
    std::vector<float> voiced;
    if (first < last) {
        voiced.reserve(static_cast<std::size_t>(last - first));
        visitSpans(first, last, [&voiced](int, const float* values, int count, float gain) {
            for (int i = 0; i < count; ++i) {
                const float hz = values[i] * gain;
                if (std::isfinite(hz) && hz > 0.0f)
                    voiced.push_back(hz);
            }
        });
    }

    const auto toMidi = [](float hz) { return PitchUtils::freqToMidi(hz); };
    if (voiced.empty())
        return static_cast<int>(std::lround(toMidi(fallbackHz)));
    const auto mid = voiced.begin() + voiced.size() / 2;
    std::nth_element(voiced.begin(), mid, voiced.end());
    const float upper = toMidi(*mid);
    const float midi = voiced.size() % 2 == 0
        ? (upper + toMidi(*std::max_element(voiced.begin(), mid))) * 0.5f : upper;
    return static_cast<int>(std::lround(midi));
}

} // namespace OpenTune::Harmony
