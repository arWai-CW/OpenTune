#pragma once

#include "Utils/PitchCurve.h"

namespace OpenTune {

class ContourTailSplice {
public:
    ContourTailSplice(const PitchCurveSnapshot* pitch, double sampleRate, float originalPitchRatio)
        : pitch_(pitch), sampleRate_(sampleRate), originalPitchRatio_(originalPitchRatio) {}

    bool shiftsMarkerContour(int anchor, int tail, int reset, int fade, int lag) const
    {
        if (lag == 0 || pitch_ == nullptr || pitch_->isEmpty())
            return false;
        constexpr int probes = 15;
        double cents = 0.0;
        for (int i = 0; i < probes; ++i) {
            const int at = anchor - static_cast<int>(std::lround((i + 1) * 0.001 * sampleRate_));
            if (at < tail || at >= reset + fade)
                continue;
            const double exact = logPitchAt(at);
            const double shifted = logPitchAt(at + lag);
            if (std::isfinite(exact) && std::isfinite(shifted)) {
                const double mix = std::min(1.0, (reset + fade - at) / static_cast<double>(fade + 1));
                cents += mix * 1200.0 * std::abs(shifted - exact);
            }
        }
        return cents / probes >= 40.0;
    }

    double penalty(int start, int end, int lag) const
    {
        const double duration = (end - start) / sampleRate_;
        const double timing = std::abs(lag / sampleRate_) / 0.020;
        double contour = 0.0;
        constexpr int probes = 3;
        for (int i = 0; i < probes; ++i) {
            const int at = start + (end - start) * (2 * i + 1) / (2 * probes);
            const double exact = logPitchAt(at);
            const double shifted = logPitchAt(at + lag);
            if (std::isfinite(exact) && std::isfinite(shifted))
                contour += std::abs(shifted - exact) / 0.1;
        }
        return duration / 0.030 * (timing + contour / probes);
    }

private:
    double logPitchAt(int at) const
    {
        if (pitch_ == nullptr || pitch_->isEmpty())
            return std::numeric_limits<double>::quiet_NaN();
        const auto timeline = F0Timeline::forCurve(*pitch_);
        const double pos = timeline.stepPositionAt(at / sampleRate_);
        if (!(pos >= 0.0 && pos < static_cast<double>(pitch_->size())))
            return std::numeric_limits<double>::quiet_NaN();
        const int frame = static_cast<int>(pos);
        const auto read = [&](int i) {
            double hz = 0.0;
            pitch_->forEachEffectiveF0Span(i, i + 1, originalPitchRatio_,
                [&](int, const float* values, int, float gain) { hz = values[0] * gain; });
            return hz > 0.0 && std::isfinite(hz)
                ? std::log2(hz) : std::numeric_limits<double>::quiet_NaN();
        };
        const double a = read(frame);
        if (pos == frame || static_cast<size_t>(frame + 1) == pitch_->size())
            return a;
        const double b = read(frame + 1);
        return a + (pos - frame) * (b - a);
    }

    const PitchCurveSnapshot* pitch_;
    double sampleRate_;
    float originalPitchRatio_;
};

}
