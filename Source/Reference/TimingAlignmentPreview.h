#pragma once

#include "TimingAlignment.h"

#include <juce_gui_basics/juce_gui_basics.h>
#include <array>
#include <functional>
#include <optional>

namespace OpenTune {

struct TimingPreviewRow
{
    juce::String label;
    std::array<TimingAlignment, 10> probes;
    std::function<TimingAlignment(double)> plan;
};

struct TimingPreviewChoice
{
    int strengthPercent;
    std::shared_ptr<const TimeGridSnapshot> grid;
};

class TimingAlignmentPreview
{
public:
    using Completion = std::function<void(std::vector<TimingPreviewChoice>)>;

    TimingAlignmentPreview(juce::Component&, const juce::String& title, const juce::String& detail,
                           std::vector<TimingPreviewRow>, std::optional<int> lastStrength);
    ~TimingAlignmentPreview();
    void show(Completion);

private:
    std::unique_ptr<juce::Component> rows_;
    std::unique_ptr<juce::AlertWindow> window_;

    JUCE_DECLARE_WEAK_REFERENCEABLE(TimingAlignmentPreview)
};

} // namespace OpenTune
