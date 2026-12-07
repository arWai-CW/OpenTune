#pragma once

#include "TimingAlignment.h"

#include <algorithm>
#include <optional>

namespace juce { class Component; }

namespace OpenTune {

class OpenTuneAudioProcessor;
class TimingAlignmentPreview;

inline ContentTimelineProjection standaloneTimingProjection(const TimeGridSnapshot& grid,
                                                            double timelineStart, double sourceTrim,
                                                            double duration) noexcept
{
    return {timelineStart, duration, grid.tauForward(sourceTrim), duration};
}

template <typename Accept>
std::optional<size_t> firstMatchingTimingGuide(const ContentTimelineProjection& target,
    const std::vector<ContentTimelineProjection>& guides, double maximumOverlap, Accept accept)
{
    std::vector<std::pair<double, size_t>> ranked;
    for (size_t i = 0; i < guides.size(); ++i) {
        if (!guides[i].isValid())
            continue;
        const auto length = std::min(target.timelineEndSeconds(), guides[i].timelineEndSeconds())
            - std::max(target.timelineStartSeconds, guides[i].timelineStartSeconds);
        if (length >= minimumTimingOverlapSeconds && length <= maximumOverlap)
            ranked.emplace_back(length, i);
    }
    std::stable_sort(ranked.begin(), ranked.end(),
        [](const auto& left, const auto& right) { return left.first > right.first; });
    for (const auto& entry : ranked)
        if (accept(entry.second))
            return entry.second;
    return std::nullopt;
}

class StandaloneVocalAlignment
{
public:
    StandaloneVocalAlignment(OpenTuneAudioProcessor&, juce::Component&);
    ~StandaloneVocalAlignment();

    bool hasAudio(int track) const;
    void align(int targetTrack, int guideTrack);
    void restore(int targetTrack);

private:
    OpenTuneAudioProcessor& processor_;
    juce::Component& parent_;
    std::unique_ptr<juce::ThreadPool> worker_;
    std::unique_ptr<TimingAlignmentPreview> preview_;
    std::optional<int> lastStrength_;
    bool running_ = false;

    JUCE_DECLARE_WEAK_REFERENCEABLE(StandaloneVocalAlignment)
};

} // namespace OpenTune
