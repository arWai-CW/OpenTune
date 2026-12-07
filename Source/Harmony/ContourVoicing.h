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

inline constexpr int kWholeStep = 2;
inline constexpr int kPerfectFourth = 5;
inline constexpr int kPerfectFifth = 7;

inline int stepMotionExcess(int from, int to, const std::array<bool, 12>& scale)
{
    const int chromaticExcess = std::max(0, std::abs(to - from) - kWholeStep);
    if (chromaticExcess == 0 || !scale[pitchClass(from)] || !scale[pitchClass(to)])
        return chromaticExcess;
    const int direction = to > from ? 1 : -1;
    for (int next = from + direction; next != to; next += direction)
        if (scale[pitchClass(next)])
            return std::min(chromaticExcess, std::abs(to - next));
    return 0;
}

inline double motionCost(int previousVoice, int voice, int previousLead, int lead)
{
    const int movement = voice - previousVoice;
    const int leadMovement = lead - previousLead;
    const int leap = std::max(0, std::abs(movement) - kPerfectFourth);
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
    struct Score {
        int leapsOverFifth = 0;
        int excessMotion = 0;
        int parallels = 0;
        int offChord = 0;
        double style = 0.0;

        bool operator<(const Score& other) const
        {
            return std::tie(leapsOverFifth, excessMotion, parallels, offChord, style)
                 < std::tie(other.leapsOverFifth, other.excessMotion, other.parallels,
                            other.offChord, other.style);
        }
    };
    struct Choice {
        Voicing pitch;
        Score score;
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
                return scale[Detail::pitchClass(midi)] || (chord && chord->contains(midi));
            };
            const double height = high == low ? 0.0 : double(lead - low) / double(high - low);
            const bool peak = i > first && i + 1 < end
                           && lead > melody[i - 1].midi && lead > melody[i + 1].midi;
            const double width = std::clamp(height + (peak ? 0.2 : 0.0), 0.0, 1.0);
            const double lowerTarget = 3.5 + 5.0 * width;
            const double upperTarget = 3.5 + 4.5 * width;
            const int previousLead = i > first ? melody[i - 1].midi : lead;
            const bool leadSteps = Detail::stepMotionExcess(previousLead, lead, scale) == 0;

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
                    const int offChord = chord
                        ? int(!chord->contains(pitch.lower)) + int(!chord->contains(pitch.upper)) : 0;
                    const Score noteScore{0, 0, 0, offChord, local};
                    Choice best{pitch, noteScore, 0};
                    if (i > first) {
                        best.score.leapsOverFifth = std::numeric_limits<int>::max();
                        const auto& previous = phrase[i - first - 1];
                        for (std::size_t j = 0; j < previous.size(); ++j) {
                            const auto from = previous[j].pitch;
                            const int lowerMotion = std::abs(pitch.lower - from.lower);
                            const int upperMotion = std::abs(pitch.upper - from.upper);
                            auto score = previous[j].score;
                            score.leapsOverFifth += (lowerMotion > Detail::kPerfectFifth)
                                                 + (upperMotion > Detail::kPerfectFifth);
                            if (leadSteps)
                                score.excessMotion += Detail::stepMotionExcess(from.lower, pitch.lower, scale)
                                                    + Detail::stepMotionExcess(from.upper, pitch.upper, scale);
                            else
                                score.excessMotion += std::max(0, lowerMotion - Detail::kPerfectFifth)
                                                    + std::max(0, upperMotion - Detail::kPerfectFifth);
                            score.parallels += Detail::parallelCount(from, previousLead, pitch, lead);
                            score.offChord += offChord;
                            score.style += local
                                + Detail::motionCost(from.lower, pitch.lower, previousLead, lead)
                                + Detail::motionCost(from.upper, pitch.upper, previousLead, lead);
                            if (score < best.score) {
                                best.score = score;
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
                return a.score < b.score;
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
