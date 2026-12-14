#pragma once

#include <algorithm>
#include <array>

namespace OpenTune::ReferenceHarmony {

inline bool detect(const float* activations, int frameCount, float confidence) noexcept
{
    constexpr int bins = 360;
    constexpr int window = 100;
    constexpr int minimumEvidence = 12;
    std::array<bool, window> evidence{};
    int competingFrames = 0;
    for (int t = 0; t < frameCount; ++t, activations += bins)
    {
        const auto peak = std::max_element(activations, activations + bins);
        const int winner = static_cast<int>(peak - activations);
        const float floor = std::max(0.025f, 0.28f * *peak);
        bool competing = false;
        if (*peak > confidence)
        {
            for (int i = std::max(1, winner - 48); i <= std::min(bins - 2, winner + 48); ++i)
            {
                if ((i <= winner - 11 || i >= winner + 11) && activations[i] >= floor
                    && activations[i] >= activations[i - 1] && activations[i] > activations[i + 1])
                {
                    competing = true;
                    break;
                }
            }
        }
        auto& slot = evidence[static_cast<std::size_t>(t % window)];
        competingFrames += static_cast<int>(competing) - static_cast<int>(slot);
        slot = competing;
        if (competingFrames >= minimumEvidence)
            return true;
    }
    return false;
}

} // namespace OpenTune::ReferenceHarmony
