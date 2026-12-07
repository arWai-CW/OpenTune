#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

namespace OpenTune::VocalCleanup {

enum class Kind { Breath, Sibilant };

inline constexpr float defaultGain(Kind kind) { return kind == Kind::Breath ? -10.0f : -6.0f; }
inline constexpr double fadeSeconds = 0.004;
inline bool atSameSeam(double a, double b, double sampleRate)
{
    return std::abs(a - b) * sampleRate < 0.5;
}

struct Region {
    double begin = 0.0;
    double end = 0.0;
    Kind kind = Kind::Breath;
    float gainDb = defaultGain(Kind::Breath);
    double fadeInOffset = 0.0;
    double fadeOutOffset = 0.0;

    bool operator==(const Region& other) const
    {
        return begin == other.begin && end == other.end && kind == other.kind && gainDb == other.gainDb
            && fadeInOffset == other.fadeInOffset && fadeOutOffset == other.fadeOutOffset;
    }
};
using Regions = std::vector<Region>;

inline Regions normalize(Regions regions)
{
    Regions result;
    regions.erase(std::remove_if(regions.begin(), regions.end(), [](const Region& r) {
        return !std::isfinite(r.begin) || !std::isfinite(r.end) || !std::isfinite(r.gainDb)
            || !std::isfinite(r.fadeInOffset) || !std::isfinite(r.fadeOutOffset)
            || r.begin < 0.0 || r.end <= r.begin;
    }), regions.end());
    std::stable_sort(regions.begin(), regions.end(), [](const Region& a, const Region& b) {
        return a.begin < b.begin;
    });
    for (auto r : regions) {
        const double originalBegin = r.begin;
        if (!result.empty())
            r.begin = std::max(r.begin, result.back().end);
        if (r.end > r.begin) {
            r.gainDb = std::clamp(r.gainDb, -36.0f, 0.0f);
            r.fadeInOffset = std::clamp(r.fadeInOffset + (r.begin - originalBegin), 0.0, fadeSeconds);
            r.fadeOutOffset = std::clamp(r.fadeOutOffset, 0.0, fadeSeconds);
            result.push_back(r);
        }
    }
    return result;
}

inline Regions slice(const Regions& regions, double begin, double end)
{
    Regions result;
    for (auto r : regions) {
        const double clippedBegin = std::max(r.begin, begin);
        const double clippedEnd = std::min(r.end, end);
        if (clippedEnd > clippedBegin) {
            r.fadeInOffset = std::min(fadeSeconds, r.fadeInOffset + (clippedBegin - r.begin));
            r.fadeOutOffset = std::min(fadeSeconds, r.fadeOutOffset + (r.end - clippedEnd));
            r.begin = clippedBegin - begin;
            r.end = clippedEnd - begin;
            result.push_back(r);
        }
    }
    return result;
}

inline bool continuesAt(const Region& left, const Region& right, double offset, double sampleRate)
{
    return left.kind == right.kind && left.gainDb == right.gainDb
        && left.fadeOutOffset > 0.0 && right.fadeInOffset > 0.0
        && atSameSeam(left.end, right.begin + offset, sampleRate)
        && atSameSeam(left.fadeOutOffset,
            std::min(fadeSeconds, right.end - right.begin + right.fadeOutOffset), sampleRate)
        && atSameSeam(right.fadeInOffset,
            std::min(fadeSeconds, left.end - left.begin + left.fadeInOffset), sampleRate);
}

inline Regions mergeContiguous(Regions left, const Regions& right, double offset, double sampleRate)
{
    const bool join = !left.empty() && !right.empty()
        && continuesAt(left.back(), right.front(), offset, sampleRate);
    if (!join && !left.empty() && atSameSeam(left.back().end, offset, sampleRate))
        left.back().fadeOutOffset = 0.0;
    for (size_t i = 0; i < right.size(); ++i) {
        auto region = right[i];
        if (i == 0 && join) {
            left.back().end = region.end + offset;
            left.back().fadeOutOffset = region.fadeOutOffset;
            continue;
        }
        if (i == 0 && atSameSeam(region.begin, 0.0, sampleRate))
            region.fadeInOffset = 0.0;
        region.begin += offset;
        region.end += offset;
        left.push_back(region);
    }
    return left;
}

template <typename ReadSample, typename Cancel = bool (*)()>
Regions detect(int count, double sampleRate, ReadSample&& sample, Cancel cancelled = [] { return false; })
{
    if (!std::isfinite(sampleRate) || sampleRate < 12000.0 || sampleRate > 768000.0)
        return {};

    constexpr double pi = 3.141592653589793;
    const auto coefficient = [&](double hz) {
        return static_cast<float>(1.0 - std::exp(-2.0 * pi * hz / sampleRate));
    };
    const float lowAlpha = coefficient(700.0);
    const float highAlpha = coefficient(4200.0);
    const int hop = static_cast<int>(std::round(sampleRate * 0.010));
    const int stride = std::max(1, static_cast<int>(sampleRate / 8000.0));
    const double reducedRate = sampleRate / stride;
    const int lagMin = static_cast<int>(reducedRate / 650.0);
    const int lagMax = static_cast<int>(reducedRate / 70.0);
    std::vector<float> periodicity;
    periodicity.reserve(static_cast<size_t>(2 * hop / stride + 1));

    struct Energy { double total = 0, mid = 0, high = 0; } previous, current;
    const float periodicAlpha = coefficient(1300.0);
    float low = 0.0f, highLow1 = 0.0f, highLow2 = 0.0f, periodic = 0.0f;
    struct Frame { float rms, mid, high; bool voiced; };
    std::vector<Frame> frames;
    float peakRms = 0.0f;
    for (int i = 0; i < count; ++i) {
        if (i % 4096 == 0 && cancelled())
            return {};
        const float x = sample(i);
        low += lowAlpha * (x - low);
        highLow1 += highAlpha * (x - highLow1);
        const float upper = x - highLow1;
        highLow2 += highAlpha * (upper - highLow2);
        const float mid = x - low, high = upper - highLow2;
        current.total += x * x;
        current.mid += mid * mid;
        current.high += high * high;
        periodic += periodicAlpha * (x - periodic);
        if (i % stride == 0)
            periodicity.push_back(periodic);

        if ((i + 1) % hop != 0)
            continue;
        if (i + 1 >= 2 * hop) {
            const double energy = previous.total + current.total;
            const float rms = static_cast<float>(std::sqrt(energy / (2 * hop)));
            const float midRatio = static_cast<float>((previous.mid + current.mid) / (energy + 1e-20));
            const float highRatio = static_cast<float>((previous.high + current.high) / (energy + 1e-20));
            bool voiced = false;
            if (rms >= 0.001f && midRatio >= 0.15f) {
                const int n = static_cast<int>(periodicity.size());
                for (int lag = lagMin; lag <= lagMax && lag + 32 < n; ++lag) {
                    double dot = 0, aa = 0, bb = 0;
                    for (int j = lag; j < n; ++j) {
                        const float a = periodicity[static_cast<size_t>(j)];
                        const float b = periodicity[static_cast<size_t>(j - lag)];
                        dot += a * b;
                        aa += a * a;
                        bb += b * b;
                    }
                    if (dot > 0.0 && dot * dot > 0.68 * 0.68 * aa * bb) {
                        voiced = true;
                        break;
                    }
                }
            }
            frames.push_back({rms, midRatio, highRatio, voiced});
            peakRms = std::max(peakRms, rms);
            const auto firstPeriodicIndex = [stride](int index) { return (index + stride - 1) / stride; };
            const int previousHopSamples = firstPeriodicIndex(i + 1 - hop) - firstPeriodicIndex(i + 1 - 2 * hop);
            periodicity.erase(periodicity.begin(), periodicity.begin() + previousHopSamples);
        }
        previous = current;
        current = {};
    }

    Regions regions;
    const double step = hop / sampleRate;
    const auto classify = [&](const Frame& f) {
        if (f.voiced || f.mid < 0.15f || f.rms < std::max(0.001f, peakRms * 0.015f))
            return 0;
        return f.high >= 0.19f ? 2 : 1;
    };
    for (size_t i = 0; i < frames.size();) {
        const int type = classify(frames[i]);
        if (type == 0) {
            ++i;
            continue;
        }
        size_t end = i + 1;
        while (end < frames.size() && classify(frames[end]) == type)
            ++end;
        const Kind kind = type == 1 ? Kind::Breath : Kind::Sibilant;
        if (end - i >= (kind == Kind::Breath ? 5u : 2u))
            regions.push_back({(i + 0.5) * step, (end + 0.5) * step, kind, defaultGain(kind)});
        i = end;
    }
    return regions;
}

inline constexpr double referenceFilterRate = 44100.0;
inline constexpr int referenceFilterRadius = 12;
inline constexpr double maxSampleRate = 768000.0;
inline constexpr int maxFilterRadius =
    static_cast<int>(referenceFilterRadius * maxSampleRate / referenceFilterRate) + 1;

struct LowPass {
    int radius = 0;
    std::array<float, 2 * maxFilterRadius + 1> taps{};
};

inline LowPass makeLowPass(double sampleRate)
{
    constexpr double pi = 3.141592653589793;
    const double cutoff = std::min(4600.0 / sampleRate, 0.45);
    LowPass low{};
    low.radius = std::max(1, static_cast<int>(std::ceil(
        referenceFilterRadius * std::min(sampleRate, maxSampleRate) / referenceFilterRate)));
    float sum = 0.0f;
    for (int i = -low.radius; i <= low.radius; ++i) {
        const double phase = pi * i / low.radius;
        const double window = 0.42 + 0.5 * std::cos(phase) + 0.08 * std::cos(2.0 * phase);
        const double sinc = i == 0 ? 2.0 * cutoff : std::sin(2.0 * pi * cutoff * i) / (pi * i);
        auto& tap = low.taps[static_cast<size_t>(i + low.radius)];
        tap = static_cast<float>(window * sinc);
        sum += tap;
    }
    for (int i = 0; i <= 2 * low.radius; ++i)
        low.taps[static_cast<size_t>(i)] /= sum;
    return low;
}

inline float linearGain(float db) { return std::exp(db * 0.11512925465f); }

struct EdgeFades {
    bool fadeIn = false;
    bool fadeOut = false;
};

inline float ramp(const Region& region, double sourceTime, EdgeFades edges = {})
{
    return static_cast<float>(std::clamp(
        std::min(sourceTime - region.begin + (edges.fadeIn ? 0.0 : region.fadeInOffset),
                 region.end - sourceTime + (edges.fadeOut ? 0.0 : region.fadeOutOffset))
            / fadeSeconds, 0.0, 1.0));
}

inline float applyBreath(float sample, float attenuation)
{
    return sample * (1.0f - attenuation);
}

inline float applySibilant(const float* center, const LowPass& low, float attenuation)
{
    float high = 0.0f;
    for (int i = -low.radius; i <= low.radius; ++i)
        high += low.taps[static_cast<size_t>(i + low.radius)] * (*center - center[i]);
    return *center - attenuation * high;
}

} // namespace OpenTune::VocalCleanup
