#include "Standalone/UI/PianoRoll/ToolSelectionBar.h"

#include "TestAssert.h"

namespace {

using namespace OpenTune;

class Fixture {
public:
    void open()
    {
        owner.setSize(500, 400);
        using Id = KeyShortcutConfig::ShortcutId;
        bar = ToolSelectionBar::create(owner, {
            {ToolId::Select, "Select", Id::Count},
            {ToolId::Pitch, "Pitch", Id::Count},
            {ToolId::PitchDrift, "Drift", Id::Count}
        }, {
            [this] { return ToolSelectionBar::ToolState{true, selected, ToolId::Pitch, std::nullopt}; },
            [](const ToolMenuEntry&) { return juce::String{}; },
            [this](ToolId tool) {
                bar.reset();
                selected = tool;
            },
            [this] { bar.reset(); },
            [this] {
                return std::vector<ToolSelectionBar::ResetMenuEntry>{{"Reset Pitch", [this] {
                    resetWhileOpen = bar != nullptr && owner.findChildWithID("pianoRollResetFlyout") != nullptr;
                    bar.reset();
                }}};
            }
        });
        bar->setTopLeftPosition(100, 100);
        owner.addAndMakeVisible(*bar);
        bar->toFront(false);
    }

    juce::Component owner;
    std::unique_ptr<ToolSelectionBar> bar;
    ToolId selected = ToolId::Select;
    bool resetWhileOpen = false;
};

void testReleaseCanDestroyBarAndGroupFlyout()
{
    Fixture f;
    f.open();
    auto* pitchGroup = f.bar->getChildComponent(1);
    if (!check(pitchGroup != nullptr, "palette exposes the pitch group"))
        return;
    const auto anchor = f.owner.getLocalPoint(pitchGroup, pitchGroup->getLocalBounds().getCentre());
    f.bar->drag(anchor, true);
    const auto flyout = [&] { return f.owner.findChildWithID("pianoRollToolGroupFlyout"); };
    for (int i = 0; i < 30 && flyout() == nullptr; ++i)
        juce::MessageManager::getInstance()->runDispatchLoopUntil(20);
    auto* group = flyout();
    if (!check(group != nullptr && group->getParentComponent() == &f.owner
                 && f.owner.getChildComponent(f.owner.getNumChildComponents() - 1) == group,
               "group flyout opens above the palette as a sibling"))
        return;
    auto* drift = group->getChildComponent(1);
    if (!check(drift != nullptr, "group flyout exposes the Drift item"))
        return;
    const auto point = f.owner.getLocalPoint(drift, drift->getLocalBounds().getCentre());
    f.bar->drag(point, true);
    f.bar->release(point, true);
    check(f.selected == ToolId::PitchDrift && f.bar == nullptr && flyout() == nullptr,
          "release selects the hovered tool and safely destroys the palette and flyout");
}

void testResetRunsBeforePaletteDismissal()
{
    Fixture f;
    f.open();
    auto* reset = f.bar->getChildComponent(2);
    if (!check(dynamic_cast<juce::TextButton*>(reset) != nullptr, "palette exposes the reset button"))
        return;
    const auto anchor = f.owner.getLocalPoint(reset, reset->getLocalBounds().getCentre());
    f.bar->drag(anchor, true);
    const auto flyout = [&] { return f.owner.findChildWithID("pianoRollResetFlyout"); };
    auto* menu = flyout();
    if (!check(menu != nullptr && menu->getParentComponent() == &f.owner,
               "dragging over Reset opens the sibling flyout"))
        return;
    const auto point = menu->getBounds().getCentre();
    f.bar->drag(point, true);
    f.bar->release(point, true);
    check(f.resetWhileOpen && f.bar == nullptr && flyout() == nullptr,
          "reset runs while the palette is open and safely destroys both components");
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI juce;
    testReleaseCanDestroyBarAndGroupFlyout();
    testResetRunsBeforePaletteDismissal();
    if (failures == 0)
        std::puts("ToolSelectionBarTests: PASS");
    return failures == 0 ? 0 : 1;
}
