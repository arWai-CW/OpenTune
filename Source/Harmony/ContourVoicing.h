#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace OpenTune::Harmony {

struct MelodyNote {
    double start;
    double end;
    int midi;
};

struct Voicing {
    int lower;
    int upper;
};

inline int transposedPitchClass(int root, double semitones)
{
    const auto pitch = root + static_cast<int>(std::lround(semitones));
    return (pitch % 12 + 12) % 12;
}

namespace Detail {

inline int pitchClass(int semitones)
{
    return (semitones % 12 + 12) % 12;
}

inline double intervalCost(int semitones)
{
    constexpr std::array<double, 12> costs{2.0, 8.0, 4.0, 0.0, 0.0, 1.6,
                                           6.0, 0.5, 0.2, 0.2, 3.0, 7.0};
    return costs[static_cast<std::size_t>(pitchClass(semitones))];
}

inline double motionCost(int previousVoice, int voice, int previousLead, int lead)
{
    const int movement = voice - previousVoice;
    const int leadMovement = lead - previousLead;
    const int leap = std::max(0, std::abs(movement) - 2);
    double cost = 0.18 * std::abs(movement) + 0.11 * leap * leap;
    if (movement == leadMovement && movement != 0) {
        const int interval = pitchClass(std::abs(voice - lead));
        cost += interval == 0 || interval == 7 ? 4.0 : 0.6;
    }
    if (std::abs(leadMovement) >= 4 && movement * leadMovement > 0)
        cost += 0.4;
    return cost;
}

} // namespace Detail

// Melody notes are in chronological order; times are in seconds.
inline std::vector<Voicing> voiceMelody(const std::vector<MelodyNote>& melody,
                                       const std::array<bool, 12>& scale)
{
    struct Choice {
        Voicing pitch;
        double cost;
        std::size_t previous;
    };
    if (std::none_of(scale.begin(), scale.end(), [](bool inScale) { return inScale; }))
        return {};
    std::vector<Voicing> result(melody.size());
    for (std::size_t first = 0; first < melody.size();) {
        int low = melody[first].midi;
        int high = low;
        auto end = first + 1;
        while (end < melody.size() && melody[end].start - melody[end - 1].end < 0.35) {
            low = std::min(low, melody[end].midi);
            high = std::max(high, melody[end].midi);
            ++end;
        }

        std::vector<std::vector<Choice>> phrase(end - first);
        for (auto i = first; i < end; ++i) {
            const int lead = melody[i].midi;
            const double height = high == low ? 0.0 : double(lead - low) / double(high - low);
            const bool peak = i > first && i + 1 < end
                           && lead > melody[i - 1].midi && lead > melody[i + 1].midi;
            const double width = std::clamp(height + (peak ? 0.2 : 0.0), 0.0, 1.0);
            const double lowerTarget = 3.5 + 5.0 * width;
            const double upperTarget = 3.5 + 4.5 * width;

            for (int below = 1; below <= 12; ++below) {
                if (!scale[Detail::pitchClass(lead - below)])
                    continue;
                for (int above = 1; above <= 12; ++above) {
                    if (!scale[Detail::pitchClass(lead + above)])
                        continue;
                    const Voicing pitch{lead - below, lead + above};
                    const double local = 0.65 * (std::abs(below - lowerTarget)
                                                 + std::abs(above - upperTarget))
                        + Detail::intervalCost(below) + Detail::intervalCost(above)
                        + 0.65 * Detail::intervalCost(below + above);
                    Choice best{pitch, local, 0};
                    if (i > first) {
                        best.cost = std::numeric_limits<double>::infinity();
                        const auto& previous = phrase[i - first - 1];
                        for (std::size_t j = 0; j < previous.size(); ++j) {
                            const auto from = previous[j].pitch;
                            const int previousLead = melody[i - 1].midi;
                            const double cost = previous[j].cost + local
                                + Detail::motionCost(from.lower, pitch.lower, previousLead, lead)
                                + Detail::motionCost(from.upper, pitch.upper, previousLead, lead);
                            if (cost < best.cost) {
                                best.cost = cost;
                                best.previous = j;
                            }
                        }
                    }
                    phrase[i - first].push_back(best);
                }
            }
        }

        const auto& last = phrase.back();
        auto choice = static_cast<std::size_t>(std::min_element(last.begin(), last.end(),
            [](const Choice& a, const Choice& b) { return a.cost < b.cost; }) - last.begin());
        for (auto i = end; i-- > first;) {
            const auto& step = phrase[i - first][choice];
            result[i] = step.pitch;
            choice = step.previous;
        }
        first = end;
    }
    return result;
}

} // namespace OpenTune::Harmony
