#include "Inference/SoundTouchStretcher.h"
#include "Inference/RenderCache.h"
#include "Inference/TimeStretchCache.h"
#include "Reference/ContourTailSplice.h"
#include "Reference/TimingAlignment.h"
#include "Reference/StandaloneVocalAlignment.h"
#include "Reference/VocalAlignmentFeatures.h"
#include "Utils/TimeCoordinate.h"
#include "Utils/PitchCurve.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <thread>

namespace {
using namespace OpenTune;

constexpr int sampleRate = 44100;
constexpr double pi = 3.14159265358979323846;

double estimatePitch(const juce::AudioBuffer<float>& audio, int channel, int start, int end)
{
    int first = -1;
    int last = -1;
    int crossings = 0;
    for (int i = start + 1; i < end; ++i) {
        if (audio.getSample(channel, i - 1) <= 0.0f && audio.getSample(channel, i) > 0.0f) {
            if (first < 0)
                first = i;
            last = i;
            ++crossings;
        }
    }
    return last > first ? (crossings - 1) * static_cast<double>(sampleRate) / (last - first) : 0.0;
}

bool testAnchorPlacementAndStereoPitch()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.7, 1.0, HandleKind::UserAdded},
        {3, 1.8, 1.6, HandleKind::UserAdded},
        {4, 2.4, 2.7, HandleKind::UserAdded},
        {5, 3.4, 3.4, HandleKind::ClipEnd}
    });
    if (!grid)
        return false;

    juce::AudioBuffer<float> input(2, sampleRate * 34 / 10);
    for (int ch = 0; ch < 2; ++ch)
        for (int s = 0; s < input.getNumSamples(); ++s)
            input.setSample(ch, s, 0.25f * static_cast<float>(
                std::sin(2.0 * pi * (220 + ch * 110) * s / sampleRate)));

    // Mark the explicit source anchors independently of the voiced tones.
    for (size_t i = 1; i + 1 < grid->handles().size(); ++i) {
        const int source = static_cast<int>(std::lround(grid->handles()[i].source_seconds * sampleRate));
        input.setSample(0, source, 0.95f);
        input.setSample(1, source, -0.85f);
    }

    SoundTouchStretcher stretcher(sampleRate, 2);
    const auto output = stretcher.stretch(input, *grid);
    if (output.getNumChannels() != 2 || output.getNumSamples() != input.getNumSamples())
        return false;

    for (size_t i = 1; i < grid->handles().size(); ++i) {
        const auto& handles = grid->handles();
        const int begin = static_cast<int>(std::lround(handles[i - 1].output_seconds * sampleRate));
        const int end = static_cast<int>(std::lround(handles[i].output_seconds * sampleRate));
        if (i > 1 && (output.getSample(0, begin) != 0.95f || output.getSample(1, begin) != -0.85f))
            return false;
        constexpr int edgeMargin = sampleRate / 10;
        for (int ch = 0; ch < 2; ++ch) {
            const double pitch = estimatePitch(output, ch, begin + edgeMargin, end - edgeMargin);
            if (std::abs(pitch - (220 + ch * 110)) > 1.0) {
                std::fprintf(stderr, "span %zu channel %d: measured %.2f Hz\n", i, ch, pitch);
                return false;
            }
        }
    }

    const auto identity = TimeGridSnapshot::makeIdentity(3.4);
    const auto unwarped = stretcher.stretch(input, *identity);
    return unwarped.getNumSamples() == input.getNumSamples()
        && unwarped.getSample(0, sampleRate) == input.getSample(0, sampleRate)
        && unwarped.getSample(1, sampleRate) == input.getSample(1, sampleRate);
}

// Spans shorter than a crossfade, or compressed too hard to find an unspliced
// WSOLA run, must still start and end on their exact anchor samples.
bool testShortSpansKeepExactAnchors()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.2, 0.004, HandleKind::UserAdded},
        {3, 0.4, 0.044, HandleKind::UserAdded},
        {4, 0.6, 0.6, HandleKind::UserAdded},
        {5, 1.0, 1.0, HandleKind::ClipEnd}
    });
    if (!grid)
        return false;
    juce::AudioBuffer<float> input(2, sampleRate);
    for (int ch = 0; ch < 2; ++ch)
        for (int s = 0; s < input.getNumSamples(); ++s)
            input.setSample(ch, s, 0.25f * static_cast<float>(std::sin(2.0 * pi * (220 + ch * 110) * s / sampleRate)));
    const auto& handles = grid->handles();
    for (size_t i = 1; i + 1 < handles.size(); ++i) {
        const int source = static_cast<int>(std::lround(handles[i].source_seconds * sampleRate));
        input.setSample(0, source, 0.95f);
        input.setSample(1, source, -0.85f);
    }
    SoundTouchStretcher stretcher(sampleRate, 2);
    const auto output = stretcher.stretch(input, *grid);
    if (output.getNumSamples() != input.getNumSamples())
        return false;
    for (size_t i = 1; i + 1 < handles.size(); ++i) {
        const int target = static_cast<int>(std::lround(handles[i].output_seconds * sampleRate));
        if (output.getSample(0, target) != 0.95f || output.getSample(1, target) != -0.85f)
            return false;
    }

    // A burst between the anchors of the hard-compressed span stays audible.
    juce::AudioBuffer<float> burst(2, sampleRate);
    burst.clear();
    for (int ch = 0; ch < 2; ++ch)
        for (int s = sampleRate * 28 / 100; s < sampleRate * 32 / 100; ++s)
            burst.setSample(ch, s, 0.25f * static_cast<float>(std::sin(2.0 * pi * 220 * s / sampleRate)));
    const auto squashed = stretcher.stretch(burst, *grid);
    double energy = 0.0;
    for (int s = static_cast<int>(0.004 * sampleRate); s < static_cast<int>(0.044 * sampleRate); ++s)
        energy += squashed.getSample(0, s) * squashed.getSample(0, s);
    return energy > 1.0;
}

bool testUnvoicedShortCompressionKeepsMiddleTransient()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.2, 0.2, HandleKind::OnsetSibilant},
        {3, 0.4, 0.23, HandleKind::UserAdded},
        {4, 1.0, 1.0, HandleKind::ClipEnd}
    });
    if (!grid)
        return false;
    juce::AudioBuffer<float> input(1, sampleRate);
    input.clear();
    for (int s = 0.295 * sampleRate; s < 0.305 * sampleRate; ++s)
        input.setSample(0, s, 0.5f);
    const PitchCurveSnapshot unvoiced(std::vector<float>(100, 0.0f), {}, {}, 160, 16000);
    SoundTouchStretcher stretcher(sampleRate, 1);
    const auto output = stretcher.stretch(input, *grid, &unvoiced);
    return output.getSample(0, std::lround(0.215 * sampleRate)) == 0.5f;
}

bool testContourTailSplice()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.38, 0.38, HandleKind::NoteBoundary},
        {3, 0.54, 0.47, HandleKind::NoteBoundary},
        {4, 0.70, 0.70, HandleKind::NoteBoundary},
        {5, 1.0, 1.0, HandleKind::ClipEnd}
    });
    if (!grid)
        return false;
    juce::AudioBuffer<float> input(1, sampleRate);
    std::vector<float> f0(100);
    for (size_t i = 0; i < f0.size(); ++i)
        f0[i] = 180.0f + 5.0f * i;
    for (int s = 0; s < sampleRate; ++s) {
        const double t = static_cast<double>(s) / sampleRate;
        input.setSample(0, s, static_cast<float>(0.25 * std::sin(2.0 * pi * (180.0 * t + 250.0 * t * t))));
    }
    const PitchCurveSnapshot pitch(f0, {}, {}, 441, sampleRate);
    const PitchCurveSnapshot flat(std::vector<float>(100, 180.0f), {}, {}, 441, sampleRate);
    const ContourTailSplice contour(&pitch, sampleRate, 1.0f);
    const ContourTailSplice timingOnly(&flat, sampleRate, 1.0f);
    if (!(contour.penalty(22050, 23814, -882) > timingOnly.penalty(22050, 23814, -882)
          && timingOnly.penalty(22050, 23814, -882) > contour.penalty(22050, 23814, 0)))
        return false;
    if (!contour.shiftsMarkerContour(23814, 22050, 23814 - 100, 353, -1323)
        || timingOnly.shiftsMarkerContour(23814, 22050, 23814 - 100, 353, -1323)
        || contour.shiftsMarkerContour(23814, 22050, 22050, 353, -1323))
        return false;

    SoundTouchStretcher stretcher(sampleRate, 1);
    const auto current = stretcher.stretch(input, *grid);
    const auto alternative = stretcher.stretch(input, *grid, &pitch);
    const int begin = std::lround(0.38 * sampleRate);
    const int marker = std::lround(0.47 * sampleRate);
    const int sourceMarker = std::lround(0.54 * sampleRate);
    const int end = std::lround(0.70 * sampleRate);
    const auto same = [&](int start, int count) {
        return std::memcmp(current.getReadPointer(0, start), alternative.getReadPointer(0, start),
                           count * sizeof(float)) == 0;
    };
    return current.getNumSamples() == sampleRate && alternative.getNumSamples() == sampleRate
        && same(0, begin) && same(end, sampleRate - end)
        && alternative.getSample(0, marker - 1) == input.getSample(0, sourceMarker - 1)
        && alternative.getSample(0, marker) == input.getSample(0, sourceMarker);
}

bool testTransposedContourTailSplice()
{
    const PitchCurveSnapshot pitch(std::vector<float>(100, 220.0f), {},
        {{50, 100, std::vector<float>(50, 220.0f)}}, 441, sampleRate);
    const PitchCurveSnapshot materialized(std::vector<float>(100, 440.0f), {},
        {{50, 100, std::vector<float>(50, 220.0f)}}, 441, sampleRate);
    const ContourTailSplice contour(&pitch, sampleRate, 2.0f);
    const ContourTailSplice withoutTranspose(&pitch, sampleRate, 1.0f);
    const ContourTailSplice reference(&materialized, sampleRate, 1.0f);
    constexpr int anchor = 54 * 441;
    constexpr int tail = 52 * 441;
    constexpr int lag = -5 * 441;
    constexpr int fade = 353;
    return contour.shiftsMarkerContour(anchor, tail, anchor, fade, lag)
        && !withoutTranspose.shiftsMarkerContour(anchor, tail, anchor, fade, lag)
        && contour.penalty(tail, anchor, lag) > withoutTranspose.penalty(tail, anchor, lag)
        && contour.penalty(tail, anchor, lag) == reference.penalty(tail, anchor, lag);
}

bool testShortSpanPreservesPitch()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.465, 0.465, HandleKind::NoteBoundary},
        {3, 0.5, 0.485, HandleKind::NoteBoundary},
        {4, 0.535, 0.535, HandleKind::NoteBoundary},
        {5, 1.0, 1.0, HandleKind::ClipEnd}
    });
    if (!grid)
        return false;
    juce::AudioBuffer<float> input(2, sampleRate);
    for (int ch = 0; ch < 2; ++ch)
        for (int s = 0; s < sampleRate; ++s)
            input.setSample(ch, s, 0.25f * static_cast<float>(
                std::sin(2.0 * pi * (220.0 + ch * 110.0) * s / sampleRate)));
    SoundTouchStretcher stretcher(sampleRate, 2);
    const auto output = stretcher.stretch(input, *grid);
    const int begin = static_cast<int>(std::lround(0.465 * sampleRate));
    const int end = static_cast<int>(std::lround(0.485 * sampleRate));
    const int sourceEnd = sampleRate / 2;
    for (int ch = 0; ch < 2; ++ch) {
        if (output.getSample(ch, begin - 1) != input.getSample(ch, begin - 1)
            || output.getSample(ch, begin) != input.getSample(ch, begin)
            || output.getSample(ch, end - 1) != input.getSample(ch, sourceEnd - 1)
            || output.getSample(ch, end) != input.getSample(ch, sourceEnd))
            return false;
        const double original = estimatePitch(input, ch, begin, sourceEnd);
        const double stretched = estimatePitch(output, ch, begin, end);
        const double cents = 1200.0 * std::log2(stretched / original);
        if (!(std::abs(cents) < 200.0)) {
            std::fprintf(stderr, "short time stretch channel %d pitch error %.1f cents\n", ch, cents);
            return false;
        }
        for (int s = begin + 1; s < end; ++s)
            if (std::abs(output.getSample(ch, s) - output.getSample(ch, s - 1))
                > 1.25 * 0.25 * 2.0 * pi * (220.0 + ch * 110.0) / sampleRate)
                return false;
    }
    return true;
}

// Stretched vocals must not gain clicks or dropouts at span edges: a
// band-limited tone keeps its curvature bound and its short-term level.
bool testStretchedSpansStayContinuous()
{
    constexpr int frames = sampleRate * 4;
    juce::AudioBuffer<float> input(1, frames);
    double phase = 0.0;
    for (int s = 0; s < frames; ++s) {
        const double t = static_cast<double>(s) / sampleRate;
        const double f0 = 220.0 * (1.0 + 0.02 * std::sin(2.0 * pi * 5.5 * t));
        phase += 2.0 * pi * f0 / sampleRate;
        double value = 0.0;
        for (int harmonic = 1; harmonic * f0 < 4000.0; ++harmonic)
            value += std::sin(harmonic * phase) / harmonic;
        const double fadeIn = std::min(1.0, std::min(t, 4.0 - t) / 0.05);
        input.setSample(0, s, static_cast<float>(0.15 * fadeIn * value));
    }
    const auto curvature = [](const juce::AudioBuffer<float>& audio, int begin, int end) {
        float peak = 0.0f;
        for (int s = begin + 2; s < end; ++s)
            peak = std::max(peak, std::abs(audio.getSample(0, s) - 2.0f * audio.getSample(0, s - 1)
                                            + audio.getSample(0, s - 2)));
        return peak;
    };
    const int margin = sampleRate / 10;
    const float inputCurvature = curvature(input, margin, frames - margin);

    for (const double stretch : {0.6, 0.8, 1.5, 2.0}) {
        const auto grid = TimeGridSnapshot::makeFromHandles({
            {1, 0.0, 0.0, HandleKind::ClipStart},
            {2, 1.0, 1.0, HandleKind::UserAdded},
            {3, 2.0, 1.0 + stretch, HandleKind::UserAdded},
            {4, 4.0, 4.0, HandleKind::ClipEnd}
        });
        SoundTouchStretcher stretcher(sampleRate, 1);
        const auto output = stretcher.stretch(input, *grid);
        if (output.getNumSamples() != frames)
            return false;
        if (curvature(output, margin, frames - margin) > 1.2f * inputCurvature) {
            std::fprintf(stderr, "stretch %.1f: click at a span edge\n", stretch);
            return false;
        }
        constexpr int window = sampleRate / 200;
        double steadyLevel = 0.0;
        for (int s = sampleRate / 2; s < sampleRate / 2 + window; ++s)
            steadyLevel += output.getSample(0, s) * output.getSample(0, s);
        for (int start = margin; start + window < frames - margin; start += window / 2) {
            double level = 0.0;
            for (int s = start; s < start + window; ++s)
                level += output.getSample(0, s) * output.getSample(0, s);
            if (level < 0.5 * steadyLevel) {
                std::fprintf(stderr, "stretch %.1f: dropout at %.3f s\n", stretch,
                             static_cast<double>(start) / sampleRate);
                return false;
            }
        }
    }
    return true;
}

struct Syllable
{
    double start, nucleus, release, end;
    double consonant;
};

juce::AudioBuffer<float> vocalFixture(double duration, double pitch, const std::vector<Syllable>& syllables)
{
    juce::AudioBuffer<float> audio(1, static_cast<int>(sampleRate * duration));
    audio.clear();
    for (const auto& syllable : syllables) {
        for (int i = static_cast<int>(syllable.start * sampleRate); i < syllable.end * sampleRate; ++i) {
            const double time = static_cast<double>(i) / sampleRate;
            const auto ramp = [](double value) { return std::clamp(value, 0.0, 1.0); };
            const double attack = ramp((time - syllable.start) / 0.018);
            const double transition = ramp((time - syllable.nucleus) / 0.04);
            const double release = ramp((syllable.end - time) / (syllable.end - syllable.release));
            const double constant = std::sin(2.0 * pi * pitch * time) + 0.22 * std::sin(4.0 * pi * pitch * time);
            const double consonant = syllable.consonant * (1.0 - ramp((time - syllable.start - 0.02) / 0.045))
                * (std::sin(2.0 * pi * 3900.0 * time) + 0.35 * std::sin(2.0 * pi * 2760.0 * time));
            audio.setSample(0, i, static_cast<float>(0.5 * attack * release
                * ((0.19 + 0.58 * transition) * constant + consonant)));
        }
    }
    return audio;
}

bool testVocalSequenceAlignment()
{
    constexpr double duration = 5.0;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    const ContentTimelineProjection placement{0.0, duration, 0.0, duration};
    const auto target = vocalFixture(duration, 188.0, {
        {0.76, 0.94, 1.23, 1.37, 0.47}, {1.58, 1.79, 2.24, 2.34, 0.16},
        {2.61, 2.79, 3.11, 3.30, 0.55}, {3.66, 3.84, 4.30, 4.51, 0.33}});
    const std::vector<Syllable> guideSyllables{
        {1.00, 1.19, 1.40, 1.51, 0.47}, {1.83, 2.06, 2.37, 2.48, 0.16},
        {2.86, 3.04, 3.28, 3.47, 0.55}, {3.82, 4.02, 4.40, 4.66, 0.33}};
    for (const auto pitch : {188.0, 237.0, 282.0, 376.0}) {
        const auto guide = vocalFixture(duration, pitch, guideSyllables);
        const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, placement},
                                                    {guide, sampleRate, *grid, placement});
        const auto tight = planVocalAlignment(analysis, *grid, placement, 1.0);
        const auto gentle = planVocalAlignment(analysis, *grid, placement, 0.5);
        const auto slight = planVocalAlignment(analysis, *grid, placement, 0.01);
        if (!tight.grid || !gentle.grid || !slight.grid || tight.maxMoveSeconds <= 0.18
            || planVocalAlignment(analysis, *grid, placement, 0.0).grid) {
            std::fprintf(stderr, "sequence pitch %.0f: %s (%zu landmarks)\n", pitch,
                         tight.rejection ? tight.rejection : "strength or offset", analysis.landmarks.size());
            return false;
        }
        if (std::abs(tight.grid->tauForward(0.76) - 1.00) > 0.065
            || std::abs(tight.grid->tauForward(2.34) - 2.48) > 0.065
            || std::abs(tight.grid->tauForward(2.79) - 3.04) > 0.065) {
            std::fprintf(stderr, "pitch %.0f mapped %.3f/%.3f/%.3f\n", pitch,
                tight.grid->tauForward(0.76), tight.grid->tauForward(2.34), tight.grid->tauForward(2.79));
            return false;
        }
        for (const auto& handle : tight.grid->handles()) {
            if (handle.confidence != Confidence::High)
                continue;
            if (std::abs(gentle.grid->tauForward(handle.source_seconds)
                - (handle.source_seconds + handle.output_seconds) * 0.5) > 0.014)
                return false;
        }
        const auto reverse = analyzeVocalAlignment({guide, sampleRate, *grid, placement},
                                                   {target, sampleRate, *grid, placement});
        const auto earlier = planVocalAlignment(reverse, *grid, placement, 1.0);
        if (!earlier.grid || std::abs(earlier.grid->tauForward(1.00) - 0.76) > 0.065)
            return false;
    }
    const auto self = analyzeVocalAlignment({target, sampleRate, *grid, placement},
                                            {target, sampleRate, *grid, placement});
    const auto aligned = planVocalAlignment(self, *grid, placement, 1.0);
    return aligned.alreadyAligned && !aligned.grid;
}

bool testSustainedVowelAlignment()
{
    const auto grid = TimeGridSnapshot::makeIdentity(3.0);
    const ContentTimelineProjection placement{0.0, 3.0, 0.0, 3.0};
    const auto target = vocalFixture(3.0, 190.0, {{0.60, 0.99, 1.58, 1.82, 0.15}});
    const auto guide = vocalFixture(3.0, 246.0, {{0.60, 1.18, 1.85, 2.09, 0.15}});
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, placement},
                                                {guide, sampleRate, *grid, placement});
    const auto tight = planVocalAlignment(analysis, *grid, placement, 1.0);
    if (!tight.grid) {
        std::fprintf(stderr, "sustained vowel: %s (%zu landmarks)\n",
                     tight.rejection ? tight.rejection : "no change", analysis.landmarks.size());
        return false;
    }
    const bool matched = std::abs(tight.grid->tauForward(0.60) - 0.60) < 0.035
        && std::abs(tight.grid->tauForward(0.99) - 1.18) < 0.065
        && std::abs(tight.grid->tauForward(1.82) - 2.09) < 0.065;
    if (!matched)
        std::fprintf(stderr, "sustained vowel mapped attack/nucleus/release to %.3f/%.3f/%.3f\n",
            tight.grid->tauForward(0.60), tight.grid->tauForward(0.99), tight.grid->tauForward(1.82));
    return matched;
}

bool testUnmatchedVocalSyllableStaysFixed()
{
    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    const ContentTimelineProjection placement{0.0, 5.0, 0.0, 5.0};
    const auto target = vocalFixture(5.0, 188.0, {
        {0.75, 0.92, 1.21, 1.37, 0.43}, {1.72, 1.76, 1.83, 1.89, 0.23},
        {2.31, 2.50, 2.77, 2.93, 0.50}, {3.48, 3.62, 4.05, 4.23, 0.35}});
    const auto guide = vocalFixture(5.0, 220.0, {
        {0.85, 1.02, 1.31, 1.47, 0.43},
        {2.45, 2.64, 2.91, 3.07, 0.50}, {3.56, 3.70, 4.13, 4.31, 0.35}});
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, placement},
                                                {guide, sampleRate, *grid, placement});
    const auto unmatched = std::find_if(analysis.landmarks.begin(), analysis.landmarks.end(), [](const auto& landmark) {
        return !landmark.referenceTimelineSeconds && std::abs(landmark.target.sourceSeconds - 1.72) < 0.04;
    });
    const auto plan = planVocalAlignment(analysis, *grid, placement, 1.0);
    return unmatched != analysis.landmarks.end() && plan.grid
        && std::abs(plan.grid->tauForward(unmatched->target.sourceSeconds) - unmatched->target.sourceSeconds) < 0.008
        && std::abs(plan.grid->tauForward(3.48) - 3.56) < 0.06;
}

bool testVocalAttackAlignmentAboveGuideNoiseFloor()
{
    const auto grid = TimeGridSnapshot::makeIdentity(4.0);
    const ContentTimelineProjection placement{0.0, 4.0, 0.0, 4.0};
    const auto target = vocalFixture(4.0, 188.0, {
        {0.65, 0.84, 1.16, 1.32, 0.40}, {1.61, 1.78, 2.17, 2.30, 0.44}, {2.70, 2.84, 3.19, 3.36, 0.35}});
    auto guide = vocalFixture(4.0, 220.0, {
        {0.77, 0.84, 1.16, 1.32, 0.40}, {1.73, 1.85, 2.17, 2.30, 0.44}, {2.82, 2.94, 3.19, 3.36, 0.35}});
    for (int i = 0; i < guide.getNumSamples(); ++i)
        guide.addSample(0, i, static_cast<float>(0.018 * std::sin(2.0 * pi * 113.0 * i / sampleRate)));
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, placement},
                                                {guide, sampleRate, *grid, placement});
    const auto plan = planVocalAlignment(analysis, *grid, placement, 1.0);
    return plan.grid && std::abs(plan.grid->tauForward(1.61) - 1.73) < 0.06
        && std::abs(plan.grid->tauForward(2.70) - 2.82) < 0.06;
}

bool testVocalAlignmentKeepsWarpCrossingOverlapBoundary()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart}, {2, 1.0, 1.2}, {3, 1.8, 1.8},
        {4, 3.2, 3.3}, {5, 4.0, 4.0, HandleKind::ClipEnd}});
    const ContentTimelineProjection placement{0.0, 4.0, 0.0, 4.0};
    const TimingCorrespondences analysis{{0.6, 3.6},
        {{{0.72, false}, 0.95}, {{2.45, false}, 2.58}, {{3.45, false}, 3.55}}};
    const auto plan = planVocalAlignment(analysis, *grid, placement, 1.0);
    return plan.grid && plan.movedAnchors == 1 && std::abs(plan.grid->tauForward(2.45) - 2.58) < 1e-9
        && preservesTimingAudioInRange(*grid, *plan.grid, {0.0, 1.2})
        && preservesTimingAudioInRange(*grid, *plan.grid, {3.3, 4.0});
}

bool testVocalAlignmentUpdatesPreviousAlignment()
{
    const auto grid = TimeGridSnapshot::makeIdentity(4.0);
    const ContentTimelineProjection placement{0.0, 4.0, 0.0, 4.0};
    const TimingCorrespondences first{{0.5, 3.5}, {{{1.0, false}, 1.15}, {{1.8, false}, 1.8}, {{2.5, false}, 2.65}}};
    const auto initial = planVocalAlignment(first, *grid, placement, 1.0);
    if (!initial.grid)
        return false;
    const TimingCorrespondences second{{0.5, 3.5}, {{{1.0, false}, 1.25}, {{1.8, false}, 1.8}, {{2.5, false}, 2.55}}};
    const auto adjusted = planVocalAlignment(second, *initial.grid, placement, 0.5, {{2.35, 3.2}});
    return adjusted.grid && adjusted.movedAnchors == 1
        && adjusted.grid->handles().size() == initial.grid->handles().size()
        && std::abs(adjusted.grid->tauForward(1.0) - 1.20) < 1e-9
        && preservesTimingAudioInRange(*initial.grid, *adjusted.grid, {2.35, 3.2})
        && preservesTimingAudioInRange(*grid, *adjusted.grid, {0.0, 0.5});
}

bool testVocalAlignmentRollbackKeepsStretchWithinLimits()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 1.0, 1.20, HandleKind::OnsetVoiced, Confidence::High},
        {3, 1.25, 1.65, HandleKind::OnsetVoiced, Confidence::High},
        {4, 2.9, 2.90, HandleKind::OnsetVoiced, Confidence::High},
        {5, 4.0, 4.0, HandleKind::ClipEnd}});
    const ContentTimelineProjection placement{0.0, 4.0, 0.0, 4.0};
    TimingCorrespondences analysis{{0.0, 4.0},
        {{{1.0, false}, 1.30}, {{1.25, false}, 1.75}, {{2.9, false}, 3.05}}};
    const auto unblocked = planVocalAlignment(analysis, *grid, placement, 1.0);
    if (!unblocked.grid || unblocked.movedAnchors != 3)
        return false;

    analysis.landmarks.insert(analysis.landmarks.begin(), {{0.9, false}, std::nullopt});
    const auto plan = planVocalAlignment(analysis, *grid, placement, 1.0);
    if (!plan.grid || plan.movedAnchors != 1 || std::abs(plan.grid->tauForward(2.9) - 3.05) > 1e-9
        || std::abs(plan.grid->tauForward(0.9) - grid->tauForward(0.9)) > 1e-9)
        return false;
    const auto& handles = plan.grid->handles();
    return std::adjacent_find(handles.begin(), handles.end(), [](const auto& left, const auto& right) {
        return !TimeGridSnapshot::supportsStretchRatio(
            right.source_seconds - left.source_seconds, right.output_seconds - left.output_seconds);
    }) == handles.end();
}

bool testUnreliableVocalAlignment()
{
    const auto grid = TimeGridSnapshot::makeIdentity(4.0);
    const ContentTimelineProjection placement{0.0, 4.0, 0.0, 4.0};
    const auto target = vocalFixture(4.0, 180.0, {
        {0.62, 0.81, 1.02, 1.19, 0.50}, {1.43, 1.66, 1.96, 2.08, 0.14}, {2.60, 2.82, 3.02, 3.28, 0.40}});
    const auto unrelated = vocalFixture(4.0, 640.0, {
        {0.32, 0.41, 0.51, 0.56, 0.7}, {1.12, 1.21, 1.30, 1.42, 0.6}, {2.30, 2.71, 3.46, 3.82, 0.9}});
    const auto silence = vocalFixture(4.0, 180.0, {});
    const auto analyze = [&](const auto& a, const auto& b) {
        return analyzeVocalAlignment({a, sampleRate, *grid, placement}, {b, sampleRate, *grid, placement});
    };
    if (!analyze(target, unrelated).rejection || !analyze(target, silence).rejection) {
        std::fputs("unrelated vocal or silence was accepted\n", stderr);
        return false;
    }

    std::vector<Syllable> left, right;
    for (int i = 0; i < 8; ++i) {
        const double t = 0.42 + 0.37 * i;
        left.push_back({t, t + 0.05, t + 0.10, t + 0.17, 0.3});
        right.push_back({t + 0.18, t + 0.23, t + 0.28, t + 0.35, 0.3});
    }
    const auto phase = analyze(vocalFixture(4.0, 180.0, left), vocalFixture(4.0, 220.0, right));
    if (!phase.rejection || std::string_view(phase.rejection) != "ambiguous syllable matches")
        std::fprintf(stderr, "repetitive phase: %s\n", phase.rejection ? phase.rejection : "accepted");
    for (size_t i = 0; i < left.size(); ++i) {
        const double shift = 0.10 * i;
        auto& syllable = left[i];
        syllable = {syllable.start - shift, syllable.nucleus - shift, syllable.release - shift,
                    syllable.end - shift, syllable.consonant};
    }
    const auto synchronized = vocalFixture(4.0, 180.0, left);
    const auto unchanged = planVocalAlignment(analyze(synchronized, synchronized), *grid, placement, 1.0);
    return phase.rejection && std::string_view(phase.rejection) == "ambiguous syllable matches"
        && unchanged.alreadyAligned && !unchanged.grid;
}

// 超過單一分析視窗（120 s）的重疊區間會分段跑 DTW 再縫合 landmark；
// 落在視窗間重疊帶的音節只能出現一次，且對齊結果要貫穿兩個視窗。
bool testWindowedLongVocalAlignment()
{
    constexpr double duration = 140.0;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    const ContentTimelineProjection placement{0.0, duration, 0.0, duration};
    std::vector<Syllable> targetSyllables, guideSyllables;
    for (double time = 1.5; time < duration - 1.0; time += 1.9) {
        targetSyllables.push_back({time, time + 0.18, time + 0.46, time + 0.62, 0.45});
        guideSyllables.push_back({time + 0.12, time + 0.30, time + 0.58, time + 0.74, 0.45});
    }
    const auto target = vocalFixture(duration, 196.0, targetSyllables);
    const auto guide = vocalFixture(duration, 260.0, guideSyllables);
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, placement},
                                                {guide, sampleRate, *grid, placement});
    if (analysis.rejection) {
        std::fprintf(stderr, "windowed alignment rejected: %s\n", analysis.rejection);
        return false;
    }
    size_t matched = 0;
    for (const auto& landmark : analysis.landmarks)
        if (landmark.referenceTimelineSeconds)
            ++matched;
    const bool spansWindows = std::any_of(analysis.landmarks.begin(), analysis.landmarks.end(), [](const auto& landmark) {
            return landmark.referenceTimelineSeconds && landmark.target.sourceSeconds < 100.0;
        })
        && std::any_of(analysis.landmarks.begin(), analysis.landmarks.end(), [](const auto& landmark) {
            return landmark.referenceTimelineSeconds && landmark.target.sourceSeconds > 130.0;
        });
    bool duplicates = false;
    for (size_t i = 1; i < analysis.landmarks.size(); ++i)
        if (analysis.landmarks[i].target.sourceSeconds - analysis.landmarks[i - 1].target.sourceSeconds < 0.02)
            duplicates = true;
    const auto plan = planVocalAlignment(analysis, *grid, placement, 1.0);
    if (!plan.grid) {
        std::fprintf(stderr, "windowed alignment: %s (matched %zu)\n",
                     plan.rejection ? plan.rejection : "no change", matched);
        return false;
    }
    return matched >= 40 && spansWindows && !duplicates
        && std::abs(plan.grid->tauForward(targetSyllables.front().start) - guideSyllables.front().start) < 0.08
        && std::abs(plan.grid->tauForward(targetSyllables.back().start) - guideSyllables.back().start) < 0.08;
}

bool testVocalAlignmentTrimAndGuideResolution()
{
    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    const auto targetPlacement = standaloneTimingProjection(*grid, 8.0, 0.5, 2.8);
    const auto sibling = standaloneTimingProjection(*grid, 16.0, 3.5, 1.0);
    const auto guidePlacement = standaloneTimingProjection(*grid, 8.0, 0.2, 2.8);
    const std::vector<ContentTimelineProjection> guides{ {}, {7.3, 1.3, 0.0, 1.3}, guidePlacement, sibling };
    const auto accept = [](size_t) { return true; };
    if (firstMatchingTimingGuide(targetPlacement, guides, accept) != 2
        || firstMatchingTimingGuide(sibling, guides, accept) != 3
        || firstMatchingTimingGuide({30.0, 1.0, 0.0, 1.0}, guides, accept))
        return false;

    const auto target = vocalFixture(5.0, 200.0, {
        {1.01, 1.19, 1.52, 1.65, 0.50}, {1.98, 2.16, 2.51, 2.73, 0.40}});
    const auto guide = vocalFixture(5.0, 250.0, {
        {0.80, 1.00, 1.32, 1.47, 0.50}, {1.78, 1.98, 2.27, 2.49, 0.40}});
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, targetPlacement},
                                                {guide, sampleRate, *grid, guidePlacement});
    const auto result = planVocalAlignment(analysis, *grid, targetPlacement, 1.0, {{3.5, 4.5}});
    const auto blocked = planVocalAlignment(analysis, *grid, targetPlacement, 1.0, {{0.5, 3.3}});
    const auto warped = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart}, {2, 1.0, 1.2}, {3, 5.0, 5.0, HandleKind::ClipEnd}});
    const auto projection = standaloneTimingProjection(*warped, 8.0, 0.5, 2.8);
    return result.grid && result.grid->tauForward(0.5) == 0.5 && result.grid->tauForward(3.3) == 3.3
        && std::abs(result.grid->tauForward(1.01) - 1.10) < 0.06
        && preservesTimingAudioInRange(*grid, *result.grid, {3.5, 4.5})
        && !blocked.grid && blocked.affectsProtectedTiming
        && projection.contentStartSeconds == 0.6 && projection.contentDurationSeconds == 2.8
        && projection.timelineStartSeconds == 8.0 && projection.timelineDurationSeconds == 2.8;
}

bool testSplitVocalAlignmentRecoversSharedPhrase(bool withExistingStretch = false)
{
    constexpr double duration = 24.0;
    const auto grid = withExistingStretch ? TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart}, {2, 9.8, 9.8, HandleKind::UserAdded},
        {3, 10.5, 10.7, HandleKind::UserAdded}, {4, 11.5, 11.5, HandleKind::UserAdded},
        {5, duration, duration, HandleKind::ClipEnd}}) : TimeGridSnapshot::makeIdentity(duration);
    const ContentTimelineProjection targetPlacement{165.08, 18.0, 4.0, 18.0};
    const ContentTimelineProjection guidePlacement{161.08, duration, 0.0, duration};
    std::vector<Syllable> targetSyllables{
        {4.6, 4.73, 5.10, 5.30, 0.50}, {5.6, 5.82, 6.30, 6.50, 0.40},
        {6.78, 6.92, 7.30, 7.51, 0.43}};
    std::vector<Syllable> guideSyllables = targetSyllables;
    for (auto& syllable : guideSyllables) {
        syllable.start += 0.12;
        syllable.nucleus += 0.12;
        syllable.release += 0.12;
        syllable.end += 0.12;
    }
    for (double t = 10.0; t < 21.0; t += 2.0) {
        targetSyllables.push_back({t, t + 0.15, t + 0.50, t + 0.75, 0.45});
        guideSyllables.push_back({t + 0.90, t + 1.05, t + 1.40, t + 1.65, 0.40});
    }

    const auto target = vocalFixture(duration, 200.0, targetSyllables);
    const auto guide = vocalFixture(duration, 250.0, guideSyllables);
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, targetPlacement},
                                                {guide, sampleRate, *grid, guidePlacement});
    const auto result = planVocalAlignment(analysis, *grid, targetPlacement, 1.0, {{0.0, 4.0}, {22.0, duration}});
    if (withExistingStretch && result.grid) {
        SoundTouchStretcher stretcher(sampleRate, 1);
        const auto before = stretcher.stretch(target, *grid);
        const auto after = stretcher.stretch(target, *result.grid);
        const int begin = static_cast<int>(10.0 * sampleRate);
        const int end = static_cast<int>(11.5 * sampleRate);
        if (!std::equal(before.getReadPointer(0) + begin, before.getReadPointer(0) + end,
                        after.getReadPointer(0) + begin)) {
            std::fputs("FAIL: fallback changed rendered audio in the unmatched stretch span\n", stderr);
            return false;
        }
    }
    return result.grid && result.matchedAttacks >= 2
        && std::abs(result.grid->tauForward(4.6) - 4.72) < 0.06
        && preservesTimingAudioInRange(*grid, *result.grid, {0.0, 4.0})
        && preservesTimingAudioInRange(*grid, *result.grid, {10.0, 22.0})
        && preservesTimingAudioInRange(*grid, *result.grid, {22.0, duration});
}

bool testFallbackToShorterOverlappingVocalGuide()
{
    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    const ContentTimelineProjection placement{0.0, 5.0, 0.0, 5.0};
    const ContentTimelineProjection shortGuide{0.0, 4.0, 0.0, 4.0};
    const auto target = vocalFixture(5.0, 200.0, {
        {0.6, 0.73, 1.1, 1.3, 0.5}, {1.6, 1.82, 2.30, 2.50, 0.40}, {2.78, 2.92, 3.30, 3.51, 0.43}});
    const auto guide = vocalFixture(5.0, 250.0, {
        {0.72, 0.85, 1.22, 1.42, 0.5}, {1.72, 1.94, 2.42, 2.62, 0.40}, {2.90, 3.04, 3.42, 3.63, 0.43}});
    juce::AudioBuffer<float> silence(1, 5 * sampleRate);
    silence.clear();
    std::vector<size_t> tried;
    const std::vector<ContentTimelineProjection> guides{shortGuide, placement};
    const auto chosen = firstMatchingTimingGuide(placement, guides, [&](size_t i) {
        tried.push_back(i);
        const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, placement},
                                                    {i == 0 ? guide : silence, sampleRate, *grid, guides[i]});
        return planVocalAlignment(analysis, *grid, placement, 1.0).grid != nullptr;
    });
    return chosen == 0 && tried == std::vector<size_t>{1, 0};
}

bool testSplitVocalAlignmentAcrossPhraseWindowBoundary()
{
    constexpr double duration = 24.0;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    const ContentTimelineProjection targetPlacement{165.08, 18.0, 4.0, 18.0};
    const ContentTimelineProjection guidePlacement{161.08, duration, 0.0, duration};
    std::vector<Syllable> targetSyllables{{8.90, 8.97, 9.08, 9.19, 0.50},
                                         {9.39, 9.49, 9.61, 9.74, 0.43},
                                         {9.93, 10.07, 10.25, 10.38, 0.45}};
    std::vector<Syllable> guideSyllables{{8.98, 9.05, 9.16, 9.27, 0.50},
                                        {9.47, 9.57, 9.69, 9.82, 0.43},
                                        {10.01, 10.15, 10.33, 10.46, 0.45}};
    for (double t : {4.4, 6.0, 13.8, 15.4, 17.9, 19.6}) {
        targetSyllables.push_back({t, t + 0.15, t + 0.50, t + 0.75, 0.45});
        guideSyllables.push_back({t + 0.90, t + 1.05, t + 1.40, t + 1.65, 0.40});
    }
    const auto target = vocalFixture(duration, 200.0, targetSyllables);
    const auto guide = vocalFixture(duration, 250.0, guideSyllables);
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, targetPlacement},
                                                {guide, sampleRate, *grid, guidePlacement});
    const auto result = planVocalAlignment(analysis, *grid, targetPlacement, 1.0);
    const auto duplicate = std::adjacent_find(analysis.landmarks.begin(), analysis.landmarks.end(),
        [](const auto& left, const auto& right) {
            return right.target.sourceSeconds - left.target.sourceSeconds < 0.02;
        });
    return result.grid && std::abs(result.grid->tauForward(8.90) - 8.98) < 0.04
        && duplicate == analysis.landmarks.end();
}

bool testSplitVocalAlignmentRecoversTailPhrase()
{
    constexpr double duration = 20.0;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    const ContentTimelineProjection targetPlacement{165.08, 12.0, 4.0, 12.0};
    const ContentTimelineProjection guidePlacement{161.08, duration, 0.0, duration};
    std::vector<Syllable> targetSyllables{{13.10, 13.17, 13.28, 13.39, 0.50},
                                         {13.59, 13.69, 13.81, 13.94, 0.43},
                                         {14.13, 14.27, 14.45, 14.58, 0.45}};
    std::vector<Syllable> guideSyllables{{13.18, 13.25, 13.36, 13.47, 0.50},
                                        {13.67, 13.77, 13.89, 14.02, 0.43},
                                        {14.21, 14.35, 14.53, 14.66, 0.45}};
    for (double t : {4.3, 6.3, 8.3, 10.3, 11.6}) {
        targetSyllables.push_back({t, t + 0.15, t + 0.50, t + 0.75, 0.45});
        guideSyllables.push_back({t + 0.70, t + 0.85, t + 1.20, t + 1.45, 0.40});
    }
    const auto target = vocalFixture(duration, 200.0, targetSyllables);
    const auto guide = vocalFixture(duration, 250.0, guideSyllables);
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, targetPlacement},
                                                {guide, sampleRate, *grid, guidePlacement});
    const auto result = planVocalAlignment(analysis, *grid, targetPlacement, 1.0);
    return result.grid && std::abs(result.grid->tauForward(13.59) - 13.67) < 0.04;
}

bool testSplitVocalAlignmentPrefersMatchedSyllable()
{
    constexpr double duration = 24.0;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    const ContentTimelineProjection targetPlacement{165.08, 18.0, 4.0, 18.0};
    const ContentTimelineProjection guidePlacement{161.08, duration, 0.0, duration};
    std::vector<Syllable> targetSyllables, guideSyllables;
    for (int i = 0; i < 6; ++i) {
        const double t = 7.0 - 1.23 + 0.65 * i;
        const double delay = t > 8.0 ? 0.09 : 0.16;
        const double consonant = 0.45 + (i % 2) * 0.10;
        targetSyllables.push_back({t, t + 0.08, t + 0.26, t + 0.39, consonant});
        guideSyllables.push_back({t + delay, t + 0.08 + delay, t + 0.26 + delay, t + 0.39 + delay, consonant});
    }
    for (double t : {13.1, 14.8, 16.5, 18.2, 19.9}) {
        targetSyllables.push_back({t, t + 0.15, t + 0.50, t + 0.75, 0.45});
        guideSyllables.push_back({t + 0.90, t + 1.05, t + 1.40, t + 1.65, 0.40});
    }
    const auto target = vocalFixture(duration, 200.0, targetSyllables);
    const auto guide = vocalFixture(duration, 250.0, guideSyllables);
    const auto analysis = analyzeVocalAlignment({target, sampleRate, *grid, targetPlacement},
                                                {guide, sampleRate, *grid, guidePlacement});
    const auto result = planVocalAlignment(analysis, *grid, targetPlacement, 1.0);
    return result.grid && std::abs(result.grid->tauForward(7.075) - 7.235) < 0.04;
}

bool testReferenceAlignment()
{
    const auto target = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 3.5, 3.48, HandleKind::UserAdded},
        {3, 4.0, 4.0, HandleKind::ClipEnd}
    });
    const auto guide = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 1.0, 1.04, HandleKind::UserAdded},
        {3, 4.5, 4.5, HandleKind::ClipEnd}
    });
    const ContentTimelineProjection targetPlacement{10.05, 4.0, 0, 4.0};
    const ContentTimelineProjection guidePlacement{9.8, 4.2, 0.3, 4.2};
    const std::vector<TimingOnset> targetOnsets{{0.5, false}, {1.1, true}, {1.97, false}, {2.8, true}};
    const std::vector<TimingOnset> guideOnsets{{1.10, false}, {1.68, true}, {2.56, false}};
    const auto align = [&](const auto& guides, double strength) {
        return alignTimingToReference(targetOnsets, *target, targetPlacement,
                                      guides, *guide, guidePlacement, strength);
    };
    const auto tight = align(guideOnsets, 1.0);
    const auto gentle = align(guideOnsets, 0.5);
    if (!tight.grid || !gentle.grid || tight.movedAnchors != 3 || gentle.movedAnchors != 3)
        return false;
    for (size_t i = 0; i < guideOnsets.size(); ++i) {
        const double source = targetOnsets[i].sourceSeconds;
        const double expected = targetPlacement.projectTimelineTimeToContent(
            guidePlacement.projectContentTimeToTimeline(guide->tauForward(guideOnsets[i].sourceSeconds)));
        if (std::abs(tight.grid->tauForward(source) - expected) > 1e-9
            || std::abs(gentle.grid->tauForward(source)
                - (target->tauForward(source) + expected) * 0.5) > 1e-9)
            return false;
    }
    const std::vector<TimingOnset> ambiguous{{0.96, false}, {1.052, false}, {1.68, true}, {2.56, false}};
    const auto repeated = alignTimingToReference(targetOnsets, *tight.grid, targetPlacement,
                                                  guideOnsets, *guide, guidePlacement, 1.0);
    const auto unreliable = align(ambiguous, 1.0);
    const auto& handles = tight.grid->handles();
    for (size_t i = 1; i < handles.size(); ++i)
        if (!TimeGridSnapshot::supportsStretchRatio(
            handles[i].source_seconds - handles[i - 1].source_seconds,
            handles[i].output_seconds - handles[i - 1].output_seconds))
            return false;
    return tight.grid->totalDurationSeconds() == 4.0
        && std::abs(tight.grid->tauForward(2.8) - target->tauForward(2.8)) < 1e-9
        && tight.grid->tauForward(3.5) == 3.48
        && repeated.alreadyAligned && !repeated.grid
        && !unreliable.alreadyAligned && !unreliable.grid
        && !align(guideOnsets, 0.0).grid;
}

bool testPooledSplitsCanAlignIndependently()
{
    const auto base = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 2.4, 2.4, HandleKind::InternalOnset},
        {3, 2.95, 2.95, HandleKind::InternalOnset},
        {4, 3.5, 3.5, HandleKind::InternalOnset},
        {5, 6.0, 6.0, HandleKind::ClipEnd}
    });
    const ContentTimelineProjection lead{10.0, 6.0, 0.0, 6.0};
    const ContentTimelineProjection first{10.0, 2.0, 0.0, 2.0};
    const ContentTimelineProjection second{13.0, 2.0, 2.0, 2.0};
    const std::vector<TimingOnset> firstAttacks{{0.4, true}, {0.95, false}, {1.5, true}};
    const std::vector<TimingOnset> firstReference{{0.46, true}, {1.01, false}, {1.56, true}};
    const std::vector<TimingOnset> secondAttacks{{2.4, false}, {2.95, true}, {3.5, false}};
    const std::vector<TimingOnset> secondReference{{3.34, false}, {3.89, true}, {4.44, false}};

    const auto firstPlan = alignTimingToReference(firstAttacks, *base, first,
        firstReference, *base, lead, 1.0, {{2.0, 4.0}, {4.0, 6.0}});
    const auto copyConflict = alignTimingToReference(firstAttacks, *base, first,
        firstReference, *base, lead, 1.0, {{0.0, 2.0}});
    if (!firstPlan.grid || copyConflict.grid || !copyConflict.affectsProtectedTiming)
        return false;
    const auto alignSecond = [&](const TimeGridSnapshot& current) {
        return alignTimingToReference(secondAttacks, current, second,
            secondReference, *base, lead, 0.5, {{0.0, 2.0}, {4.0, 6.0}});
    };
    const auto preview = alignSecond(*base);
    const auto combined = alignSecond(*firstPlan.grid);
    if (!preview.grid || !combined.grid
        || !preservesTimingAudioInRange(*preview.grid, *combined.grid, {2.0, 4.0})
        || std::abs(combined.grid->tauForward(0.4) - 0.46) > 1e-9
        || std::abs(combined.grid->tauForward(2.4) - 2.37) > 1e-9)
        return false;

    juce::AudioBuffer<float> input(1, sampleRate * 6);
    for (int s = 0; s < input.getNumSamples(); ++s)
        input.setSample(0, s, static_cast<float>(std::sin(2.0 * pi * 221 * s / sampleRate)));
    SoundTouchStretcher stretcher(sampleRate, 1);
    const auto firstAudio = stretcher.stretch(input, *firstPlan.grid);
    const auto combinedAudio = stretcher.stretch(input, *combined.grid);
    const auto restored = restoreOriginalTimingInRange(*combined.grid, {0.0, 2.0}, {{2.0, 4.0}});
    if (!restored || !restored->isIdentityInOutputRange(0.0, 2.0))
        return false;
    const auto restoredAudio = stretcher.stretch(input, *restored);
    for (int s = 0; s < input.getNumSamples(); ++s) {
        if (s >= 2 * sampleRate && firstAudio.getSample(0, s) != input.getSample(0, s))
            return false;
        if ((s < 2 * sampleRate || s >= 4 * sampleRate)
            && combinedAudio.getSample(0, s) != firstAudio.getSample(0, s))
            return false;
        if (restoredAudio.getSample(0, s) != (s < 2 * sampleRate
            ? input.getSample(0, s) : combinedAudio.getSample(0, s)))
            return false;
    }
    return true;
}

bool testSameTimeMapCanStillChangeStretchedSiblingAudio()
{
    const auto before = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 1.0, 1.2, HandleKind::UserAdded},
        {3, 3.0, 3.0, HandleKind::ClipEnd}
    });
    auto handles = before->handles();
    handles.insert(handles.begin() + 2, {4, 2.0, before->tauForward(2.0), HandleKind::InternalOnset});
    const auto after = TimeGridSnapshot::makeFromHandles(std::move(handles));
    return after && preservesTimingAudioInRange(*before, *after, {0.0, 1.2})
        && !preservesTimingAudioInRange(*before, *after, {1.2, 2.1});
}

bool testRestoreOriginalClipTiming()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.5, 0.6, HandleKind::OnsetVoiced},
        {3, 1.0, 1.0, HandleKind::InternalOnset},
        {4, 1.5, 1.4, HandleKind::UserAdded},
        {5, 2.0, 2.0, HandleKind::InternalOnset},
        {6, 3.0, 3.0, HandleKind::ClipEnd}
    });
    const auto restored = restoreOriginalTimingInRange(*grid, {0.0, 1.0}, {{1.0, 2.0}});
    if (!restored || restored->tauForward(0.5) != 0.5 || restored->tauForward(1.5) != 1.4
        || !preservesTimingAudioInRange(*grid, *restored, {1.0, 3.0})
        || restoreOriginalTimingInRange(*grid, {0.0, 1.0}, {{0.25, 0.75}})
        || restoreOriginalTimingInRange(*grid, {0.0, 0.8})
        || restoreOriginalTimingInRange(*grid, {2.0, 3.0}))
        return false;
    const auto whole = restoreOriginalTimingInRange(*grid, {-0.05, 3.05});
    return whole && whole->isIdentity() && whole->totalDurationSeconds() == 3.0;
}

bool testDetectAttacksAcrossPitch()
{
    constexpr int rate = 16000;
    const std::vector<double> attacks{0.35, 0.82, 1.44};
    for (const int pitch : {180, 320}) {
        juce::AudioBuffer<float> audio(2, 2 * rate);
        audio.clear();
        for (const double onset : attacks) {
            for (int i = 0; i < rate / 8; ++i) {
                const float value = static_cast<float>(std::min(1.0, i / (rate * 0.01))
                    * std::sin(2.0 * pi * pitch * i / rate));
                const int sample = static_cast<int>(onset * rate) + i;
                audio.setSample(0, sample, value);
                audio.setSample(1, sample, -value);
            }
        }
        const auto onsets = detectTimingOnsets(audio, rate);
        if (onsets.size() != attacks.size())
            return false;
        for (size_t i = 0; i < attacks.size(); ++i)
            if (std::abs(onsets[i].sourceSeconds - attacks[i]) > 0.01)
                return false;
    }
    return true;
}

bool testIsolatedAttackStaysPut()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.5, 0.5, HandleKind::InternalOnset},
        {3, 1.0, 1.0, HandleKind::InternalOnset},
        {4, 1.8, 1.8, HandleKind::InternalOnset},
        {5, 5.0, 5.0, HandleKind::UserAdded},
        {6, 6.0, 6.0, HandleKind::ClipEnd}
    });
    const ContentTimelineProjection placement{0.0, 6.0, 0.0, 6.0};
    const std::vector<TimingOnset> target{{0.5, true}, {1.0, false}, {1.8, true}, {4.1, false}};
    const std::vector<TimingOnset> guide{{0.6, true}, {1.1, false}, {1.9, true}, {4.2, false}};
    const auto result = alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0);
    return result.grid && result.movedAnchors == 3
        && std::abs(result.grid->tauForward(4.1) - 4.1) < 1e-9
        && std::any_of(result.grid->handles().begin(), result.grid->handles().end(), [](const auto& handle) {
            return handle.id == 5 && handle.output_seconds == 5.0;
        });
}

bool testLoudAudioOutsideOverlapDoesNotHideAttacks()
{
    static constexpr int rate = 16000;
    juce::AudioBuffer<float> targetAudio(1, 5 * rate), guideAudio(1, 5 * rate);
    targetAudio.clear();
    guideAudio.clear();
    const auto pulse = [](auto& audio, double time, double amplitude) {
        for (int i = 0; i < rate / 8; ++i)
            audio.setSample(0, static_cast<int>(std::lround(time * rate)) + i,
                static_cast<float>(amplitude * std::min(1.0, i / (rate * 0.01))
                    * std::sin(2.0 * pi * 220.0 * i / rate)));
    };

    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    const auto guideGrid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 1.0, 2.0, HandleKind::UserAdded},
        {3, 5.0, 5.0, HandleKind::ClipEnd}
    });
    if (!guideGrid)
        return false;

    // The guide starts inside its source, and its existing timing grid maps that
    // cropped region to a different source range.
    const ContentTimelineProjection targetPlacement{10.0, 5.0, 0.0, 5.0};
    const ContentTimelineProjection guidePlacement{11.0, 3.0, 2.0, 3.0};
    pulse(targetAudio, 0.35, 1.0);
    pulse(guideAudio, 0.35, 1.0);
    for (const double time : {11.35, 11.8, 12.45, 13.05}) {
        pulse(targetAudio, targetPlacement.projectTimelineTimeToContent(time) + 0.04, 0.12);
        pulse(guideAudio, guideGrid->tauInverse(guidePlacement.projectTimelineTimeToContent(time)), 0.12);
    }

    const auto targets = detectTimingOnsetsInOverlap(targetAudio, rate, *grid, targetPlacement, guidePlacement);
    const auto guides = detectTimingOnsetsInOverlap(guideAudio, rate, *guideGrid, guidePlacement, targetPlacement);
    const auto plan = alignTimingToReference(targets, *grid, targetPlacement, guides, *guideGrid, guidePlacement, 1.0);
    return targets.size() == 4 && guides.size() == 4 && plan.grid && plan.movedAnchors == 4
        && std::abs(plan.grid->tauForward(0.35) - 0.35) < 1e-9;
}

bool testTimingRejectionReportsStageAndCounts()
{
    const auto grid = TimeGridSnapshot::makeIdentity(3.0);
    const ContentTimelineProjection placement{0.0, 3.0, 0.0, 3.0};
    const std::vector<TimingOnset> targets{{0.4, true}, {1.0, false}, {1.6, true}};
    const std::vector<TimingOnset> guides{{0.44, true}, {1.04, false}, {2.1, true}};
    const auto plan = [&](const std::vector<TimingOnset>& guide) {
        return alignTimingToReference(targets, *grid, placement, guide, *grid, placement, 1.0);
    };
    const auto noAttacks = plan({});
    const auto notEnoughMatches = plan(guides);
    return !noAttacks.grid && noAttacks.rejection
        && std::string_view(noAttacks.rejection).find("detected attacks") != std::string_view::npos
        && noAttacks.targetAttacks == 3 && noAttacks.referenceAttacks == 0 && noAttacks.matchedAttacks == 0
        && !notEnoughMatches.grid && notEnoughMatches.rejection
        && std::string_view(notEnoughMatches.rejection).find("reliable matches") != std::string_view::npos
        && notEnoughMatches.targetAttacks == 3 && notEnoughMatches.referenceAttacks == 3
        && notEnoughMatches.matchedAttacks == 2;
}

bool testLastFramesOfOverlapCanProvideTheThirdMatch()
{
    static constexpr int rate = 16000;
    juce::AudioBuffer<float> targetAudio(1, 3 * rate), guideAudio(1, 3 * rate);
    targetAudio.clear();
    guideAudio.clear();
    const auto attack = [](auto& audio, double time) {
        const int start = static_cast<int>(std::lround(time * rate));
        for (int i = 0; i < rate / 8; ++i)
            audio.setSample(0, start + i, static_cast<float>(std::sin(2.0 * pi * 200.0 * i / rate)));
    };
    for (const double time : {0.49, 1.14, 1.99}) {
        attack(guideAudio, time);
        attack(targetAudio, time - 0.165);
    }
    const auto grid = TimeGridSnapshot::makeIdentity(3.0);
    const ContentTimelineProjection targetPlacement{0.0, 3.0, 0.0, 3.0};
    const ContentTimelineProjection guidePlacement{0.0, 2.0, 0.0, 2.0};
    const auto targets = detectTimingOnsetsInOverlap(targetAudio, rate, *grid, targetPlacement, guidePlacement);
    const auto guides = detectTimingOnsetsInOverlap(guideAudio, rate, *grid, guidePlacement, targetPlacement);
    const auto plan = alignTimingToReference(targets, *grid, targetPlacement, guides, *grid, guidePlacement, 0.5);
    return guides.size() == 3 && guides.back().sourceSeconds >= 1.985
        && guides.back().sourceSeconds < 2.0 && plan.grid && plan.matchedAttacks == 3;
}

bool testPeriodicAttacksDoNotSlipByASyllable()
{
    const auto grid = TimeGridSnapshot::makeIdentity(3.0);
    const ContentTimelineProjection placement{0.0, 3.0, 0.0, 3.0};
    for (const auto& [spacing, delay] : {std::pair{0.24, 0.13}, std::pair{0.18, 0.125}, std::pair{0.18, 0.162}}) {
        std::vector<TimingOnset> target, guide;
        for (int i = 0; i < 7; ++i) {
            const auto guideTime = 0.4 + i * spacing;
            guide.push_back({guideTime, false});
            target.push_back({guideTime + delay, false});
        }
        if (alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0).grid)
            return false;
    }
    return true;
}

bool testDenseAttacksPreferClearlyCloserSyllables()
{
    const auto grid = TimeGridSnapshot::makeIdentity(3.0);
    const ContentTimelineProjection placement{0.0, 3.0, 0.0, 3.0};
    for (const double delay : {0.025, 0.040}) {
        std::vector<TimingOnset> target, guide;
        for (int i = 0; i < 7; ++i) {
            const auto guideTime = 0.4 + i * 0.18;
            guide.push_back({guideTime, false});
            target.push_back({guideTime + delay, false});
        }
        const auto result = alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0);
        if (!result.grid || result.movedAnchors != static_cast<int>(target.size())
            || std::abs(result.grid->tauForward(target[3].sourceSeconds) - guide[3].sourceSeconds) >= 1e-9)
            return false;
    }
    return true;
}

bool testExtraLeadingAttackDoesNotHidePhaseAmbiguity()
{
    const auto grid = TimeGridSnapshot::makeIdentity(2.5);
    const ContentTimelineProjection placement{0.0, 2.5, 0.0, 2.5};
    std::vector<TimingOnset> target{{0.345, false}}, guide;
    for (int i = 0; i < 7; ++i) {
        const double onset = 0.4 + i * 0.18;
        guide.push_back({onset, false});
        if (i < 6)
            target.push_back({onset + 0.125, false});
    }
    return !alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0).grid;
}

bool testBlockedAnchorDoesNotDriftAway()
{
    const auto grid = TimeGridSnapshot::makeIdentity(2.5);
    const ContentTimelineProjection placement{0.0, 2.5, 0.0, 2.5};
    const std::vector<TimingOnset> target{{0.50, true}, {0.63, false}, {1.25, true}, {1.85, false}};
    const std::vector<TimingOnset> guide{{0.46, true}, {0.69, false}, {1.25, true}, {1.85, false}};
    return !alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0).grid;
}

bool testBlockedAttackDoesNotDiscardSafeEdits()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.35, 0.35, HandleKind::UserAdded},
        {3, 0.95, 0.95, HandleKind::UserAdded},
        {4, 3.0, 3.0, HandleKind::ClipEnd}
    });
    const ContentTimelineProjection placement{0.0, 3.0, 0.0, 3.0};
    const std::vector<TimingOnset> target{{0.60, true}, {0.73, false},
        {1.35, true}, {1.90, false}, {2.45, true}};
    const std::vector<TimingOnset> guide{{0.552, true}, {0.763, false},
        {1.39, true}, {1.94, false}, {2.49, true}};
    double gentleMaxMove = 0.0;
    double intermediateMaxMove = 0.0;
    double tightMaxMove = 0.0;
    for (const double strength : {0.5, 0.75, 1.0}) {
        const auto plan = alignTimingToReference(target, *grid, placement, guide, *grid, placement, strength);
        if (!plan.grid) {
            std::fprintf(stderr, "Safe attacks discarded: %s\n", plan.rejection);
            return false;
        }
        if (plan.matchedAttacks != 5 || plan.movedAnchors != 3
            || std::abs(plan.maxMoveSeconds - 0.04 * strength) > 1e-9)
            return false;
        for (size_t i = 0; i < target.size(); ++i) {
            const auto before = target[i].sourceSeconds;
            const auto expected = i < 2 ? before : before + 0.04 * strength;
            if (std::abs(plan.grid->tauForward(before) - expected) > 1e-9)
                return false;
        }
        if (strength == 0.5)
            gentleMaxMove = plan.maxMoveSeconds;
        else if (strength == 0.75)
            intermediateMaxMove = plan.maxMoveSeconds;
        else
            tightMaxMove = plan.maxMoveSeconds;
    }
    return gentleMaxMove < intermediateMaxMove && intermediateMaxMove < tightMaxMove;
}

bool testBlockedAttackKeepsSafeNeighbor()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.34, 0.34, HandleKind::UserAdded},
        {3, 2.0, 2.0, HandleKind::ClipEnd}
    });
    const ContentTimelineProjection placement{0.0, 2.0, 0.0, 2.0};
    const std::vector<TimingOnset> target{{0.50, true}, {0.63, false}, {0.90, true}};
    const std::vector<TimingOnset> guide{{0.56, true}, {0.643, false}, {0.915, true}};
    const auto plan = alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0);
    return plan.grid && plan.movedAnchors == 1 && plan.matchedAttacks == 3
        && std::abs(plan.grid->tauForward(0.90) - 0.915) < 1e-9
        && std::abs(plan.grid->tauForward(0.63) - 0.643) < 0.013;
}

bool testProtectedSiblingDoesNotDiscardIndependentMove()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.34, 0.34, HandleKind::UserAdded},
        {3, 1.17, 1.17, HandleKind::UserAdded},
        {4, 2.0, 2.0, HandleKind::ClipEnd}
    });
    const ContentTimelineProjection placement{0.0, 2.0, 0.0, 2.0};
    const std::vector<TimingOnset> target{{0.50, true}, {0.63, false}, {0.90, true}, {1.50, false}};
    const std::vector<TimingOnset> guide{{0.56, true}, {0.643, false}, {0.915, true}, {1.54, false}};
    const TimingOutputRange sibling{1.0, 1.17};
    const auto plan = alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0, {sibling});
    return plan.grid && plan.movedAnchors == 1 && plan.matchedAttacks == 4
        && std::abs(plan.grid->tauForward(1.50) - 1.54) < 1e-9
        && preservesTimingAudioInRange(*grid, *plan.grid, sibling);
}

bool testUnpoolHintRequiresSafeUnpooledMoves()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.35, 0.35, HandleKind::UserAdded},
        {3, 0.95, 0.95, HandleKind::UserAdded},
        {4, 2.0, 2.0, HandleKind::ClipEnd}
    });
    const ContentTimelineProjection placement{0.0, 2.0, 0.0, 2.0};
    const std::vector<TimingOnset> target{{0.60, true}, {0.73, false}, {1.35, true}};
    const std::vector<TimingOnset> guide{{0.552, true}, {0.763, false}, {1.35, true}};
    const auto unpooled = alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0);
    const auto pooled = alignTimingToReference(target, *grid, placement, guide, *grid, placement, 1.0, {{0.4, 0.5}});
    return !unpooled.grid && !pooled.grid && pooled.matchedAttacks == 3 && !pooled.affectsProtectedTiming
        && juce::String(pooled.rejection) == "stretch would worsen a reliable match";
}
}

namespace {
bool testStereoRenderCache()
{
    using OpenTune::RenderCache;
    using OpenTune::TimeCoordinate::sampleRateProject;
    constexpr int frames = 128;
    constexpr int origin = 64;
    constexpr int nativeFrames = 384;
    constexpr double targetRate = 48000.0;
    constexpr double sourceRate = RenderCache::kSampleRate;
    auto native = std::make_shared<juce::AudioBuffer<float>>(2, nativeFrames);
    auto canonical = std::make_shared<juce::AudioBuffer<float>>(2, 2 * frames);
    for (int channel = 0; channel < 2; ++channel) {
        std::fill_n(native->getWritePointer(channel), nativeFrames, channel == 0 ? 0.1f : 0.4f);
        canonical->copyFrom(channel, 0, *native, channel, origin, 2 * frames);
    }

    RenderCache cache;
    cache.setCanonicalSource(canonical, origin, {native, sourceRate, 0}, true);
    if (!cache.prepareForPlaybackSampleRate(sourceRate))
        return false;
    cache.reconcileFullPlanAndRequest({{0, frames}, {frames, 2 * frames}}, {{0, 2 * frames}}, 1);
    const auto jobs = cache.getPendingJobs();
    if (jobs.size() != 2 || !cache.claimPendingJob(jobs[0]) || !cache.claimPendingJob(jobs[1]))
        return false;
    std::vector<float> stereo(2 * frames, 0.25f);
    std::fill_n(stereo.begin() + frames, frames, -0.75f);
    const auto complete = [&cache](int start, int end, uint64_t revision,
                                   std::vector<float> audio, int channels) {
        auto transaction = cache.prepareChunkCompletion(start, end, revision, std::move(audio), channels);
        transaction.commit();
        return transaction.finish();
    };
    if (complete(0, frames, jobs[0].targetRevision, std::move(stereo), 2)
            != RenderCache::ChunkRenderResult::Published
        || complete(frames, 2 * frames, jobs[1].targetRevision,
                    std::vector<float>(frames, 0.5f), 1)
            != RenderCache::ChunkRenderResult::Published)
        return false;

    juce::AudioBuffer<float> output(2, 2 * frames);
    for (bool prepared : {false, true}) {
        output.clear();
        if (prepared)
            cache.overlayPreparedAudio(output, 0, 2 * frames, origin, sourceRate, 1);
        else
            cache.overlayCanonicalAudio(output, 0, 2 * frames, 0);
        for (int channel = 0; channel < 2; ++channel)
            for (int frame = 0; frame < 2 * frames; ++frame)
                if (output.getSample(channel, frame) != (frame < frames ? (channel == 0 ? 0.25f : -0.75f) : 0.5f))
                    return false;
    }

    if (!cache.prepareForPlaybackSampleRate(targetRate))
        return false;
    const auto start = sampleRateProject(origin, sourceRate, targetRate);
    const int count = static_cast<int>(sampleRateProject(origin + 2 * frames, sourceRate, targetRate) - start);
    output.setSize(2, count);
    output.clear();
    cache.overlayPreparedAudio(output, 0, count, start, targetRate, 1);
    OpenTune::ResamplingManager resampler;
    for (int channel = 0; channel < 2; ++channel) {
        // Both sides of the mixed-channel boundary must match continuous resampling.
        const auto* dry = native->getReadPointer(channel);
        std::vector<float> continuous(dry, dry + nativeFrames);
        std::fill_n(continuous.begin() + origin, frames, channel == 0 ? 0.25f : -0.75f);
        std::fill_n(continuous.begin() + origin + frames, frames, 0.5f);
        const auto expected = resampler.resampleRange(continuous.data(), continuous.size(),
            sourceRate, targetRate, 0, start, count);
        for (int frame = 0; frame < count; ++frame)
            if (!(std::abs(output.getSample(channel, frame) - expected[frame]) <= 1e-5f))
                return false;
    }
    return true;
}

bool testClearRejectsOldTimeStretchBuild()
{
    OpenTune::TimeStretchCache cache;
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 2401, 0};
    const uint32_t oldGeneration = cache.beginBuild(key);
    cache.clear();
    const uint32_t newGeneration = cache.beginBuild(key);

    cache.store(key, {1.0f, 1.0f, 1.0f, 1.0f}, 1, 1, 44100.0, oldGeneration);
    juce::AudioBuffer<float> destination(1, 4);
    if (cache.sliceCanonicalForOutputRange(key, 1, 1, 0, destination, 0, 4) != 0)
        return false;

    cache.store(key, {2.0f, 2.0f, 2.0f, 2.0f}, 2, 1, 44100.0, newGeneration);
    destination.clear();
    return cache.sliceCanonicalForOutputRange(key, 2, 1, 0, destination, 0, 4) == 4
        && destination.getSample(0, 0) == 2.0f
        && destination.getSample(0, 3) == 2.0f;
}

bool testConcurrentTimeStretchPublicationAndClear()
{
    const auto baseline = OpenTune::RenderCache::globalCacheCurrentBytes().load();
    bool intact = true;
    {
        OpenTune::TimeStretchCache cache;
        cache.prepareForPlaybackSampleRate(44100.0);
        const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 2402, 0};
        std::atomic<bool> ready{false};
        std::atomic<bool> done{false};
        std::thread audio([&] {
            juce::AudioBuffer<float> destination(2, 256);
            ready.store(true, std::memory_order_release);
            do
            {
                const int copied = cache.sliceForOutputRange(
                    key, 1, 1, 0, destination, 0, 256, 44100.0);
                if (copied != 0 && copied != 256)
                    intact = false;
                if (copied == 256)
                {
                    const float value = destination.getSample(0, 0);
                    intact = intact && (value == 0.25f || value == 0.75f);
                    for (int channel = 0; channel < 2; ++channel)
                        for (int sample = 0; sample < 256; ++sample)
                            intact = intact && destination.getSample(channel, sample) == value;
                }
            }
            while (!done.load(std::memory_order_acquire));
        });
        while (!ready.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (int publication = 0; publication < 2048; ++publication)
        {
            if (publication % 8 == 0)
                cache.clear();
            const auto generation = cache.beginBuild(key);
            cache.store(key, std::vector<float>(256, publication % 2 == 0 ? 0.25f : 0.75f),
                        1, 1, 44100.0, generation);
        }
        done.store(true, std::memory_order_release);
        audio.join();
        cache.collectPlaybackSnapshots();
        juce::AudioBuffer<float> finalOutput(1, 256);
        intact = intact && cache.sliceForOutputRange(
            key, 1, 1, 0, finalOutput, 0, 256, 44100.0) == 256;
        intact = intact && finalOutput.getSample(0, 255) == 0.75f;
    }
    return intact && OpenTune::RenderCache::globalCacheCurrentBytes().load() == baseline;
}

bool testTrimmedStereoTimeStretchRead()
{
    using namespace OpenTune;
    const ContentKey key{DomainKind::ARAAudioModification, 4721, 0};
    TimeStretchCache cache;
    cache.prepareForPlaybackSampleRate(48000.0);
    juce::AudioBuffer<float> input(2, 4410);
    input.clear();
    for (int i = 0; i < input.getNumSamples(); ++i) {
        input.setSample(0, i, 0.25f);
        input.setSample(1, i, -0.5f);
    }
    cache.storeBuffer(key, std::move(input), 17, 2, 44100.0, cache.beginBuild(key));

    juce::AudioBuffer<float> playback(2, 128);
    return cache.sliceForOutputRange(key, 17, 1, 1200, playback, 0, 128, 48000.0) == 0
        && cache.sliceForOutputRange(key, 17, 2, 1200, playback, 0, 128, 48000.0) == 128
        && std::abs(playback.getSample(0, 64) - 0.25f) < 0.001f
        && std::abs(playback.getSample(1, 64) + 0.5f) < 0.001f;
}
} // namespace

int main()
{
    if (!testFallbackToShorterOverlappingVocalGuide()) {
        std::fputs("FAIL: vocal alignment did not fall back to the shorter matching guide\n", stderr);
        return 1;
    }
    if (!testVocalSequenceAlignment()) {
        std::fputs("FAIL: vocal alignment of doubles, harmonies, wide offsets or strengths\n", stderr);
        return 1;
    }
    if (!testSustainedVowelAlignment()) {
        std::fputs("FAIL: vocal alignment of sustained vowels and releases\n", stderr);
        return 1;
    }
    if (!testUnmatchedVocalSyllableStaysFixed()) {
        std::fputs("FAIL: vocal alignment moved an unmatched syllable or lost independent edits\n", stderr);
        return 1;
    }
    if (!testVocalAttackAlignmentAboveGuideNoiseFloor()) {
        std::fputs("FAIL: the guide noise floor hid correctly matched vocal attacks\n", stderr);
        return 1;
    }
    if (!testVocalAlignmentKeepsWarpCrossingOverlapBoundary()) {
        std::fputs("FAIL: a warp crossing the overlap boundary blocked independent edits\n", stderr);
        return 1;
    }
    if (!testVocalAlignmentUpdatesPreviousAlignment()) {
        std::fputs("FAIL: repeat alignment did not update an existing alignment anchor safely\n", stderr);
        return 1;
    }
    if (!testVocalAlignmentRollbackKeepsStretchWithinLimits()) {
        std::fputs("FAIL: alignment rollback produced an out-of-range stretch or lost an independent edit\n", stderr);
        return 1;
    }
    if (!testUnreliableVocalAlignment()) {
        std::fputs("FAIL: vocal alignment accepted silence, unrelated audio or ambiguous syllables\n", stderr);
        return 1;
    }
    if (!testWindowedLongVocalAlignment()) {
        std::fputs("FAIL: windowed alignment of long overlapping clips\n", stderr);
        return 1;
    }
    if (!testVocalAlignmentTrimAndGuideResolution()) {
        std::fputs("FAIL: standalone alignment guide resolution or trim/sibling protection\n", stderr);
        return 1;
    }
    if (!testSplitVocalAlignmentRecoversSharedPhrase()) {
        std::fputs("FAIL: overlapping unrelated vocals hid a shared phrase in a split clip\n", stderr);
        return 1;
    }
    if (!testSplitVocalAlignmentRecoversSharedPhrase(true)) {
        std::fputs("FAIL: split clip fallback did not preserve existing unmatched stretch\n", stderr);
        return 1;
    }
    if (!testSplitVocalAlignmentAcrossPhraseWindowBoundary()) {
        std::fputs("FAIL: fallback missed a shared phrase crossing a window boundary\n", stderr);
        return 1;
    }
    if (!testSplitVocalAlignmentRecoversTailPhrase()) {
        std::fputs("FAIL: fallback did not retry the final half-window\n", stderr);
        return 1;
    }
    if (!testSplitVocalAlignmentPrefersMatchedSyllable()) {
        std::fputs("FAIL: conflicting fallback landmark pinned a matched syllable\n", stderr);
        return 1;
    }
    if (!testStereoRenderCache()) {
        std::fputs("FAIL: canonical and prepared render cache preserve stereo planes\n", stderr);
        return 1;
    }
    if (!testClearRejectsOldTimeStretchBuild()) {
        std::fputs("FAIL: clear rejects an old TimeStretchCache build\n", stderr);
        return 1;
    }
    if (!testConcurrentTimeStretchPublicationAndClear()) {
        std::fputs("FAIL: concurrent time-stretch reads survive publication and clear\n", stderr);
        return 1;
    }
    if (!testTrimmedStereoTimeStretchRead()) {
        std::fputs("FAIL: time-stretch reads preserve cropped stereo planes\n", stderr);
        return 1;
    }
    if (!testAnchorPlacementAndStereoPitch()) {
        std::fputs("Time stretch failed anchor, stereo or pitch preservation\n", stderr);
        return 1;
    }
    if (!testShortSpansKeepExactAnchors()) {
        std::fputs("Short time-stretch spans lost their exact anchors\n", stderr);
        return 1;
    }
    if (!testUnvoicedShortCompressionKeepsMiddleTransient()) {
        std::fputs("Short unvoiced compression lost the middle transient\n", stderr);
        return 1;
    }
    if (!testShortSpanPreservesPitch()) {
        std::fputs("Short time-stretch span changed pitch or added a discontinuity\n", stderr);
        return 1;
    }
    if (!testContourTailSplice()) {
        std::fputs("Contour tail selection did not honor contour, anchors or untouched spans\n", stderr);
        return 1;
    }
    if (!testTransposedContourTailSplice()) {
        std::fputs("Contour tail selection mixed raw and transposed pitch at a correction boundary\n", stderr);
        return 1;
    }
    if (!testStretchedSpansStayContinuous()) {
        std::fputs("Time stretch added a click or dropout at a span edge\n", stderr);
        return 1;
    }
    if (!testReferenceAlignment()) {
        std::fputs("Reference timing failed placement, strength, or preservation\n", stderr);
        return 1;
    }
    if (!testBlockedAttackDoesNotDiscardSafeEdits()) {
        std::fputs("A blocked attack discarded independent safe timing edits\n", stderr);
        return 1;
    }
    if (!testBlockedAttackKeepsSafeNeighbor()) {
        std::fputs("A blocked attack discarded a safe neighboring timing move\n", stderr);
        return 1;
    }
    if (!testProtectedSiblingDoesNotDiscardIndependentMove()) {
        std::fputs("A move affecting a pooled sibling discarded an independent timing move\n", stderr);
        return 1;
    }
    if (!testUnpoolHintRequiresSafeUnpooledMoves()) {
        std::fputs("Timing alignment suggested unpooling even though an independent clip cannot align\n", stderr);
        return 1;
    }
    if (!testPooledSplitsCanAlignIndependently() || !testSameTimeMapCanStillChangeStretchedSiblingAudio()) {
        std::fputs("Pooled timing edits failed to preserve sibling splits\n", stderr);
        return 1;
    }
    if (!testRestoreOriginalClipTiming()) {
        std::fputs("Restoring clip timing failed or affected audio outside the clip\n", stderr);
        return 1;
    }
    if (!testDetectAttacksAcrossPitch()) {
        std::fputs("Timing onset detection did not find synthetic attacks\n", stderr);
        return 1;
    }
    if (!testLoudAudioOutsideOverlapDoesNotHideAttacks()) {
        std::fputs("Loud audio outside the overlap hid matching timing attacks\n", stderr);
        return 1;
    }
    if (!testTimingRejectionReportsStageAndCounts()) {
        std::fputs("Timing alignment did not report the rejection stage and counts\n", stderr);
        return 1;
    }
    if (!testLastFramesOfOverlapCanProvideTheThirdMatch()) {
        std::fputs("Timing alignment missed an attack in the last frames of the overlap\n", stderr);
        return 1;
    }
    if (!testIsolatedAttackStaysPut()) {
        std::fputs("Reference timing did not align a seeded grid while protecting isolated and manual anchors\n", stderr);
        return 1;
    }
    if (!testPeriodicAttacksDoNotSlipByASyllable()) {
        std::fputs("Reference timing incorrectly paired periodic attacks with the next syllable\n", stderr);
        return 1;
    }
    if (!testDenseAttacksPreferClearlyCloserSyllables()) {
        std::fputs("Reference timing rejected clearly closer attacks in a dense phrase\n", stderr);
        return 1;
    }
    if (!testExtraLeadingAttackDoesNotHidePhaseAmbiguity()) {
        std::fputs("An extra leading attack hid a competing timing phase\n", stderr);
        return 1;
    }
    if (!testBlockedAnchorDoesNotDriftAway()) {
        std::fputs("Reference timing moved an unanchored attack away from its guide\n", stderr);
        return 1;
    }
    return 0;
}
