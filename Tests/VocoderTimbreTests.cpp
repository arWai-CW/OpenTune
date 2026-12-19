#include "Inference/LightRenderSplice.h"
#include "Reference/VocoderTimbre.h"
#include "TestAssert.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

constexpr int sampleRate = 44100;
constexpr int hop = 512;
constexpr int frames = 16;
constexpr int samples = frames * hop;

float sine(int sample, float frequency)
{
    return std::sin(6.28318530718f * frequency * sample / sampleRate);
}

void testIdentityAndFormantSkip()
{
    std::vector<float> dry(samples);
    for (int i = 0; i < samples; ++i)
        dry[i] = 0.4f * sine(i, 220.0f) + 0.2f * sine(i, 3200.0f);
    const std::vector<float> f0(frames, 220.0f);
    const std::vector<float> voiced(frames, 1.0f);
    auto equal = dry;
    OpenTune::preserveVocoderTimbre(equal, dry, f0, voiced, sampleRate, hop, 0);
    check(std::equal(equal.begin(), equal.end(), dry.begin(),
                     [](float a, float b) { return std::abs(a - b) < 1.0e-5f; }),
          "matching identical envelopes should reconstruct the input");

    const std::vector<float> unvoiced(frames, 0.0f);
    std::vector<float> wet(samples, 0.0f);
    const auto original = wet;
    OpenTune::preserveVocoderTimbre(wet, dry, f0, unvoiced, sampleRate, hop, -3);
    check(wet == original, "formant shifts should skip both envelope and dry retention");
}

void testEnvelope()
{
    std::vector<float> wet(samples), dry(samples);
    for (int i = 0; i < samples; ++i)
    {
        wet[i] = 0.2f * sine(i, 220.0f) + 0.10f * sine(i, 3200.0f);
        dry[i] = 0.4f * sine(i, 220.0f) + 0.18f * sine(i, 3200.0f);
    }
    const std::vector<float> f0(frames, 220.0f);
    const std::vector<float> voiced(frames, 1.0f);
    OpenTune::preserveVocoderTimbre(wet, dry, f0, voiced, sampleRate, hop, 0);
    float low = 0.0f, high = 0.0f;
    constexpr int start = 2048;
    constexpr int end = samples - start;
    for (int i = start; i < end; ++i)
    {
        low += wet[i] * sine(i, 220.0f);
        high += wet[i] * sine(i, 3200.0f);
    }
    low *= 2.0f / (end - start);
    high *= 2.0f / (end - start);
    check(std::abs(low - 0.2f) < 0.003f, "envelope match should leave the low band alone");
    check(high > 0.11f && high < 0.19f, "envelope match should move high-band gain toward dry");
}

void testUnvoicedRamps()
{
    const std::vector<float> dry(samples, 0.5f);
    std::vector<float> wet(samples, 0.0f);
    std::vector<float> f0(frames, 220.0f);
    std::vector<float> voiced(frames, 1.0f);
    std::fill(voiced.begin() + 3, voiced.begin() + 11, 0.0f);
    voiced[13] = voiced[14] = voiced[15] = 0.0f;
    f0[13] = f0[14] = f0[15] = 0.0f;
    OpenTune::preserveVocoderTimbre(wet, dry, f0, voiced, sampleRate, hop, 0);
    constexpr int start = 4 * hop;
    constexpr int end = 10 * hop;
    constexpr int ramp = 353;
    check(wet[start] == 0.0f && wet[end - 1] == 0.0f, "keep a guard frame on either side of the dry span");
    check(wet[start + ramp] == 0.5f && wet[end - ramp - 1] == 0.5f,
          "confidently unvoiced interiors should return exact dry");
    check(wet[start + ramp / 2] > 0.15f && wet[start + ramp / 2] < 0.35f,
          "dry retention should blend continuously through the 8 ms transition");
    for (int i = start; i <= end; ++i)
        check(std::abs(wet[i] - wet[i - 1]) < 0.003f, "dry retention should not introduce a discontinuity");
    check(wet[14 * hop] == 0.0f, "zero F0 is not evidence of confidently unvoiced audio");
}

void testUnvoicedSpliceFade()
{
    constexpr int coreStart = 3 * hop + 113;
    constexpr int coreLength = 9 * hop;
    constexpr int fadeStart = 2 * hop + 17;
    constexpr int fadeEnd = fadeStart + 512;
    constexpr int midpoint = (fadeStart + fadeEnd) / 2;
    constexpr float dryLevel = 0.25f;
    const std::vector<float> dry(samples, dryLevel);
    const std::vector<float> f0(frames, 220.0f);
    const std::vector<float> unvoiced(frames, 0.0f);
    std::vector<float> wet(samples, 0.0f);
    OpenTune::VocoderSplicePayload splice;
    splice.lightAudio.assign(coreLength, dryLevel);
    splice.weights.assign(coreLength, 0.0f);
    for (int i = fadeStart; i < fadeEnd; ++i)
        splice.weights[i] = std::sin(1.57079632679f * (i - fadeStart) / (fadeEnd - fadeStart));
    std::fill(splice.weights.begin() + fadeEnd, splice.weights.end(), 1.0f);

    OpenTune::preserveVocoderTimbre(wet, dry, f0, unvoiced, sampleRate, hop, 0,
                                  &splice.weights, coreStart);
    const std::vector<float> core(wet.begin() + coreStart, wet.begin() + coreStart + coreLength);
    const auto mixed = OpenTune::spliceVocoderIntoLight(splice, core);
    const auto duplicateDry = OpenTune::spliceVocoderIntoLight(splice, splice.lightAudio);
    check(duplicateDry[midpoint] > 1.4f * dryLevel, "equal-power splice boosts duplicate dry audio");
    check(core[midpoint] == 0.0f && mixed[midpoint] < dryLevel,
          "unvoiced restoration should not duplicate dry in an AUTO splice fade");
    check(core[fadeStart] == 0.0f && core[fadeEnd] == 0.0f && mixed[fadeEnd + 353] == dryLevel,
          "dry should return through its 8 ms ramp once the splice is wholly vocoder");
    for (int i = fadeStart - 353; i <= fadeEnd + 353; ++i)
        check(std::abs(core[i] - core[i - 1]) < 0.002f, "splice exclusion should preserve continuous dry ramps");
}

} // namespace

int main()
{
    testIdentityAndFormantSkip();
    testEnvelope();
    testUnvoicedRamps();
    testUnvoicedSpliceFade();
    return failures == 0 ? 0 : 1;
}
