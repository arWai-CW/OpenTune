#pragma once

#include "VocalCleanup.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <optional>

namespace OpenTune::VocalCleanup {

template <typename SourceAt, typename ReadDry>
void applyPlayback(const Regions& regions, double sampleRate,
                   juce::AudioBuffer<float>& destination, int start, int count,
                   SourceAt&& sourceAt, ReadDry&& readDry, EdgeFades edges = {})
{
    if (regions.empty() || count <= 0)
        return;
    const auto first = std::lower_bound(regions.begin(), regions.end(), sourceAt(0),
        [](const Region& r, double time) { return r.end <= time; });
    if (first == regions.end() || first->begin > sourceAt(count - 1))
        return;

    constexpr int chunkSize = 256;
    constexpr int maxPaddedSize = chunkSize + 2 * maxFilterRadius;
    const int channels = destination.getNumChannels();
    // Host buses are mono/stereo. The wider path is for offline buffers.
    float left[maxPaddedSize], right[maxPaddedSize];
    float* storage[] = {left, right};
    juce::AudioBuffer<float> padded;
    std::optional<LowPass> low;
    auto region = first;
    float depth = 1.0f - linearGain(region->gainDb);
    for (int offset = 0; offset < count && region != regions.end(); offset += chunkSize) {
        const int block = std::min(chunkSize, count - offset);
        const double firstTime = sourceAt(offset);
        const double lastTime = sourceAt(offset + block - 1);
        while (region != regions.end() && region->end <= firstTime) {
            ++region;
            if (region != regions.end())
                depth = 1.0f - linearGain(region->gainDb);
        }
        if (region == regions.end() || region->begin > lastTime)
            continue;
        for (auto r = region; r != regions.end() && r->begin <= lastTime; ++r) {
            if (r->kind != Kind::Sibilant || r->gainDb == 0.0f)
                continue;
            if (!low) {
                low = makeLowPass(sampleRate);
                const int paddedSize = chunkSize + 2 * low->radius;
                if (channels <= 2)
                    padded.setDataToReferTo(storage, channels, paddedSize);
                else
                    padded.setSize(channels, paddedSize);
            }
            padded.clear();
            readDry(offset - low->radius, block + 2 * low->radius, padded);
            break;
        }
        for (int i = 0; i < block; ++i) {
            const double time = sourceAt(offset + i);
            while (region != regions.end() && region->end <= time) {
                ++region;
                if (region != regions.end())
                    depth = 1.0f - linearGain(region->gainDb);
            }
            if (region == regions.end() || region->begin > time || depth == 0.0f)
                continue;
            const float attenuation = ramp(*region, time, {
                edges.fadeIn && region == regions.begin(),
                edges.fadeOut && region == regions.end() - 1}) * depth;
            for (int ch = 0; ch < channels; ++ch) {
                float* sample = destination.getWritePointer(ch, start + offset + i);
                if (region->kind == Kind::Breath)
                    *sample = applyBreath(*sample, attenuation);
                else
                    *sample += applySibilant(padded.getReadPointer(ch, i + low->radius), *low, attenuation)
                        - padded.getSample(ch, i + low->radius);
            }
        }
    }
}

} // namespace OpenTune::VocalCleanup
