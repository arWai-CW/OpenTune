#include "VocoderTimbre.h"

#include <juce_dsp/juce_dsp.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>

namespace OpenTune {
namespace {

constexpr int fftOrder = 11;
constexpr int fftSize = 1 << fftOrder;
constexpr int bins = fftSize / 2 + 1;
constexpr int stride = 256;
constexpr int frequencyRadius = 48;
constexpr int timeRadius = 8;
using Spectrum = std::array<float, bins>;
using FftBuffer = std::array<float, 2 * fftSize>;

template<int sigma>
auto gaussian()
{
    constexpr int radius = 4 * sigma;
    std::array<float, 2 * radius + 1> kernel{};
    for (int i = -radius; i <= radius; ++i)
        kernel[static_cast<size_t>(i + radius)] =
            std::exp(-0.5f * (i * i) / (sigma * sigma));
    const float sum = std::accumulate(kernel.begin(), kernel.end(), 0.0f);
    for (float& weight : kernel)
        weight /= sum;
    return kernel;
}

int reflect(int i, int size)
{
    while (i < 0 || i >= size)
        i = i < 0 ? -1 - i : 2 * size - 1 - i;
    return i;
}

const auto hann = [] {
    std::array<float, fftSize> window{};
    for (int i = 0; i < fftSize; ++i)
        window[static_cast<size_t>(i)] =
            0.5f - 0.5f * std::cos(juce::MathConstants<float>::twoPi * i / fftSize);
    return window;
}();

void transform(const juce::dsp::FFT& fft, const std::vector<float>& signal,
               int start, FftBuffer& output)
{
    output.fill(0.0f);
    for (int i = std::max(0, -start); i < std::min(fftSize, static_cast<int>(signal.size()) - start); ++i)
        output[static_cast<size_t>(i)] = signal[static_cast<size_t>(start + i)] * hann[static_cast<size_t>(i)];
    fft.performRealOnlyForwardTransform(output.data(), true);
}

float logMagnitude(const FftBuffer& buffer, size_t bin)
{
    constexpr float floor = 0.015f;
    const float re = buffer[2 * bin];
    const float im = buffer[2 * bin + 1];
    return 0.5f * std::log(std::max(floor * floor, re * re + im * im));
}

void matchEnvelope(std::vector<float>& wet, const std::vector<float>& dry, int sampleRate)
{
    static const auto frequencyKernel = gaussian<12>();
    static const auto timeKernel = gaussian<2>();
    thread_local juce::dsp::FFT fft(fftOrder);
    const auto length = static_cast<int>(wet.size());
    const int frames = 1 + length / stride;
    std::vector<Spectrum> envelope(static_cast<size_t>(frames));
    FftBuffer wetFft{}, dryFft{};
    std::array<float, bins + 2 * frequencyRadius> padded{};
    for (int frame = 0; frame < frames; ++frame)
    {
        const int start = frame * stride - fftSize / 2;
        transform(fft, wet, start, wetFft);
        transform(fft, dry, start, dryFft);
        for (int bin = 0; bin < bins; ++bin)
            padded[static_cast<size_t>(bin + frequencyRadius)] =
                logMagnitude(dryFft, static_cast<size_t>(bin)) -
                logMagnitude(wetFft, static_cast<size_t>(bin));
        for (int i = 0; i < frequencyRadius; ++i)
        {
            padded[static_cast<size_t>(frequencyRadius - 1 - i)] = padded[static_cast<size_t>(frequencyRadius + i)];
            padded[static_cast<size_t>(frequencyRadius + bins + i)] = padded[static_cast<size_t>(frequencyRadius + bins - 1 - i)];
        }
        auto& smooth = envelope[static_cast<size_t>(frame)];
        for (int bin = 0; bin < bins; ++bin)
            smooth[static_cast<size_t>(bin)] = std::inner_product(
                frequencyKernel.begin(), frequencyKernel.end(), padded.begin() + bin, 0.0f);
    }

    Spectrum strength{};
    for (int bin = 0; bin < bins; ++bin)
    {
        const float hz = static_cast<float>(bin) * sampleRate / fftSize;
        strength[static_cast<size_t>(bin)] = std::clamp((hz - 600.0f) / 1100.0f, 0.0f, 1.0f);
    }

    std::vector<float> output(wet.size(), 0.0f);
    std::vector<float> norm(wet.size(), 0.0f);
    for (int frame = 0; frame < frames; ++frame)
    {
        const int start = frame * stride - fftSize / 2;
        transform(fft, wet, start, wetFft);
        Spectrum ratio{};
        for (int t = -timeRadius; t <= timeRadius; ++t)
        {
            const auto& row = envelope[static_cast<size_t>(reflect(frame + t, frames))];
            const float weight = timeKernel[static_cast<size_t>(t + timeRadius)];
            for (size_t bin = 0; bin < ratio.size(); ++bin)
                ratio[bin] += weight * row[bin];
        }
        for (size_t bin = 0; bin < ratio.size(); ++bin)
        {
            const float gain = std::exp(strength[bin] * std::clamp(ratio[bin], -0.69f, 0.69f));
            wetFft[2 * bin] *= gain;
            wetFft[2 * bin + 1] *= gain;
        }
        fft.performRealOnlyInverseTransform(wetFft.data());
        for (int i = std::max(0, -start); i < std::min(fftSize, length - start); ++i)
        {
            const auto sample = static_cast<size_t>(start + i);
            const float window = hann[static_cast<size_t>(i)];
            output[sample] += wetFft[static_cast<size_t>(i)] * window;
            norm[sample] += window * window;
        }
    }
    for (size_t i = 0; i < wet.size(); ++i)
        wet[i] = output[i] / norm[i];
}

void restoreUnvoiced(std::vector<float>& wet, const std::vector<float>& dry,
                     const std::vector<float>& f0, const std::vector<float>& voiced,
                     int sampleRate, int hopSize, const std::vector<float>* spliceWeights,
                     size_t spliceStartSample)
{
    const auto frames = voiced.size();
    const auto isUnvoiced = [&](size_t frame) {
        return f0[frame] > 0.f && voiced[frame] == 0.f;
    };
    const auto safe = [&](size_t frame) {
        return isUnvoiced(frame) && (frame == 0 || isUnvoiced(frame - 1))
            && (frame + 1 == frames || isUnvoiced(frame + 1));
    };
    const auto ramp = static_cast<size_t>(std::max(1L, std::lround(0.008 * sampleRate)));
    const auto isSpliceFade = [&](size_t sample) {
        if (sample < spliceStartSample || sample - spliceStartSample >= spliceWeights->size())
            return false;
        const float weight = (*spliceWeights)[sample - spliceStartSample];
        return weight > 0.0f && weight < 1.0f;
    };
    const auto mixDry = [&](size_t start, size_t end) {
        for (size_t i = start; i < end; ++i)
        {
            const size_t left = start == 0 ? ramp : i - start;
            const size_t right = end == wet.size() ? ramp : end - 1 - i;
            const size_t edge = std::min(left, right);
            if (edge >= ramp)
                wet[i] = dry[i];
            else
            {
                const float t = static_cast<float>(edge) / static_cast<float>(ramp);
                const float dryWeight = t * t * (3.0f - 2.0f * t);
                wet[i] += dryWeight * (dry[i] - wet[i]);
            }
        }
    };
    for (size_t frame = 0; frame < frames;)
    {
        if (!safe(frame))
        {
            ++frame;
            continue;
        }
        const size_t first = frame++;
        while (frame < frames && safe(frame))
            ++frame;
        const size_t start = first * static_cast<size_t>(hopSize);
        const size_t end = frame * static_cast<size_t>(hopSize);
        if (spliceWeights == nullptr)
        {
            mixDry(start, end);
            continue;
        }
        for (size_t i = start; i < end;)
        {
            while (i < end && isSpliceFade(i))
                ++i;
            const size_t restorableStart = i;
            while (i < end && !isSpliceFade(i))
                ++i;
            mixDry(restorableStart, i);
        }
    }
}

} // namespace

void preserveVocoderTimbre(std::vector<float>& wet, const std::vector<float>& dry,
                           const std::vector<float>& f0, const std::vector<float>& voiced,
                           int sampleRate, int hopSize, int formantSemitones,
                           const std::vector<float>* spliceWeights, size_t spliceStartSample)
{
    if (formantSemitones != 0 || wet.empty() || wet.size() != dry.size() || sampleRate <= 0
        || hopSize <= 0 || wet.size() % static_cast<size_t>(hopSize) != 0
        || voiced.size() != wet.size() / static_cast<size_t>(hopSize) || f0.size() != voiced.size())
        return;

    matchEnvelope(wet, dry, sampleRate);
    restoreUnvoiced(wet, dry, f0, voiced, sampleRate, hopSize, spliceWeights, spliceStartSample);
}

} // namespace OpenTune
