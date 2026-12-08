#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace OpenTune::Formant {

constexpr int kMaxSemitones = 6;

constexpr int clampSemitones(int semitones) noexcept
{
    return std::clamp(semitones, -kMaxSemitones, kMaxSemitones);
}

class EnvelopeWarp {
public:
    explicit EnvelopeWarp(int semitones)
        : ratio_(std::exp2(clampSemitones(semitones) / 12.0f)) {}

    void apply(float* magnitudes, int bins, float binHz, float sourceF0, float strength = 1.0f)
    {
        if (ratio_ == 1.0f || !(sourceF0 > 0.0f) || !std::isfinite(sourceF0)
            || !(strength > 0.0f) || !(binHz > 0.0f) || bins < 3)
            return;

        const auto peak = *std::max_element(magnitudes, magnitudes + bins);
        if (!(peak > 0.0f) || !std::isfinite(peak))
            return;

        // Two box passes give a triangular envelope estimate over neighbouring harmonics.
        const float halfWidth = std::clamp(std::clamp(sourceF0, 100.0f, 700.0f) / (2.0f * binHz),
                                           0.5f, static_cast<float>(bins - 1));
        const int radius = static_cast<int>(halfWidth + 0.5f);
        const float edgeWeight = halfWidth + 0.5f - radius;
        smooth(magnitudes, bins, radius, edgeWeight, smoothed_);
        smooth(smoothed_.data(), bins, radius, edgeWeight, envelope_);

        constexpr float maxGain = 4.0f;
        const float floor = peak * 1.0e-4f;
        const float upperHz = std::min(10000.0f, static_cast<float>(bins - 1) * binHz);
        double before = 0.0;
        double after = 0.0;
        for (int k = 0; k < bins; ++k)
        {
            const float at = std::min(k / ratio_, static_cast<float>(bins - 1));
            const int low = static_cast<int>(at);
            const float fraction = at - low;
            const float warped = envelope_[low]
                + fraction * (envelope_[std::min(low + 1, bins - 1)] - envelope_[low]);
            const float gain = std::clamp((warped + floor) / (envelope_[k] + floor),
                                          1.0f / maxGain, maxGain);
            const float hz = k * binHz;
            const float blend = std::min(strength, 1.0f) * std::clamp(hz / 150.0f, 0.0f, 1.0f)
                * std::clamp((upperHz - hz) / (0.25f * upperHz), 0.0f, 1.0f);
            const double dry = magnitudes[k];
            magnitudes[k] *= 1.0f + blend * (gain - 1.0f);
            before += dry * dry;
            after += static_cast<double>(magnitudes[k]) * magnitudes[k];
        }
        const auto level = static_cast<float>(std::sqrt(before / after));
        for (int k = 0; k < bins; ++k)
            magnitudes[k] *= level;
    }

private:
    void smooth(const float* input, int bins, int radius, float edgeWeight, std::vector<float>& output)
    {
        prefix_.resize(static_cast<std::size_t>(bins) + 1);
        prefix_.front() = 0.0;
        for (int k = 0; k < bins; ++k)
            prefix_[k + 1] = prefix_[k] + input[k];

        output.resize(static_cast<std::size_t>(bins));
        for (int k = 0; k < bins; ++k)
        {
            const int first = std::max(k - radius + 1, 0);
            const int end = std::min(k + radius, bins);
            double sum = prefix_[end] - prefix_[first];
            float weight = static_cast<float>(end - first);
            if (k - radius >= 0)
            {
                sum += edgeWeight * input[k - radius];
                weight += edgeWeight;
            }
            if (k + radius < bins)
            {
                sum += edgeWeight * input[k + radius];
                weight += edgeWeight;
            }
            output[k] = static_cast<float>(sum / weight);
        }
    }

    float ratio_;
    std::vector<double> prefix_;
    std::vector<float> smoothed_;
    std::vector<float> envelope_;
};

} // namespace OpenTune::Formant
