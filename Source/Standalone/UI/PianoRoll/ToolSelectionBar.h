#pragma once

#include "../ToolIds.h"
#include "Utils/KeyShortcutConfig.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace OpenTune {

struct ToolMenuEntry {
    ToolId tool;
    juce::String name;
    KeyShortcutConfig::ShortcutId shortcut;
};

class ToolSelectionBar : public juce::Component {
public:
    struct ToolState {
        bool openDyne;
        ToolId current;
        ToolId rememberedPitch;
        std::optional<ToolId> rememberedDraw;
    };

    struct ResetMenuEntry {
        juce::String label;
        std::function<void()> action;
    };

    struct Callbacks {
        std::function<ToolState()> readToolState;
        std::function<juce::String(const ToolMenuEntry&)> shortcut;
        std::function<void(ToolId)> selectTool;
        std::function<void()> dismiss;
        std::function<std::vector<ResetMenuEntry>()> resetEntries;
    };

    static std::unique_ptr<ToolSelectionBar> create(juce::Component& owner,
                                                    const std::vector<ToolMenuEntry>& entries,
                                                    Callbacks callbacks);
    virtual void drag(juce::Point<int> ownerPosition, bool moved) = 0;
    virtual void release(juce::Point<int> ownerPosition, bool moved) = 0;
};

} // namespace OpenTune
