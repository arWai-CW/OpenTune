#pragma once

#include "BackingChords.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <tuple>
#include <vector>

namespace OpenTune::Harmony {

struct MelodyNote {
    double start;
    double end;
    int midi;
    std::optional<Chord> chord{};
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

inline bool formsTriad(int lower, int lead, int upper)
{
    const auto isRoot = [](int root, int a, int b) {
        const auto third = std::min(pitchClass(a - root), pitchClass(b - root));
        const auto fifth = std::max(pitchClass(a - root), pitchClass(b - root));
        return (third == 3 && (fifth == 6 || fifth == 7))
            || (third == 4 && (fifth == 7 || fifth == 8));
    };
    return isRoot(lower, lead, upper) || isRoot(lead, lower, upper) || isRoot(upper, lower, lead);
}

inline bool movesInParallelPerfectInterval(int fromLow, int fromHigh, int toLow, int toHigh)
{
    const int interval = pitchClass(toHigh - toLow);
    const bool similar = (toLow > fromLow && toHigh > fromHigh)
                      || (toLow < fromLow && toHigh < fromHigh);
    return similar && (interval == 0 || interval == 7)
        && pitchClass(fromHigh - fromLow) == interval;
}

inline int parallelCount(Voicing from, int previousLead, Voicing to, int lead)
{
    return movesInParallelPerfectInterval(from.lower, previousLead, to.lower, lead)
         + movesInParallelPerfectInterval(previousLead, from.upper, lead, to.upper)
         + movesInParallelPerfectInterval(from.lower, from.upper, to.lower, to.upper);
}

inline double motionCost(int previousVoice, int voice, int previousLead, int lead)
{
    const int movement = voice - previousVoice;
    const int leadMovement = lead - previousLead;
    const int leap = std::max(0, std::abs(movement) - 4);
    double cost = 0.18 * std::abs(movement) + 0.11 * leap * leap;
    if (movement == 0 && leadMovement != 0)
        cost -= 0.6;
    if (movement * leadMovement > 0)
        cost += movement == leadMovement ? 0.6 : 0.25;
    return cost;
}

} // namespace Detail

// Melody notes are in chronological order; times are in seconds.
inline std::vector<Voicing> voiceMelody(const std::vector<MelodyNote>& melody,
                                       const std::array<bool, 12>& scale)
{
    struct Choice {
        Voicing pitch;
        int parallels;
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
            const auto& chord = melody[i].chord;
            const auto isCandidate = [&](int midi) {
                return chord ? chord->contains(midi) : scale[Detail::pitchClass(midi)];
            };
            const double height = high == low ? 0.0 : double(lead - low) / double(high - low);
            const bool peak = i > first && i + 1 < end
                           && lead > melody[i - 1].midi && lead > melody[i + 1].midi;
            const double width = std::clamp(height + (peak ? 0.2 : 0.0), 0.0, 1.0);
            const double lowerTarget = 3.5 + 5.0 * width;
            const double upperTarget = 3.5 + 4.5 * width;

            for (int below = 1; below <= 12; ++below) {
                if (!isCandidate(lead - below))
                    continue;
                for (int above = 1; above <= 12; ++above) {
                    if (!isCandidate(lead + above))
                        continue;
                    const Voicing pitch{lead - below, lead + above};
                    const double spacing = width * (std::max(0, 7 - below) + std::max(0, 7 - above))
                        + (1.0 - width) * (std::max(0, below - 5) + std::max(0, above - 5));
                    const bool complete = Detail::formsTriad(pitch.lower, lead, pitch.upper);
                    const double leadWeight = chord && !chord->contains(lead) ? 0.25 : 1.0;
                    const double local = 0.65 * (std::abs(below - lowerTarget)
                                                 + std::abs(above - upperTarget))
                        + 0.35 * spacing
                        + (complete ? 0.0 : 2.0) * leadWeight
                        + (chord && Detail::pitchClass(below + above) == 0 ? 2.0 : 0.0)
                        + leadWeight * (Detail::intervalCost(below) + Detail::intervalCost(above))
                        + 0.65 * Detail::intervalCost(below + above);
                    Choice best{pitch, 0, local, 0};
                    if (i > first) {
                        best.parallels = std::numeric_limits<int>::max();
                        best.cost = std::numeric_limits<double>::infinity();
                        const auto& previous = phrase[i - first - 1];
                        const int previousLead = melody[i - 1].midi;
                        for (std::size_t j = 0; j < previous.size(); ++j) {
                            const auto from = previous[j].pitch;
                            const int parallels = previous[j].parallels
                                + Detail::parallelCount(from, previousLead, pitch, lead);
                            const double cost = previous[j].cost + local
                                + Detail::motionCost(from.lower, pitch.lower, previousLead, lead)
                                + Detail::motionCost(from.upper, pitch.upper, previousLead, lead);
                            if (std::tie(parallels, cost) < std::tie(best.parallels, best.cost)) {
                                best.parallels = parallels;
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
            [](const Choice& a, const Choice& b) {
                return std::tie(a.parallels, a.cost) < std::tie(b.parallels, b.cost);
            }) - last.begin());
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
