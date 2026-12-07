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

inline std::optional<size_t> bestTimingGuide(const ContentTimelineProjection& target,
    const std::vector<ContentTimelineProjection>& guides, double maximumOverlap)
{
    std::optional<size_t> best;
    double bestLength = 0.0;
    for (size_t i = 0; i < guides.size(); ++i) {
        if (!guides[i].isValid())
            continue;
        const auto length = std::min(target.timelineEndSeconds(), guides[i].timelineEndSeconds())
            - std::max(target.timelineStartSeconds, guides[i].timelineStartSeconds);
        if (length >= minimumTimingOverlapSeconds && length <= maximumOverlap && length > bestLength) {
            best = i;
            bestLength = length;
        }
    }
    return best;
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
