#pragma once

#include <algorithm>
#include <cmath>
#include <limits>

namespace OpenTune {

inline constexpr double kSafeVoicedDragSpanSeconds = 0.034;

template <typename ReadSample, typename WriteSample>
void resampleUnvoicedSpan(int channels, int sourceStart, int sourceEnd, int frames,
                         ReadSample read, WriteSample write)
{
    const double step = frames > 1 ? static_cast<double>(sourceEnd - sourceStart - 1) / (frames - 1) : 0.0;
    for (int n = 0; n < frames; ++n) {
        const double at = sourceStart + n * step;
        const int index = static_cast<int>(at);
        const float fraction = static_cast<float>(at - index);
        for (int ch = 0; ch < channels; ++ch) {
            const float a = read(ch, index);
            write(ch, n, fraction > 0.0f && index + 1 < sourceEnd
                ? a + fraction * (read(ch, index + 1) - a) : a);
        }
    }
}

template <typename ReadSample, typename WriteSample>
void stretchShortSpan(int channels, int sourceStart, int sourceEnd, int frames,
                      int fade, ReadSample read, WriteSample write)
{
    const int tailStart = sourceEnd - frames;
    const int overlap = std::min(fade, std::max(0, (frames - 2) / 2));
    const int margin = (frames - overlap) / 4;
    int splice = (frames - overlap) / 2;
    double bestError = std::numeric_limits<double>::infinity();

    // Join two unit-rate runs where their waveforms match best. The runs can
    // borrow context outside the span, but its first and last samples stay pinned.
    double error = 0.0;
    const auto mismatch = [&](int n) {
        double sum = 0.0;
        for (int ch = 0; ch < channels; ++ch) {
            const double delta = read(ch, sourceStart + n) - read(ch, tailStart + n);
            sum += delta * delta;
        }
        return sum;
    };
    if (overlap > 0) {
        const int first = std::max(1, margin);
        const int last = std::min(frames - overlap - 1, frames - overlap - margin);
        for (int n = first; n < first + overlap; ++n)
            error += mismatch(n);
        for (int n = first; n <= last; ++n) {
            if (error < bestError || (error == bestError
                && std::abs(2 * n + overlap - frames) < std::abs(2 * splice + overlap - frames))) {
                bestError = error;
                splice = n;
            }
            if (n < last)
                error += mismatch(n + overlap) - mismatch(n);
        }
    }
    for (int n = 0; n < frames; ++n) {
        const float t = n < splice || n == 0 ? 0.0f : n >= splice + overlap ? 1.0f
            : static_cast<float>(n - splice + 1) / static_cast<float>(overlap + 1);
        const float mix = t * t * (3.0f - 2.0f * t);
        for (int ch = 0; ch < channels; ++ch) {
            if (mix == 0.0f)
                write(ch, n, read(ch, sourceStart + n));
            else if (mix == 1.0f)
                write(ch, n, read(ch, tailStart + n));
            else {
                const float a = read(ch, sourceStart + n);
                write(ch, n, a + mix * (read(ch, tailStart + n) - a));
            }
        }
    }
}

}
