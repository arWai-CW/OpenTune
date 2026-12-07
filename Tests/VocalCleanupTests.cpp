#include "VocalCleanup/VocalCleanupPlayback.h"
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace OpenTune::VocalCleanup;

namespace {
constexpr double rate = 44100.0;
constexpr double pi = 3.141592653589793;

void expect(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

float tone(double hz, int i)
{
    return static_cast<float>(std::sin(2.0 * pi * hz * i / rate));
}

void detectUnvoicedAudio()
{
    std::mt19937 random(45207);
    std::uniform_real_distribution<float> noise(-1.0f, 1.0f);
    float previous = 0.0f, previousDiff = 0.0f, breath = 0.0f;
    std::vector<float> audio(static_cast<size_t>(rate));
    for (int i = 0; i < static_cast<int>(audio.size()); ++i) {
        const double t = i / rate;
        const float next = noise(random);
        breath += 0.20f * (next - breath);
        const float diff = next - previous;
        if (t > 0.10 && t < 0.23)
            audio[static_cast<size_t>(i)] = 0.10f * breath;
        else if (t > 0.50 && t < 0.56)
            audio[static_cast<size_t>(i)] = 0.023f * (diff - previousDiff);
        else if (t > 0.34 && t < 0.72)
            audio[static_cast<size_t>(i)] = 0.20f * tone(200.0, i) + 0.08f * tone(1000.0, i);
        previousDiff = diff;
        previous = next;
    }

    const auto regions = detect(static_cast<int>(audio.size()), rate,
                                [&](int i) { return audio[static_cast<size_t>(i)]; });
    expect(regions.size() == 2, "detects two noise regions but not silence or voiced harmonics");
    expect(regions[0].kind == Kind::Breath && regions[0].begin < 0.14 && regions[0].end > 0.20,
           "identifies a breath outside a word");
    expect(regions[0].gainDb == -10.0f, "breath defaults to -10 dB");
    expect(regions[1].kind == Kind::Sibilant && regions[1].begin < 0.53 && regions[1].end > 0.53
           && regions[1].end < 0.59, "detects a sibilant between voiced frames inside a word");
}

void cleanupGainAndReadBoundaries()
{
    constexpr int count = 8192;
    juce::AudioBuffer<float> dry(2, count), whole(2, count), segmented(2, count);
    for (int i = 0; i < count; ++i) {
        dry.setSample(0, i, tone(400.0, i));
        dry.setSample(1, i, tone(10000.0, i));
    }
    for (auto* audio : { &whole, &segmented })
        for (int ch = 0; ch < 2; ++ch)
            audio->copyFrom(ch, 0, dry, ch, 0, count);
    // The source-time callback simulates a local 2x warp.
    const Regions regions{{0.01, 0.072, Kind::Breath, -10.0f},
                          {0.09, 0.34, Kind::Sibilant, -12.0f}};
    const auto apply = [&](auto& target, int start, int length) {
        applyPlayback(regions, rate, target, start, length,
            [start](int offset) { return 2.0 * (start + offset) / rate; },
            [&](int offset, int n, juce::AudioBuffer<float>& padded) {
                const int from = std::max(0, start + offset);
                const int to = std::min(count, start + offset + n);
                for (int ch = 0; ch < 2 && to > from; ++ch)
                    padded.copyFrom(ch, from - start - offset, dry, ch, from, to - from);
            });
    };
    apply(whole, 0, count);
    for (int start = 0; start < count; start += 127)
        apply(segmented, start, std::min(127, count - start));
    for (int ch = 0; ch < 2; ++ch)
        for (int i = 0; i < count; ++i)
            expect(std::abs(whole.getSample(ch, i) - segmented.getSample(ch, i)) < 1e-6f,
                   "render gain and filter do not change with audio block boundaries");

    const auto ratio = [&](int ch, int start, int end) {
        return whole.getRMSLevel(ch, start, end - start) / dry.getRMSLevel(ch, start, end - start);
    };
    expect(std::abs(ratio(0, 500, 1400) - linearGain(-10.0f)) < 1e-5f
        && std::abs(ratio(1, 500, 1400) - linearGain(-10.0f)) < 1e-5f,
        "breath attenuation is fixed dB across both bands");
    expect(std::abs(ratio(0, 2400, 7000) - 1.0f) < 0.002f, "sibilant processing preserves a low tone");
    expect(std::abs(ratio(1, 2400, 7000) - linearGain(-12.0f)) < 0.015f,
           "sibilant high band follows the edited gain");
    expect(ratio(0, 7600, 8192) == 1.0f && ratio(1, 7600, 8192) == 1.0f,
           "outside cleanup regions audio stays untouched");
}

void preserveFadesThroughClipSplits()
{
    for (const auto kind : {Kind::Breath, Kind::Sibilant}) {
        const Regions original{{0.125, 0.25, kind, -10.0f}};
        for (const double cut : {0.126, 0.1875, 0.249}) {
            const auto left = slice(original, 0.0, cut);
            const auto right = slice(original, cut, 0.375);
            expect(mergeContiguous(left, right, cut, rate) == original, "rejoining removes the split marker");
            for (const double time : {0.1255, cut - 0.0001, cut, cut + 0.0001, 0.2495}) {
                const auto& region = time < cut ? left.front() : right.front();
                const auto localTime = time < cut ? time : time - cut;
                expect(std::abs(ramp(region, localTime) - ramp(original.front(), time)) < 1e-6f,
                       "splitting during a cleanup region preserves gain at and around the cut");
            }
        }
    }
}

void highSampleRateSibilance()
{
    constexpr double sampleRate = 192000.0;
    constexpr int count = 4800;
    juce::AudioBuffer<float> dry(2, count), wet(2, count);
    for (int i = 0; i < count; ++i) {
        dry.setSample(0, i, std::sin(2.0 * pi * 440.0 * i / sampleRate));
        dry.setSample(1, i, std::sin(2.0 * pi * 10000.0 * i / sampleRate));
    }
    wet.makeCopyOf(dry);
    applyPlayback({{0.0, count / sampleRate, Kind::Sibilant, -36.0f}}, sampleRate, wet, 0, count,
        [sampleRate](int i) { return i / sampleRate; },
        [&](int offset, int length, juce::AudioBuffer<float>& padded) {
            const int begin = std::max(0, offset);
            const int end = std::min(count, offset + length);
            for (int ch = 0; ch < 2; ++ch)
                padded.copyFrom(ch, begin - offset, dry, ch, begin, end - begin);
        });
    const auto highGain = wet.getRMSLevel(1, 1200, 2400) / dry.getRMSLevel(1, 1200, 2400);
    expect(std::abs(20.0f * std::log10(highGain) + 36.0f) < 2.0f,
           "192 kHz sibilant reduction should deliver the edited dB at 10 kHz");
    expect(std::abs(wet.getRMSLevel(0, 1200, 2400) / dry.getRMSLevel(0, 1200, 2400) - 1.0f) < 0.002f,
           "192 kHz sibilant reduction preserves the low band");
}

void editedSplitHasNoGainJump()
{
    constexpr double cut = 0.1875;
    constexpr double step = 1.0 / rate;
    for (const auto kind : {Kind::Breath, Kind::Sibilant}) {
        const Regions original{{0.125, 0.25, kind, -10.0f}};
        const auto left = slice(original, 0.0, cut);
        auto right = slice(original, cut, 0.375);
        expect(continuesAt(left.front(), right.front(), cut, rate),
               "unedited pieces retain the original envelope across the split");
        right.front().gainDb = -24.0f;
        expect(!continuesAt(left.front(), right.front(), cut, rate),
               "changing one piece breaks the inherited gain continuity");
        const auto merged = mergeContiguous(left, right, cut, rate);
        expect(merged.size() == 2 && ramp(merged.front(), cut - step) < 0.01f
               && ramp(merged.back(), cut) == 0.0f,
               "rejoining split regions with different gains brings both sides smoothly to dry at the seam");
        const auto render = [](const Regions& regions, double anchor, EdgeFades edges) {
            juce::AudioBuffer<float> audio(1, 1);
            audio.setSample(0, 0, 1.0f);
            applyPlayback(regions, rate, audio, 0, 1, [anchor](int) { return anchor; },
                [](int offset, int count, juce::AudioBuffer<float>& padded) {
                    for (int i = 0; i < count; ++i)
                        padded.setSample(0, i, std::cos(2.0 * pi * 10000.0 * (offset + i) / rate));
                }, edges);
            return audio.getSample(0, 0);
        };
        expect(render(left, cut - step, {false, true}) > 0.99f
            && render(right, 0.0, {true, false}) == 1.0f
            && render(right, fadeSeconds, {true, false}) < 0.1f,
            "separate playback fades both sides to dry and retains the edited gain away from the seam");
    }
}
}

int main()
{
    detectUnvoicedAudio();
    cleanupGainAndReadBoundaries();
    preserveFadesThroughClipSplits();
    highSampleRateSibilance();
    editedSplitHasNoGainJump();
    std::puts("VocalCleanupTests: detection, broadband breath gain, high-band sibilant gain and block continuity passed.");
}
