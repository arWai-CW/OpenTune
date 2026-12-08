#pragma once

#include "Utils/Note.h"

#include <algorithm>
#include <cstdint>
#include <optional>

namespace OpenTune::Harmony {

struct Vibrato {
    float depth;
    float rate;

    bool operator==(Vibrato other) const { return depth == other.depth && rate == other.rate; }
};

class HumanizeRoll {
public:
    explicit HumanizeRoll(std::uint64_t seed) : seed_(seed) {}

    double timingOffset(std::uint64_t phrase, double earliestStart) const
    {
        const double pocket = 0.008 + 0.011 * sample(0, 0);
        const double direction = earliestStart >= 0.022 && sample(0, 1) < 0.5 ? -1.0 : 1.0;
        return direction * (pocket + 0.003 * (2.0 * sample(phrase, 2) - 1.0));
    }

    Vibrato vibrato(Vibrato baseline, double duration, std::uint64_t clip, std::uint64_t note) const
    {
        constexpr float depthCeiling = 24.0f;
        const float amount = static_cast<float>(std::clamp((duration - 0.20) / 0.35, 0.0, 1.0));
        if (amount == 0.0f || baseline.depth >= depthCeiling)
            return baseline;

        const float scale = amount * amount * (3.0f - 2.0f * amount);
        const float depth = static_cast<float>(6.0 + 7.0 * sample(0, 3)
                                               + 2.0 * (sample(clip, 2 * note + 5) - 0.5));
        const float rate = static_cast<float>(4.9 + 1.4 * sample(0, 4)
                                              + 0.36 * (sample(clip, 2 * note + 6) - 0.5));
        const float authoredDepth = std::clamp(baseline.depth, 0.0f, depthCeiling);
        const float addedDepth = std::min(depthCeiling - authoredDepth, depth * scale);
        const float totalDepth = authoredDepth + addedDepth;
        const float authoredRate = std::clamp(baseline.rate, 3.0f, 12.0f);
        return {totalDepth, authoredRate + (rate - authoredRate) * (addedDepth / totalDepth)};
    }

private:
    double sample(std::uint64_t item, std::uint64_t channel) const
    {
        auto value = seed_ + item * 0x9e3779b97f4a7c15ULL + channel * 0xd1b54a32d192ed03ULL;
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        value ^= value >> 31;
        return static_cast<double>(value >> 11) * 0x1.0p-53;
    }

    std::uint64_t seed_;
};

inline double humanizedStart(double baseline, const std::optional<HumanizeRoll>& roll, std::uint64_t phrase,
                             double earliestStart)
{
    return roll ? baseline + roll->timingOffset(phrase, earliestStart) : baseline;
}

inline Vibrato humanizedVibrato(Vibrato baseline, const std::optional<HumanizeRoll>& roll,
                                double duration, std::uint64_t clip, std::uint64_t note)
{
    return roll ? roll->vibrato(baseline, duration, clip, note) : baseline;
}

struct TrackedVibrato {
    explicit TrackedVibrato(const Note& note)
        : start(note.startTime), end(note.endTime), voiced(note.isVoiced),
          baseline{note.vibratoDepth, note.vibratoRate}, last(baseline) {}

    bool matches(const Note& note) const
    {
        return start == note.startTime && end == note.endTime && voiced == note.isVoiced;
    }

    bool matchesLast(const Note& note) const
    {
        return matches(note) && last == Vibrato{note.vibratoDepth, note.vibratoRate};
    }

    bool apply(Note& note, const std::optional<HumanizeRoll>& roll, double duration,
               std::uint64_t clip, std::uint64_t index)
    {
        if (!voiced || !matchesLast(note))
            return false;
        const auto next = humanizedVibrato(baseline, roll, duration, clip, index);
        if (next == last)
            return false;
        note.vibratoDepth = next.depth;
        note.vibratoRate = next.rate;
        last = next;
        return true;
    }

    double start;
    double end;
    bool voiced;
    Vibrato baseline;
    Vibrato last;
};

inline bool replayVibrato(std::vector<Note>& notes, const std::vector<Note>& expected,
                          const std::vector<Note>& target)
{
    if (notes.size() != expected.size() || notes.size() != target.size())
        return false;
    for (std::size_t i = 0; i < notes.size(); ++i) {
        const TrackedVibrato tracked(expected[i]);
        if (!tracked.matchesLast(notes[i]))
            return false;
    }
    for (std::size_t i = 0; i < notes.size(); ++i) {
        notes[i].vibratoDepth = target[i].vibratoDepth;
        notes[i].vibratoRate = target[i].vibratoRate;
    }
    return true;
}

} // namespace OpenTune::Harmony
