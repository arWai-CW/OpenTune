#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <optional>

namespace OpenTune {

class F0RunDurationEstimate {
public:
    double secondsFor(int frames) const noexcept
    {
        return frames * secondsPerFrame_.load(std::memory_order_relaxed);
    }

    void recordCompletedRun(int frames, double seconds) noexcept
    {
        if (frames > 0 && std::isfinite(seconds) && seconds > 0.0)
            secondsPerFrame_.store(seconds / frames, std::memory_order_relaxed);
    }

private:
    std::atomic<double> secondsPerFrame_{0.005};
};

struct F0AnalysisProgressSnapshot {
    int percent{0};
    std::optional<int> secondsLeft;
};

class F0AnalysisProgress {
public:
    using Clock = std::chrono::steady_clock;

    void setMilestone(int percent)
    {
        const std::lock_guard lock(mutex_);
        percent_ = std::max(percent_, std::clamp(percent, 0, 99));
    }

    void beginRun(double estimatedSeconds, Clock::time_point now = Clock::now())
    {
        const std::lock_guard lock(mutex_);
        percent_ = std::max(percent_, 60);
        runStart_ = now;
        estimatedSeconds_ = estimatedSeconds;
    }

    void finishRun()
    {
        const std::lock_guard lock(mutex_);
        percent_ = std::max(percent_, 98);
        runStart_.reset();
    }

    F0AnalysisProgressSnapshot read(Clock::time_point now = Clock::now()) const
    {
        const std::lock_guard lock(mutex_);
        if (!runStart_ || estimatedSeconds_ <= 0.0)
            return {percent_, {}};

        const double elapsed = std::max(0.0, std::chrono::duration<double>(now - *runStart_).count());
        const double ratio = elapsed / estimatedSeconds_;
        const double percent = ratio <= 1.0 ? 60.0 + 35.0 * ratio : 98.0 - 3.0 / ratio;
        F0AnalysisProgressSnapshot progress{std::max(percent_, static_cast<int>(percent)), {}};
        if (elapsed < estimatedSeconds_)
            progress.secondsLeft = static_cast<int>(std::ceil(std::min(
                estimatedSeconds_ - elapsed, static_cast<double>(std::numeric_limits<int>::max()))));
        return progress;
    }

private:
    mutable std::mutex mutex_;
    int percent_{0};
    std::optional<Clock::time_point> runStart_;
    double estimatedSeconds_{0.0};
};

} // namespace OpenTune
