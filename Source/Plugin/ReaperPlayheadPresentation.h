#pragma once

#include "ReaperHostBridge.h"
#include "Utils/PlayHeadState.h"

namespace OpenTune {

class ReaperPlayheadPresentation
{
public:
    struct SongPosition
    {
        enum class Source { Paused, EditCursor };
        double seconds = 0.0;
        Source source = Source::EditCursor;
    };

    std::optional<SongPosition> stoppedPosition(const ReaperHostBridge::Transport& host) const noexcept
    {
        if (host.isRunning())
            return std::nullopt;
        if (host.isPaused()
            && (!pausedEditCursor_ || std::abs(host.editCursor - *pausedEditCursor_) <= 1.0e-6))
            return SongPosition{ host.playPosition, SongPosition::Source::Paused };
        return SongPosition{ host.editCursor, SongPosition::Source::EditCursor };
    }

    PlayHeadState::PresentedSnapshot resolve(PlayHeadState::PresentedSnapshot presented,
                                             const ReaperHostBridge::Transport& host) noexcept
    {
        if (host.isPaused() != pausedEditCursor_.has_value())
            pausedEditCursor_ = host.isPaused() ? std::optional<double>{host.editCursor} : std::nullopt;

        if (const auto stopped = stoppedPosition(host))
        {
            haltedEpoch_ = presented.transport.presentationEpoch;
            presented.followStoppedPosition = true;
            return withoutProjection(presented, stopped->seconds, false);
        }

        if (!presented.transport.isPlaying || haltedEpoch_ == presented.transport.presentationEpoch)
            return withoutProjection(presented, host.playPosition, true);

        haltedEpoch_.reset();
        return presented;
    }

private:
    static PlayHeadState::PresentedSnapshot withoutProjection(PlayHeadState::PresentedSnapshot presented,
                                                               double seconds, bool playing) noexcept
    {
        presented.positionSeconds = seconds;
        presented.blockStartSeconds = -1.0;
        presented.fromProjection = false;
        presented.transport.isPlaying = playing;
        presented.transport.canonicalSeconds = seconds;
        return presented;
    }

    std::optional<double> pausedEditCursor_;
    std::optional<uint64_t> haltedEpoch_;
};

} // namespace OpenTune
