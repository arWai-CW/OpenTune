#include "Formant/ChunkRenderPolicy.h"
#include "Utils/NoteGenerator.h"
#include "Utils/PitchCurve.h"
#include "Utils/TimeCoordinate.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <utility>

namespace {
using namespace OpenTune;

int g_failures = 0;
constexpr double kOrigin = -0.003725;
constexpr int kHop = 160;
constexpr double kSampleRate = 16000.0;

void expect(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

std::vector<Note> generate(double origin, float minimumMs, float tailMs, int voicedFrame = 5)
{
    std::vector<float> f0(16, 0.0f);
    f0[static_cast<size_t>(voicedFrame)] = 200.0f;
    const int frames = static_cast<int>(f0.size());
    const PitchCurveSnapshot curve(f0, std::vector<float>(f0.size(), 0.0f), {},
                                   kHop, kSampleRate, 0, {}, origin);
    NoteGeneratorParams params;
    params.policy.minDurationMs = minimumMs;
    params.policy.tailExtendMs = tailMs;
    params.policy.gapBridgeMs = 0;
    return NoteGenerator::generate(curve, 0, frames, params);
}

double endpoint(int frame, double origin)
{
    return TimeCoordinate::framesToSeconds(frame, kHop, kSampleRate, origin);
}

constexpr float kSilence = -10000.0f;
constexpr double kPi = 3.14159265358979323846;

template <typename Contour>
void expectSegmentation(const char* name, int frames, Contour centsAt,
                        std::initializer_list<std::pair<int, int>> notesMs,
                        float threshold = 80.0f, int first = 0, int last = -1,
                        const std::vector<float>& energy = {})
{
    std::vector<float> f0;
    for (int i = 0; i < frames; ++i) {
        const auto cents = centsAt(i);
        f0.push_back(cents == kSilence ? 0.0f : static_cast<float>(220.0 * std::exp2(cents / 1200.0)));
    }
    const PitchCurveSnapshot curve(f0, energy, {}, kHop, kSampleRate);
    NoteGeneratorParams params;
    params.policy.transitionThresholdCents = threshold;
    auto notes = NoteGenerator::generate(curve, first, last < 0 ? frames : last, params);
    bool matches = notes.size() == notesMs.size();
    if (matches) {
        auto actual = notes.begin();
        for (const auto& [start, end] : notesMs) {
            matches = matches && std::abs(actual->startTime * 1000.0 - start) < 1e-6
                              && std::abs(actual->endTime * 1000.0 - end) < 1e-6;
            ++actual;
        }
    }
    expect(matches, name);
}

double vibrato(double frame, double depth, double frequency)
{
    return depth * std::sin(frame * 0.010 * frequency * 2.0 * kPi);
}

void testConservativeSegmentation()
{
    expectSegmentation("onset scoop is one blob before sustain", 54,
        [](int i) { return i < 4 ? kSilence : std::min(0, (i - 14) * 65); },
        {{40, 140}, {140, 555}});
    expectSegmentation("release fall is one blob after sustain", 54,
        [](int i) { return i >= 50 ? kSilence : std::min(0, (40 - i) * 65); },
        {{0, 410}, {410, 515}});
    expectSegmentation("30 ms onset scoop stays separate", 44,
        [](int i) { return std::min(0, (i - 3) * 75); }, {{0, 30}, {30, 455}});
    expectSegmentation("a gentle scoop into a steady plateau stays separate", 54,
        [](int i) { return std::min(0, (i - 12) * 25); }, {{0, 120}, {120, 555}});
    expectSegmentation("onset scoop stays separate when sustain has vibrato", 70,
        [](int i) { return i < 10 ? (i - 10) * 65 : vibrato(i - 10, 80, 5.5); },
        {{0, 100}, {100, 715}});
    expectSegmentation("a flat sustain with a scoop and fall keeps both glide boundaries", 21,
        [](int i) { return std::max(0, std::min({i - 2, 4, 18 - i})) * 75; },
        {{0, 60}, {60, 150}, {150, 225}});

    for (const auto& [depth, rate] : {std::pair{50, 6.0}, {80, 5.5}, {100, 5.0}, {100, 7.0}}) {
        expectSegmentation("sustained vibrato is one blob", 65,
            [&](int i) { return vibrato(i, depth, rate); }, {{0, 665}});
    }
    expectSegmentation("a vibrato peak at release is not a fall", 65,
        [](int i) { return vibrato(i + 0.2, 80, 5.0); }, {{0, 665}});
    expectSegmentation("wide vibrato slopes at both edges are not glides", 65,
        [](int i) { return vibrato(i, 120, 4.0); }, {{0, 665}});
    const auto vibratoPhase = [](int i) { return std::cos(i * 0.010 * 5.5 * 2.0 * kPi); };
    std::vector<float> vibratoEnergy;
    for (int i = 0; i < 65; ++i)
        vibratoEnergy.push_back(static_cast<float>(0.01 + 0.13 * (1 - std::pow(vibratoPhase(i), 20))));
    expectSegmentation("energy troughs at flat vibrato peaks do not split the note", 65,
        [&](int i) { return 80 * std::clamp(3 * vibratoPhase(i), -1.0, 1.0); },
        {{0, 665}}, 80, 0, -1, vibratoEnergy);
    const auto laggedVibratoPhase = [](double i) { return std::cos((i + 0.6) * 0.010 * 5.5 * 2.0 * kPi); };
    std::vector<float> laggedVibratoEnergy;
    for (int i = 0; i < 100; ++i)
        laggedVibratoEnergy.push_back(static_cast<float>(0.01 + 0.13 * (1 - std::pow(laggedVibratoPhase(i - 2), 20))));
    expectSegmentation("energy troughs delayed from flat vibrato peaks do not split the note", 100,
        [&](int i) { return 80 * std::clamp(2.5 * laggedVibratoPhase(i), -1.0, 1.0); },
        {{0, 1015}}, 80, 0, -1, laggedVibratoEnergy);
    std::vector<float> reattackEnergy(65, 0.1f);
    std::fill(reattackEnergy.begin() + 30, reattackEnergy.begin() + 33, 0.012f);
    expectSegmentation("pitch impulse one frame after an energy rebound preserves the reattack", 65,
        [](int i) { return i == 34 ? 90 : 0; },
        {{0, 330}, {330, 665}}, 80, 0, -1, reattackEnergy);
    expectSegmentation("a step within vibrato has one boundary at the jump", 64,
        [](int i) { return (i < 30 ? 0 : 150) + vibrato(i, 80, 5.5); },
        {{0, 300}, {300, 655}});
    for (double rate : {5.0, 5.5}) {
        expectSegmentation("a semitone step is kept even when vibrato curves into the cut", 65,
            [rate](int i) { return (i < 30 ? 0 : 100) + vibrato(i, 80, rate); },
            {{0, 300}, {300, 665}});
    }

    auto step = [](int i) { return i < 29 ? 0 : 100; };
    expectSegmentation("semitone legato keeps its step", 60, step, {{0, 290}, {290, 615}});
    expectSegmentation("a short dip that does not return to the first pitch preserves the step", 65,
        [](int i) { return i < 30 ? 0 : i == 31 ? 55 : 100; }, {{0, 300}, {300, 665}});
    expectSegmentation("subrange segmentation uses only the requested contour", 60, step,
        {{200, 290}, {290, 415}}, 80, 20, 40);
    auto smallStep = [](int i) { return i < 29 ? 0 : 60; };
    expectSegmentation("small step stays merged at 80 cents", 60, smallStep, {{0, 615}});
    expectSegmentation("lowering Note Split reveals the small step", 60, smallStep,
        {{0, 290}, {290, 615}}, 50);
    expectSegmentation("slow interior slide does not count as an abrupt legato step", 60,
        [](int i) { return i <= 28 ? 0 : i >= 32 ? 100 : (i - 28) * 25; }, {{0, 615}});
    expectSegmentation("continuous glide has no rounded note transitions", 50,
        [](int i) { return i * 10; }, {{0, 515}});

    for (int duration : {3, 4, 6, 10}) {
        expectSegmentation("a jump, short plateau, and return make three blobs", 45,
            [&](int i) { return i >= 20 && i < 20 + duration ? 200 : 0; },
            {{0, 200}, {200, (20 + duration) * 10}, {(20 + duration) * 10, 465}});
    }
    expectSegmentation("a quick grace on vibrato retains both edges", 65,
        [](int i) { return (i >= 20 && i < 24 ? 200 : 0) + vibrato(i, 80, 5.5); },
        {{0, 200}, {200, 240}, {240, 665}});
    expectSegmentation("two steps in the same direction keep a 40 ms passing note", 60,
        [](int i) { return i < 25 ? 0 : i < 29 ? 100 : 200; },
        {{0, 250}, {250, 290}, {290, 615}});
    expectSegmentation("consecutive short passing notes can share a boundary", 70,
        [](int i) { return i < 25 ? 0 : i < 29 ? 100 : i < 33 ? 200 : 300; },
        {{0, 250}, {250, 290}, {290, 330}, {330, 715}});
    expectSegmentation("a grace and its preceding passing note can share a boundary", 70,
        [](int i) { return i < 25 ? 0 : i < 29 ? 100 : i < 33 ? 300 : 100; },
        {{0, 250}, {250, 290}, {290, 330}, {330, 715}});
    expectSegmentation("a one-frame octave tracking error is not a grace", 45,
        [](int i) { return i == 22 ? 1200 : 0; }, {{0, 465}});
    expectSegmentation("an immediate one-frame return cannot inflate a sub-threshold hop", 60,
        [](int i) { return i == 25 ? 65 : 0; }, {{0, 615}});

    expectSegmentation("bridges a one-frame dropout at the same pitch", 55,
        [](int i) { return i == 24 ? kSilence : 0.0f; }, {{0, 565}});
    expectSegmentation("keeps the legato boundary across a one-frame dropout", 60,
        [](int i) { return i == 28 ? kSilence : i < 29 ? 0 : 100; }, {{0, 290}, {290, 615}});
    expectSegmentation("does not merge across silence beyond the bridge", 55,
        [](int i) { return i >= 24 && i < 26 ? kSilence : 0.0f; }, {{0, 255}, {260, 565}});
}

void testLargeCorrectionRequiresFullChunkVocoder()
{
    const PitchCurveSnapshot curve(std::vector<float>(5, 220.0f), std::vector<float>{},
        {PitchCorrectionSegment(0, 5, {225.0f, 220.0f, 110.0f, 220.0f, 440.0f},
                                PitchCorrectionSegment::Source::NoteBased)},
        kHop, kSampleRate);
    const PitchShiftSettings identity;

    expect(Formant::allowsLightChunk(true, identity, curve, 0, 2, false),
           "a small-only chunk can still use light rendering");
    expect(!Formant::allowsLightChunk(true, identity, curve, 0, 3, false),
           "one large downward correction sends the whole chunk through the vocoder");
    expect(!Formant::allowsLightChunk(true, identity, curve, 3, 5, false),
           "a large upward correction also sends the whole chunk through the vocoder");
    expect(!Formant::allowsLightChunk(false, identity, curve, 0, 2, false),
           "disabled Light Pitch Mode sends even a small correction to the vocoder");
    expect(!Formant::allowsLightChunk(true, PitchShiftSettings{-12, 0}, curve, 0, 2, false),
           "clip transposition bypasses light rendering regardless of the mask");
    expect(!Formant::allowsLightChunk(true, identity, curve, 0, 2, true),
           "manual correction still bypasses light rendering");
}
} // namespace

int main()
{
    const auto boundary = generate(kOrigin, 10, 0);
    expect(boundary.size() == 1, "one frame meets the 10 ms threshold");
    if (boundary.size() == 1) {
        const auto& note = boundary.front();
        expect(note.startTime == endpoint(5, kOrigin), "start carries frame 5 origin phase");
        expect(note.endTime == endpoint(6, kOrigin), "end carries frame 6 origin phase");
        expect(note.endTime - note.startTime < 0.01, "endpoint subtraction falls below 10 ms");
    }

    expect(generate(kOrigin, 20, 0).empty(), "one frame falls below the 20 ms threshold");

    const auto extended = generate(kOrigin, 25, 15);
    expect(extended.size() == 1, "one frame plus a 15 ms tail meets the 25 ms threshold");
    if (extended.size() == 1)
        expect(extended.front().endTime == endpoint(6, kOrigin) + 0.015, "end includes the tail");

    // 起点帧 7 下旧判据算得 (end + 15 ms) − start = 0.024999999999999994 < 0.025，
    // 一帧加尾延的临界音符被丢掉；按 1 × 10 ms + 15 ms 判定则恰好命中阈值。
    const auto tailBoundary = generate(kOrigin, 25, 15, 7);
    expect(tailBoundary.size() == 1, "tail boundary keeps the critical note");
    if (tailBoundary.size() == 1)
        expect(tailBoundary.front().endTime == endpoint(8, kOrigin) + 0.015,
               "tail boundary end carries frame 8 origin phase plus the tail");

    const auto baseline = generate(0, 10, 0);
    expect(baseline.size() == 1, "one frame meets the threshold at zero origin");
    if (baseline.size() == 1) {
        expect(baseline.front().startTime == endpoint(5, 0), "zero-origin start equals frame 5");
        expect(baseline.front().endTime == endpoint(6, 0), "zero-origin end equals frame 6");
    }

    testConservativeSegmentation();
    testLargeCorrectionRequiresFullChunkVocoder();
    std::printf("NoteGeneratorTests: %d failures\n", g_failures);
    return g_failures;
}
