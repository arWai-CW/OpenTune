#pragma once

#include "Content/ContentKey.h"
#include "Utils/ContentTimelineProjection.h"
#include "Utils/TimeCoordinate.h"
#include "Utils/TimeGrid.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <tuple>

namespace OpenTune::ReferenceLeadIsolation {

using CacheKey = std::tuple<ContentKey, int, int>;

struct UsedRange
{
    int start{0};
    int length{0};
    double pitchOriginSeconds{0.0};
    bool coversOriginalAnalysis{false};

    CacheKey cacheKey(ContentKey content) const { return {content, start, length}; }
};

inline std::optional<UsedRange> resolveUsedRange(
    const ContentTimelineProjection& projection, const TimeGridSnapshot& grid,
    double sourceStart, double sourceEnd, double sampleRate, int64_t firstSample, int availableSamples)
{
    const auto contentEnd = projection.contentStartSeconds + projection.contentDurationSeconds;
    if (!projection.isValid() || !std::isfinite(projection.contentStartSeconds)
        || !std::isfinite(contentEnd) || !(sampleRate > 0.0 && std::isfinite(sampleRate))
        || !(std::isfinite(sourceStart) && std::isfinite(sourceEnd) && sourceEnd > sourceStart))
        return {};

    const auto sample = [&](double seconds) {
        return TimeCoordinate::secondsToSamplesNearest(seconds, sampleRate) - firstSample;
    };
    const auto clipStart = sourceStart + grid.tauInverse(projection.contentStartSeconds);
    const auto clipEnd = sourceStart + grid.tauInverse(contentEnd);
    const auto start = std::max<int64_t>(0, sample(std::max(clipStart, sourceStart)));
    const auto end = std::min<int64_t>(availableSamples, sample(std::min(clipEnd, sourceEnd)));
    if (end <= start)
        return {};

    return UsedRange{static_cast<int>(start), static_cast<int>(end - start),
        TimeCoordinate::samplesToSeconds(firstSample + start, sampleRate) - sourceStart,
        start == sample(sourceStart) && end == std::min<int64_t>(availableSamples, sample(sourceEnd))};
}

} // namespace OpenTune::ReferenceLeadIsolation
