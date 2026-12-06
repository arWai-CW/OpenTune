#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <optional>
#include <vector>

namespace OpenTune::Harmony {

struct Chord {
    int root;
    bool minor;

    bool operator==(const Chord& other) const { return root == other.root && minor == other.minor; }

    bool contains(int midi) const
    {
        const int interval = ((midi - root) % 12 + 12) % 12;
        return interval == 0 || interval == (minor ? 3 : 4) || interval == 7;
    }
};

struct ChordSpan {
    double start;
    double end;
    Chord chord;
};

inline std::optional<Chord> chordForSpan(const std::vector<ChordSpan>& chords, double start, double end)
{
    if (!(start < end))
        return std::nullopt;
    auto it = std::lower_bound(chords.begin(), chords.end(), start,
        [](const ChordSpan& span, double time) { return span.end <= time; });
    for (; it != chords.end() && it->start < end; ++it) {
        const double overlap = std::min(it->end, end) - std::max(it->start, start);
        if (overlap > (end - start) * 0.5)
            return it->chord;
    }
    return std::nullopt;
}

inline constexpr int kChordSampleRate = 11025;

namespace Detail {

inline constexpr int kChordWindow = 4096;
inline constexpr int kChordHop = kChordSampleRate / 5;
inline constexpr double kChordPi = 3.14159265358979323846;
inline constexpr double kChordSilencePower = 1.0e-7;

inline std::optional<Chord> matchTriad(const std::array<double, 12>& chroma)
{
    double total = 0.0;
    for (const auto value : chroma)
        total += value;
    if (total <= 0.0)
        return std::nullopt;

    Chord best{0, false};
    double bestScore = -1.0;
    double secondScore = -1.0;
    double weakestTone = 0.0;
    for (int root = 0; root < 12; ++root) {
        for (const bool minor : {false, true}) {
            const double first = chroma[root];
            const double third = chroma[(root + (minor ? 3 : 4)) % 12];
            const double fifth = chroma[(root + 7) % 12];
            const double score = (first + third + fifth) / total;
            if (score > bestScore) {
                secondScore = bestScore;
                bestScore = score;
                weakestTone = std::min({first, third, fifth}) / total;
                best = {root, minor};
            } else {
                secondScore = std::max(score, secondScore);
            }
        }
    }
    if (bestScore < 0.64 || weakestTone < 0.10 || bestScore - secondScore < 0.07)
        return std::nullopt;
    return best;
}

} // namespace Detail

// Read fills separate left and right windows at kChordSampleRate on the arrangement sample grid.
template <typename Read>
std::vector<ChordSpan> detectBackingChords(std::int64_t first, std::int64_t end, double tuningHz,
                                          Read&& read)
{
    using namespace Detail;
    std::array<float, kChordWindow> left{};
    std::array<float, kChordWindow> right{};
    std::array<double, kChordWindow> hann{};
    std::array<std::complex<double>, kChordWindow> spectrum{};
    std::array<std::complex<double>, kChordWindow / 2> twiddles{};
    std::array<int, kChordWindow> reversed{};
    for (int i = 0; i < kChordWindow; ++i) {
        hann[i] = 0.5 - 0.5 * std::cos(2.0 * kChordPi * i / (kChordWindow - 1));
        reversed[i] = (reversed[i / 2] >> 1) | ((i & 1) * (kChordWindow / 2));
    }
    for (int i = 0; i < kChordWindow / 2; ++i)
        twiddles[i] = std::polar(1.0, -2.0 * kChordPi * i / kChordWindow);

    const auto powerAt = [&](int i) {
        const double l = left[i], r = right[i];
        return 0.5 * (l * l + r * r);
    };
    const auto analyze = [&](std::int64_t center) -> std::optional<Chord> {
        left.fill(0.0f);
        right.fill(0.0f);
        read(center - kChordWindow / 2, left.data(), right.data(), kChordWindow);
        double energy = 0.0;
        for (int i = 0; i < kChordWindow; ++i) {
            spectrum[reversed[i]] = std::complex<double>{left[i], right[i]} * hann[i];
            energy += powerAt(i) * hann[i] * hann[i];
        }
        if (energy < kChordSilencePower * kChordWindow)
            return std::nullopt;

        for (int size = 2; size <= kChordWindow; size *= 2) {
            for (int offset = 0; offset < kChordWindow; offset += size) {
                for (int j = 0; j < size / 2; ++j) {
                    const auto even = spectrum[offset + j];
                    const auto odd = spectrum[offset + j + size / 2] * twiddles[j * (kChordWindow / size)];
                    spectrum[offset + j] = even + odd;
                    spectrum[offset + j + size / 2] = even - odd;
                }
            }
        }

        std::array<double, 12> chroma{};
        constexpr double hzPerBin = double(kChordSampleRate) / kChordWindow;
        // Recover the two real-input magnitudes from one packed complex FFT.
        const auto magnitude = [&](int bin) {
            const auto positive = spectrum[bin];
            const auto reflected = std::conj(spectrum[kChordWindow - bin]);
            return 0.5 * (std::abs(positive + reflected) + std::abs(positive - reflected));
        };
        double previous = magnitude(14);
        double peak = magnitude(15);
        for (int bin = 15; bin * hzPerBin <= 1500.0; ++bin) {
            const double next = magnitude(bin + 1);
            if (peak > previous && peak > next) {
                const double fraction = 0.5 * (previous - next) / (previous - 2.0 * peak + next);
                const double frequency = (bin + fraction) * hzPerBin;
                const auto midi = std::lround(69.0 + 12.0 * std::log2(frequency / tuningHz));
                chroma[midi % 12] += peak / std::sqrt(frequency);
            }
            previous = peak;
            peak = next;
        }
        return matchTriad(chroma);
    };

    std::vector<ChordSpan> spans;
    std::optional<Chord> previous;
    std::int64_t runStart = first;
    const auto update = [&](std::optional<Chord> chord, std::int64_t start) {
        if (chord == previous)
            return;
        if (previous && start - runStart >= 2 * kChordHop)
            spans.push_back({double(runStart) / kChordSampleRate, double(start) / kChordSampleRate, *previous});
        previous = chord;
        runStart = start;
    };
    for (auto start = first; start < end; start += kChordHop) {
        const auto size = static_cast<int>(std::min<std::int64_t>(kChordHop, end - start));
        const auto chord = analyze(start + size / 2);
        if (!chord) {
            update(std::nullopt, start);
            continue;
        }

        const int firstInHop = kChordWindow / 2 - size / 2;
        // The FFT uses context outside this hop; only active audio inside it supports the chord.
        constexpr int blocksPerHop = 20;
        for (int block = 0; block < blocksPerHop; ++block) {
            const int begin = block * size / blocksPerHop;
            const int finish = (block + 1) * size / blocksPerHop;
            if (begin == finish)
                continue;
            double power = 0.0;
            for (int i = begin; i < finish; ++i)
                power += powerAt(firstInHop + i);
            update(power >= kChordSilencePower * (finish - begin) ? chord : std::nullopt, start + begin);
        }
    }
    update(std::nullopt, end);
    return spans;
}

} // namespace OpenTune::Harmony
