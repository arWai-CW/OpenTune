#include "Formant/EnvelopeWarp.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
double energy(const std::vector<float>& bins)
{
    double result = 0.0;
    for (const double bin : bins)
        result += bin * bin;
    return result;
}

bool testShift(int semitones)
{
    constexpr auto binHz = 10.0f;
    constexpr auto sourceF0 = 100.0f;
    constexpr auto resonanceHz = 1800.0f;
    std::vector<float> source(2206, 0.0f);
    for (int k = 10; k < static_cast<int>(source.size()); k += 10)
    {
        const float distance = (k * binHz - resonanceHz) / 420.0f;
        source[k] = 0.01f + std::exp(-0.5f * distance * distance);
    }
    auto shifted = source;
    OpenTune::Formant::EnvelopeWarp(semitones).apply(
        shifted.data(), static_cast<int>(shifted.size()), binHz, sourceF0);

    const auto peak = std::max_element(shifted.begin(), shifted.end()) - shifted.begin();
    const auto expected = resonanceHz * std::exp2(semitones / 12.0f);
    if (std::abs(peak * binHz - expected) > sourceF0)
        return false;
    if (std::abs(energy(shifted) / energy(source) - 1.0) > 1.0e-6)
        return false;
    for (std::size_t k = 0; k < shifted.size(); ++k)
        if (!std::isfinite(shifted[k]) || ((source[k] == 0.0f) != (shifted[k] == 0.0f)))
            return false;
    return true;
}

bool testBypass()
{
    const std::vector<float> source{0.0f, 1.0f, 0.2f, 0.01f, 0.6f};
    auto result = source;
    OpenTune::Formant::EnvelopeWarp(0).apply(result.data(), 5, 100.0f, 100.0f);
    OpenTune::Formant::EnvelopeWarp(6).apply(result.data(), 5, 100.0f, 0.0f);
    OpenTune::Formant::EnvelopeWarp(-6).apply(result.data(), 5, 100.0f, 100.0f, 0.0f);
    std::vector<float> silence(5, 0.0f);
    OpenTune::Formant::EnvelopeWarp(6).apply(silence.data(), 5, 100.0f, 100.0f);
    return result == source && std::all_of(silence.begin(), silence.end(), [](float bin) { return bin == 0.0f; });
}
}

int main()
{
    if (!testBypass() || !testShift(6) || !testShift(-6))
    {
        std::fputs("FormantEnvelopeTests failed: bypass or spectral-envelope shift\n", stderr);
        return 1;
    }
    std::puts("FormantEnvelopeTests passed");
}
