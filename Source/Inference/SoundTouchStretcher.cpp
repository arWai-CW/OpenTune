#include "SoundTouchStretcher.h"
#include "Reference/ContourTailSplice.h"
#include "Reference/ShortSpanStretch.h"
#include "Reference/TimeSpanVoicing.h"

#include <SoundTouch.h>
#include <algorithm>
#include <cmath>
#include <vector>
#include "../Utils/TimeCoordinate.h"

namespace OpenTune {

namespace {

constexpr int kPositionChannels = 1;
constexpr double kPositionScale = 1.0e-9;

} // namespace

// An extra, near-silent channel carries a ramp of the input sample index
// through WSOLA, so each output sample knows which input it came from.
SoundTouchStretcher::SoundTouchStretcher(double sampleRate, int channels)
    : impl_(std::make_unique<soundtouch::SoundTouch>()), sampleRate_(sampleRate), channels_(channels)
{
    impl_->setSampleRate(static_cast<unsigned int>(sampleRate));
    impl_->setChannels(static_cast<unsigned int>(channels + kPositionChannels));
    impl_->setRate(1.0);
    impl_->setPitch(1.0);
    // Rate stays 1, so the anti-alias filter would only blur WSOLA's output
    // away from the exact source it is spliced with.
    impl_->setSetting(SETTING_USE_AA_FILTER, 0);
    impl_->setSetting(SETTING_USE_QUICKSEEK, 0);
    impl_->setSetting(SETTING_SEQUENCE_MS, 40);
    impl_->setSetting(SETTING_SEEKWINDOW_MS, 25);
    impl_->setSetting(SETTING_OVERLAP_MS, 8);
}

SoundTouchStretcher::~SoundTouchStretcher() = default;

juce::AudioBuffer<float> SoundTouchStretcher::stretch(const juce::AudioBuffer<float>& input,
                                                    const TimeGridSnapshot& grid, const PitchCurveSnapshot* pitch,
                                                    float originalPitchRatio)
{
    if (grid.empty() || input.getNumChannels() != channels_ || input.getNumSamples() <= 0)
        return {};

    const auto toSample = [this](double seconds) {
        return static_cast<int>(TimeCoordinate::secondsToSamplesNearest(seconds, sampleRate_));
    };
    const int inputFrames = input.getNumSamples();
    // Mirror the clip at its edges so WSOLA never mixes in flushed silence.
    const auto inputSample = [&](int ch, int index) {
        if (index >= 0 && index < inputFrames)
            return input.getSample(ch, index);
        if (inputFrames == 1)
            return input.getSample(ch, 0);
        const int period = 2 * (inputFrames - 1);
        index %= period;
        if (index < 0)
            index += period;
        return input.getSample(ch, index < inputFrames ? index : period - index);
    };

    const auto& handles = grid.handles();
    const int firstOutput = toSample(handles.front().output_seconds);
    juce::AudioBuffer<float> output(channels_, toSample(handles.back().output_seconds) - firstOutput);
    output.clear();

    const int streamChannels = channels_ + kPositionChannels;
    const int preroll = toSample(0.06);
    const int postroll = toSample(0.12);
    const int fade = std::max(16, toSample(0.008));
    const int spliceSearch = toSample(0.05);
    const int tailSearch = toSample(0.15);
    constexpr int blockSize = 4096;
    std::vector<float> interleaved(static_cast<size_t>(blockSize) * streamChannels);
    std::vector<float> stretched;
    std::vector<double> position;

    // Each span starts and ends on its exact source samples, joined to WSOLA
    // through short runs of unstretched source whose position is known, so
    // every crossfade mixes matching waveforms.
    const auto crossfade = [&](int outputStart, int begin, int length,
                               const auto& from, const auto& to) {
        for (int ch = 0; ch < channels_; ++ch) {
            auto* out = output.getWritePointer(ch, outputStart);
            for (int n = 0; n < length; ++n) {
                const float mix = static_cast<float>(n + 1) / static_cast<float>(length + 1);
                const float a = from(ch, begin + n);
                out[begin + n] = a + mix * (to(ch, begin + n) - a);
            }
        }
    };

    for (size_t i = 1; i < handles.size(); ++i) {
        const int sourceStart = std::clamp(toSample(handles[i - 1].source_seconds), 0, inputFrames);
        const int sourceEnd = std::clamp(toSample(handles[i].source_seconds), sourceStart, inputFrames);
        const int outputStart = toSample(handles[i - 1].output_seconds) - firstOutput;
        const int outputFrames = toSample(handles[i].output_seconds) - firstOutput - outputStart;
        const int sourceFrames = sourceEnd - sourceStart;

        if (sourceFrames == 0 || outputFrames == 0)
            continue;

        if (sourceFrames == outputFrames) {
            for (int ch = 0; ch < channels_; ++ch)
                output.copyFrom(ch, outputStart, input, ch, sourceStart, sourceFrames);
            continue;
        }

        const auto sourceRun = [&](int origin) {
            return [&, origin](int ch, int n) { return inputSample(ch, origin + n); };
        };

        if (outputFrames < 4 * fade) {
            const auto write = [&](int ch, int n, float sample) { output.setSample(ch, outputStart + n, sample); };
            if (sourceFrames > outputFrames && pitch != nullptr && !pitch->getOriginalF0().empty()
                && !timeSpanHasVoicedFrames(*pitch, handles[i - 1].source_seconds, handles[i].source_seconds))
                resampleUnvoicedSpan(channels_, sourceStart, sourceEnd, outputFrames, inputSample, write);
            else
                stretchShortSpan(channels_, sourceStart, sourceEnd, outputFrames, fade, inputSample, write);
            continue;
        }

        // Stretch the span with real audio on both sides of it, so WSOLA never
        // mixes in flushed silence.
        const int feedStart = sourceStart - preroll;
        const int feedFrames = preroll + sourceFrames + postroll;
        int available = 0;
        int head = 0;
        int offset = 0;
        double tempo = static_cast<double>(sourceFrames) / outputFrames;
        // True where WSOLA plays source unspliced from n for `fade` samples.
        const auto unspliced = [&](int n) {
            return n >= 0 && n + fade < available
                && std::abs(position[static_cast<size_t>(n + fade)]
                            - position[static_cast<size_t>(n)] - fade) < 0.5;
        };
        // The tail splice absorbs small drift from the requested tempo; rerun
        // once with a corrected tempo only when WSOLA ends far from the anchor.
        for (int pass = 0; pass < 2; ++pass) {
            impl_->clear();
            impl_->setTempo(tempo);
            stretched.clear();
            const auto receive = [&] {
                const size_t frames = stretched.size() / static_cast<size_t>(streamChannels);
                const unsigned int ready = impl_->numSamples();
                if (ready == 0)
                    return;
                stretched.resize((frames + ready) * static_cast<size_t>(streamChannels));
                impl_->receiveSamples(stretched.data() + frames * streamChannels, ready);
            };

            for (int fed = 0; fed < feedFrames;) {
                const int count = std::min(blockSize, feedFrames - fed);
                for (int n = 0; n < count; ++n) {
                    auto* frame = interleaved.data() + static_cast<size_t>(n) * streamChannels;
                    for (int ch = 0; ch < channels_; ++ch)
                        frame[ch] = inputSample(ch, feedStart + fed + n);
                    frame[channels_] = static_cast<float>(kPositionScale * (fed + n));
                }
                impl_->putSamples(interleaved.data(), static_cast<unsigned int>(count));
                receive();
                fed += count;
            }
            impl_->flush();
            receive();

            available = static_cast<int>(stretched.size() / static_cast<size_t>(streamChannels));
            position.resize(static_cast<size_t>(available));
            for (int n = 0; n < available; ++n)
                position[static_cast<size_t>(n)] = feedStart
                    + stretched[static_cast<size_t>(n) * streamChannels + static_cast<size_t>(channels_)]
                        / kPositionScale;

            // Head: source run from the start anchor, joined where WSOLA plays the same samples.
            head = 0;
            offset = 0;
            {
                double bestHead = 1.0e18;
                for (int n = 0; n < available; ++n) {
                    const double ahead = position[static_cast<size_t>(n)] - sourceStart;
                    const int candidate = static_cast<int>(std::lround(ahead));
                    if (candidate <= fade || candidate > spliceSearch || candidate >= outputFrames / 2
                        || n - candidate < 0 || ahead >= bestHead || !unspliced(n - fade))
                        continue;
                    bestHead = ahead;
                    head = candidate;
                    offset = n - candidate;
                }
                if (bestHead == 1.0e18) {
                    // No unspliced match: still start on the exact anchor and
                    // fade into WSOLA where it reaches the same source time.
                    head = fade + 1;
                    int reach = 0;
                    while (reach < available && position[static_cast<size_t>(reach)] < sourceStart + head)
                        ++reach;
                    offset = std::max(0, reach - head);
                }
            }
            if (offset + outputFrames >= available)
                break;
            const double reached = position[static_cast<size_t>(offset + outputFrames)] - sourceStart;
            if (reached <= 0.0 || std::abs(reached - sourceFrames) < toSample(0.02))
                break;
            tempo *= sourceFrames / reached;
        }
        const auto wsola = [&](int ch, int n) {
            const int index = offset + n;
            return index < available
                ? stretched[static_cast<size_t>(index) * streamChannels + static_cast<size_t>(ch)]
                : 0.0f;
        };

        // Tail: leave WSOLA for the source run it is playing, then return that
        // run to exact source timing where the two match best.
        int tail = outputFrames - fade - 1;
        int tailLag = 0;
        int reset = outputFrames;
        const int tailFirst = std::max(head, std::max(outputFrames / 2, outputFrames - tailSearch));
        const int tailOrigin = sourceEnd - outputFrames;
        const ContourTailSplice contour(pitch, sampleRate_, originalPitchRatio);
        const auto selectTail = [&](bool preferContour, double referenceEnergy) {
            double bestError = -1.0;
            int lastLag = 0;
            bool haveLast = false;
            for (int q = outputFrames - fade - 1; q >= tailFirst; --q) {
                if (!unspliced(offset + q))
                    continue;
                const int lagHere = static_cast<int>(std::lround(position[static_cast<size_t>(offset + q)]))
                    + outputFrames - q - sourceEnd;
                if (haveLast && lagHere == lastLag)
                    continue;
                haveLast = true;
                lastLag = lagHere;
                if (lagHere == 0) {
                    tail = q;
                    tailLag = 0;
                    reset = outputFrames;
                    bestError = 0.0;
                    break;
                }
                // Prefer short jumps: a long lag drops or repeats audible material.
                const double jumpWeight = 1.0 + std::abs(lagHere) / static_cast<double>(toSample(0.02));
                if (preferContour) {
                    double error = 0.0;
                    for (int ch = 0; ch < channels_; ++ch)
                        for (int n = q; n < q + fade; ++n) {
                            const double d = wsola(ch, n) - inputSample(ch, tailOrigin + n);
                            error += d * d * jumpWeight;
                        }
                    error += referenceEnergy * contour.penalty(tailOrigin + q, tailOrigin + q + fade, lagHere);
                    if (bestError < 0.0 || error < bestError) {
                        bestError = error;
                        tail = q;
                        tailLag = 0;
                        reset = outputFrames;
                    }
                }
                const bool inside = tailOrigin + q + std::min(0, lagHere) >= 0
                    && sourceEnd + std::max(0, lagHere) <= inputFrames;
                for (int k = q + fade; k + fade < outputFrames; k += 2) {
                    double error = 0.0;
                    for (int ch = 0; ch < channels_ && (bestError < 0.0 || error < bestError); ++ch) {
                        if (inside) {
                            const float* exact = input.getReadPointer(ch, tailOrigin + k);
                            const float* shifted = exact + lagHere;
                            float sum = 0.0f;
                            for (int n = 0; n < fade; ++n) {
                                const float d = shifted[n] - exact[n];
                                sum += d * d;
                            }
                            error += sum * jumpWeight;
                            continue;
                        }
                        for (int n = 0; n < fade; ++n) {
                            const int at = tailOrigin + k + n;
                            const double d = inputSample(ch, at + lagHere) - inputSample(ch, at);
                            error += d * d * jumpWeight;
                        }
                    }
                    if (preferContour && (bestError < 0.0 || error < bestError))
                        error += referenceEnergy * contour.penalty(tailOrigin + q, tailOrigin + k + fade, lagHere);
                    if (bestError < 0.0 || error < bestError) {
                        bestError = error;
                        tail = q;
                        tailLag = lagHere;
                        reset = k;
                    }
                }
            }
        };
        selectTail(false, 0.0);
        if (contour.shiftsMarkerContour(sourceEnd, tailOrigin + tail, tailOrigin + reset, fade, tailLag)) {
            double referenceEnergy = 0.0;
            for (int ch = 0; ch < channels_; ++ch)
                for (int n = 1; n <= fade; ++n) {
                    const double sample = inputSample(ch, sourceEnd - n);
                    referenceEnergy += sample * sample;
                }
            selectTail(true, referenceEnergy);
        }
        for (int ch = 0; ch < channels_; ++ch) {
            auto* out = output.getWritePointer(ch, outputStart);
            for (int n = 0; n < outputFrames; ++n)
                out[n] = n < head ? inputSample(ch, sourceStart + n)
                    : n < tail ? wsola(ch, n)
                    : n < reset ? inputSample(ch, tailOrigin + tailLag + n)
                    : input.getSample(ch, tailOrigin + n);
        }
        if (head >= fade)
            crossfade(outputStart, head - fade, fade, sourceRun(sourceStart), wsola);
        crossfade(outputStart, tail, std::min(fade, outputFrames - tail), wsola,
                  sourceRun(tailOrigin + tailLag));
        if (reset < outputFrames)
            crossfade(outputStart, reset, fade, sourceRun(tailOrigin + tailLag), sourceRun(tailOrigin));
    }

    return output;
}

} // namespace OpenTune
