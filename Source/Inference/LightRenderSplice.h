#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "../DSP/AutoTunePeriodDetector.h"
#include "../DSP/AutoTunePitchShifter.h"
#include "../DSP/PitchShiftRateContract.h"

namespace OpenTune {

/// Corrections closer than this to the source F0 are treated as no correction,
/// so a note moved back to where it was renders as the untouched source.
constexpr float kIdentityToleranceCents = 1.0f;
/// Out-of-contract frames are rendered by the vocoder; the light render keeps
/// following the target as closely as its contract allows so both renders
/// share a pitch trajectory at the seams.
constexpr float kLightClampCents = 70.0f;
/// Detector-invalid runs shorter than this pass through the light render
/// uncorrected (onsets, breath, consonant edges); longer runs go to the vocoder.
constexpr double kMaxLightInvalidRunSeconds = 0.040;
/// A vocoder region grows into neighbouring frames while the light render's
/// smoothed pitch is this far from the requested pitch, so seams never jump.
constexpr double kSeamPitchToleranceCents = 3.0;
constexpr int kSeamMismatchMinSamples = 32;
constexpr double kSpliceFadeSeconds = 0.020;
constexpr double kSpliceSearchSeconds = 0.015;
constexpr double kSpliceDilateSeconds = 0.005;
constexpr double kSpliceMergeGapSeconds = 0.050;

inline int chunkFrameAtSample(int sampleIndex, double samplesPerF0Frame,
                              double firstSampleFramePhase, int numF0Frames)
{
    return std::clamp(
        static_cast<int>(std::floor(firstSampleFramePhase
            + static_cast<double>(sampleIndex) / samplesPerF0Frame)),
        0, numF0Frames - 1);
}

/// Zeroes chunk-local correction frames that sit within
/// kIdentityToleranceCents of the source F0.
inline void clearIdentityCorrections(std::vector<float>& correctedF0,
                                     const std::vector<float>& originalF0,
                                     int f0StartFrame)
{
    const double tolerance = static_cast<double>(kIdentityToleranceCents);
    for (size_t i = 0; i < correctedF0.size(); ++i) {
        const int globalFrame = f0StartFrame + static_cast<int>(i);
        if (globalFrame < 0 || globalFrame >= static_cast<int>(originalF0.size()))
            continue;
        const float corrected = correctedF0[i];
        const float original = originalF0[static_cast<size_t>(globalFrame)];
        if (corrected <= 0.0f || original <= 0.0f)
            continue;
        const double cents = 1200.0 * std::log2(
            static_cast<double>(corrected) / static_cast<double>(original));
        if (std::fabs(cents) < tolerance)
            correctedF0[i] = 0.0f;
    }
}

struct LightRenderPlan
{
    /// Chunk-local target for the light render.
    std::vector<float> dspTarget;
    /// Chunk-local frames the vocoder must render.
    std::vector<uint8_t> vocoderFrames;
    bool needsVocoder = false;
};

/// Splits a chunk between the light render and the vocoder per frame instead
/// of sending the whole chunk to the vocoder when one frame needs it.
inline LightRenderPlan planLightRender(
    const std::vector<float>& correctedF0,
    const float* originalF0,
    int numF0Frames,
    const AutoTunePeriodDetector::DetectedPeriod* detectorPeriods,
    int numSamples,
    double sampleRate,
    double f0FrameRate,
    double firstSampleFramePhase,
    const bool* snapModeFrames = nullptr)
{
    LightRenderPlan plan;
    const int frames = std::min(numF0Frames, static_cast<int>(correctedF0.size()));
    plan.dspTarget.assign(correctedF0.begin(), correctedF0.end());
    plan.vocoderFrames.assign(correctedF0.size(), 0);
    if (frames <= 0)
        return plan;

    const auto active = [&](int f) {
        return correctedF0[static_cast<size_t>(f)] > 0.0f && originalF0[f] > 0.0f;
    };
    const double clampRatio = std::exp2(static_cast<double>(kLightClampCents) / 1200.0);
    for (int f = 0; f < frames; ++f) {
        if (!active(f))
            continue;
        const double original = static_cast<double>(originalF0[f]);
        const double rate = static_cast<double>(correctedF0[static_cast<size_t>(f)]) / original;
        if (isPitchShiftRateWithinCents(rate, kPitchShiftThresholdCents))
            continue;
        plan.vocoderFrames[static_cast<size_t>(f)] = 1;
        plan.dspTarget[static_cast<size_t>(f)] = static_cast<float>(
            rate > 1.0 ? original * clampRatio : original / clampRatio);
    }

    if (detectorPeriods != nullptr && numSamples > 0) {
        const double samplesPerF0Frame = sampleRate / f0FrameRate;
        const auto frameAt = [&](int i) {
            return chunkFrameAtSample(i, samplesPerF0Frame, firstSampleFramePhase, frames);
        };
        const auto invalidAt = [&](int i) {
            const auto& det = detectorPeriods[i];
            return !(det.valid && det.periodSamples > 0.0f);
        };

        // Invalid runs are measured in samples, not in the frames they touch.
        const int maxLightRunSamples = std::max(1, static_cast<int>(
            std::ceil(kMaxLightInvalidRunSeconds * sampleRate)));
        for (int i = 0; i < numSamples;) {
            if (!(active(frameAt(i)) && invalidAt(i))) { ++i; continue; }
            int end = i;
            while (end < numSamples && active(frameAt(end)) && invalidAt(end))
                ++end;
            const bool longRun = end - i >= maxLightRunSamples;
            for (int k = i; k < end; ++k) {
                const auto f = static_cast<size_t>(frameAt(k));
                plan.dspTarget[f] = 0.0f;
                if (longRun)
                    plan.vocoderFrames[f] = 1;
            }
            i = end;
        }

        // Follow the light render's smoothed rate the way the shifter applies
        // it (detector period, update events, contract hold) and grow each
        // vocoder region over neighbouring frames where it stays away from
        // the requested pitch, e.g. while it glides back from the clamped
        // target after a large correction. Mismatches shorter than
        // kSeamMismatchMinSamples (a held rate between two detector updates)
        // do not count.
        const auto requestedCents = [&](const std::vector<float>& track, int f, int i) {
            const float value = track[static_cast<size_t>(f)];
            if (!(value > 0.0f))
                return 0.0;
            return 1200.0 * std::log2(static_cast<double>(value)
                * static_cast<double>(detectorPeriods[i].periodSamples) / sampleRate);
        };
        const double contractCents = static_cast<double>(kPitchShiftThresholdCents);
        std::vector<int> mismatchSamples(static_cast<size_t>(frames), 0);
        double lightCents = 0.0;
        for (int i = 0; i < numSamples; ++i) {
            const int f = frameAt(i);
            if (invalidAt(i)) {
                lightCents = 0.0;
                if (std::fabs(active(f) ? 1200.0 * std::log2(static_cast<double>(
                        correctedF0[static_cast<size_t>(f)]) / static_cast<double>(originalF0[f])) : 0.0)
                    >= kSeamPitchToleranceCents)
                    ++mismatchSamples[static_cast<size_t>(f)];
                continue;
            }
            const double target = requestedCents(plan.dspTarget, f, i);
            const double keep = snapModeFrames != nullptr && snapModeFrames[f]
                ? 0.0 : AutoTunePitchShifter::kDecayPerTrackingUpdate;
            if (detectorPeriods[i].trackingUpdated && std::fabs(target) <= contractCents)
                lightCents = target + (lightCents - target) * keep;
            if (std::fabs(lightCents - requestedCents(correctedF0, f, i)) >= kSeamPitchToleranceCents)
                ++mismatchSamples[static_cast<size_t>(f)];
        }
        std::vector<uint8_t> seamMismatch(static_cast<size_t>(frames), 0);
        for (int f = 0; f < frames; ++f)
            seamMismatch[static_cast<size_t>(f)] =
                mismatchSamples[static_cast<size_t>(f)] >= kSeamMismatchMinSamples ? 1 : 0;
        const auto seed = plan.vocoderFrames;
        for (int f = 0; f < frames; ++f) {
            if (!seed[static_cast<size_t>(f)])
                continue;
            for (int g = f + 1; g < frames && !seed[static_cast<size_t>(g)]
                     && seamMismatch[static_cast<size_t>(g)]; ++g)
                plan.vocoderFrames[static_cast<size_t>(g)] = 1;
            for (int g = f - 1; g >= 0 && !seed[static_cast<size_t>(g)]
                     && seamMismatch[static_cast<size_t>(g)]; --g)
                plan.vocoderFrames[static_cast<size_t>(g)] = 1;
        }
    }

    plan.needsVocoder = std::any_of(plan.vocoderFrames.begin(), plan.vocoderFrames.end(),
                                    [](uint8_t v) { return v != 0; });
    return plan;
}

/// Per-sample vocoder weight (0 = light render, 1 = vocoder). Regions are
/// merged across short gaps and widened slightly; each seam is a raised-cosine
/// crossfade outside the region, placed at the quietest nearby point of the
/// source so it lands in a breath or consonant when one is close.
inline std::vector<float> buildVocoderSpliceWeights(
    const std::vector<uint8_t>& vocoderFrames,
    int numSamples,
    double sampleRate,
    double f0FrameRate,
    double firstSampleFramePhase,
    const float* sourceAudio)
{
    std::vector<float> weights(static_cast<size_t>(std::max(0, numSamples)), 0.0f);
    const int frames = static_cast<int>(vocoderFrames.size());
    if (numSamples <= 0 || frames <= 0)
        return weights;

    const double samplesPerF0Frame = sampleRate / f0FrameRate;
    struct Region { int start; int end; };
    std::vector<Region> regions;
    for (int i = 0; i < numSamples; ++i) {
        const bool masked = vocoderFrames[static_cast<size_t>(chunkFrameAtSample(
            i, samplesPerF0Frame, firstSampleFramePhase, frames))] != 0;
        if (!masked)
            continue;
        if (!regions.empty() && regions.back().end == i)
            regions.back().end = i + 1;
        else
            regions.push_back({i, i + 1});
    }
    if (regions.empty())
        return weights;

    const int mergeGap = static_cast<int>(kSpliceMergeGapSeconds * sampleRate);
    const int dilate = static_cast<int>(kSpliceDilateSeconds * sampleRate);
    const int fade = std::max(2, static_cast<int>(kSpliceFadeSeconds * sampleRate));
    const int search = static_cast<int>(kSpliceSearchSeconds * sampleRate);
    std::vector<Region> merged;
    for (const auto& r : regions) {
        if (!merged.empty() && r.start - merged.back().end < mergeGap)
            merged.back().end = r.end;
        else
            merged.push_back(r);
    }

    std::vector<double> energyPrefix(static_cast<size_t>(numSamples) + 1, 0.0);
    for (int i = 0; i < numSamples; ++i) {
        const double x = sourceAudio != nullptr ? static_cast<double>(sourceAudio[i]) : 0.0;
        energyPrefix[static_cast<size_t>(i) + 1] = energyPrefix[static_cast<size_t>(i)] + x * x;
    }
    const auto energy = [&](int a, int b) {
        a = std::clamp(a, 0, numSamples);
        b = std::clamp(b, 0, numSamples);
        return energyPrefix[static_cast<size_t>(b)] - energyPrefix[static_cast<size_t>(a)];
    };
    // Equal-power fade：light render 與 vocoder 是相位不相關的兩股音訊，
    // 等增益余弦 fade 在中點損失 3dB 振幅（聽感像瞬間凹陷），
    // 等功率 fade 保持混合區間總能量恆定。
    const auto ramp = [&](int k) {
        const double x = (static_cast<double>(k) + 0.5) / static_cast<double>(fade);
        return static_cast<float>(std::sin(1.57079632679489661923 * x));
    };
    const auto rampOver = [](int k, int length) {
        const double x = (static_cast<double>(k) + 0.5) / static_cast<double>(length);
        return static_cast<float>(std::sin(1.57079632679489661923 * x));
    };
    const auto raise = [&](int i, float w) {
        if (i >= 0 && i < numSamples)
            weights[static_cast<size_t>(i)] = std::max(weights[static_cast<size_t>(i)], w);
    };
    constexpr int kSearchStep = 32;

    for (const auto& r : merged) {
        const int start = std::max(0, r.start - dilate);
        const int end = std::min(numSamples, r.end + dilate);
        for (int i = start; i < end; ++i)
            raise(i, 1.0f);

        if (start > 0 && start < fade) {
            // Not enough room before the chunk start: fade in from its first sample.
            for (int k = 0; k < start; ++k)
                raise(k, rampOver(k, start));
        }
        else if (start > 0) {
            int bestEnd = start;
            double bestEnergy = energy(start - fade, start);
            for (int fe = start - kSearchStep; fe >= start - search && fe - fade >= 0; fe -= kSearchStep) {
                const double e = energy(fe - fade, fe);
                if (e < bestEnergy) { bestEnergy = e; bestEnd = fe; }
            }
            for (int i = bestEnd; i < start; ++i)
                raise(i, 1.0f);
            for (int k = 0; k < fade; ++k)
                raise(bestEnd - fade + k, ramp(k));
        }
        if (end < numSamples && numSamples - end < fade) {
            // Not enough room before the chunk end: fade out by its last
            // sample so the next chunk does not start against a vocoder edge.
            const int room = numSamples - end;
            for (int k = 0; k < room; ++k)
                raise(end + k, rampOver(room - 1 - k, room));
        }
        else if (end < numSamples) {
            int bestStart = end;
            double bestEnergy = energy(end, end + fade);
            for (int fs = end + kSearchStep; fs <= end + search && fs + fade <= numSamples; fs += kSearchStep) {
                const double e = energy(fs, fs + fade);
                if (e < bestEnergy) { bestEnergy = e; bestStart = fs; }
            }
            for (int i = end; i < bestStart; ++i)
                raise(i, 1.0f);
            for (int k = 0; k < fade; ++k)
                raise(bestStart + k, ramp(fade - 1 - k));
        }
    }
    return weights;
}

/// Light-render audio kept for splicing with the vocoder render of the same chunk.
struct VocoderSplicePayload
{
    /// Channel planes, numChannels * weights.size() samples.
    std::vector<float> lightAudio;
    std::vector<float> weights;
    int numChannels = 1;
};

/// Mixes the mono vocoder render into every light-render channel plane.
inline std::vector<float> spliceVocoderIntoLight(const VocoderSplicePayload& payload,
                                                 const std::vector<float>& vocoderAudio)
{
    const size_t frames = payload.weights.size();
    if (vocoderAudio.size() != frames
        || payload.lightAudio.size() != frames * static_cast<size_t>(payload.numChannels))
        return {};
    std::vector<float> out(payload.lightAudio.size());
    for (int ch = 0; ch < payload.numChannels; ++ch) {
        const size_t base = static_cast<size_t>(ch) * frames;
        for (size_t i = 0; i < frames; ++i) {
            const float w = payload.weights[i];
            // 與 ramp 匹配的等功率混合：w 走 sin 曲線，light 權重走對應 cos。
            const float lw = w == 0.0f ? 1.0f
                : static_cast<float>(std::cos(std::asin(
                      std::clamp(static_cast<double>(w), 0.0, 1.0))));
            out[base + i] = w == 0.0f ? payload.lightAudio[base + i]
                : w * vocoderAudio[i] + lw * payload.lightAudio[base + i];
        }
    }
    return out;
}

} // namespace OpenTune