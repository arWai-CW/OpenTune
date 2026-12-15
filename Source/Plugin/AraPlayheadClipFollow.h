#pragma once

#include "UI/PianoRoll/PianoRollRenderer.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace OpenTune::PluginUI {

class AraPlayheadClipFollow
{
public:
    uint64_t update(const std::vector<TimelineContentPlacement>& placements,
                    double seconds, bool playing, bool interactionInProgress)
    {
        if (placements.empty()) {
            *this = {};
            return 0;
        }
        if (!std::isfinite(seconds))
            return 0;
        const bool justStopped = std::exchange(wasPlaying_, playing) && !playing;
        if (!justStopped && (interactionInProgress || previousSeconds_ == seconds))
            return 0;

        uint64_t region = 0;
        for (const auto& placement : placements) {
            if (placement.araRegionId == 0
                || seconds < placement.projection.timelineStartSeconds
                || seconds >= placement.projection.timelineEndSeconds())
                continue;
            if (region == 0)
                region = placement.araRegionId;
            if (placement.araRegionId == previousRegion_) {
                region = previousRegion_;
                break;
            }
        }

        // A manual selection holds until playback enters another clip or the stopped cursor is relocated.
        const bool shouldSwitch = !justStopped
            && (playing ? region != previousRegion_ : previousSeconds_.has_value());
        previousSeconds_ = seconds;
        previousRegion_ = region;
        return shouldSwitch && region != placements.front().araRegionId ? region : 0;
    }

private:
    std::optional<double> previousSeconds_;
    uint64_t previousRegion_ = 0;
    bool wasPlaying_ = false;
};

} // namespace OpenTune::PluginUI
