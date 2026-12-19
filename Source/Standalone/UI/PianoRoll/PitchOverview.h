#pragma once

#include <algorithm>
#include <functional>
#include "UI/UIColors.h"

namespace OpenTune {

class PitchOverview final : public juce::Component {
public:
    PitchOverview()
    {
        setAccessible(false);
        setMouseClickGrabsKeyboardFocus(false);
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
    }

    void setView(float totalHeight, float visibleHeight, float scrollOffset)
    {
        totalHeight_ = totalHeight;
        visibleHeight_ = std::clamp(visibleHeight, 0.0f, totalHeight);
        scrollOffset_ = std::clamp(scrollOffset, 0.0f, totalHeight_ - visibleHeight_);
    }

    float scrollOffset() const noexcept { return scrollOffset_; }

    juce::Rectangle<float> track() const { return getLocalBounds().toFloat().reduced(4.0f, 5.0f); }

    juce::Rectangle<float> viewport() const
    {
        const auto bounds = track();
        const float scale = bounds.getHeight() / totalHeight_;
        return {bounds.getX(), bounds.getY() + scrollOffset_ * scale,
                bounds.getWidth(), visibleHeight_ * scale};
    }

    void draw(juce::Graphics& g, const juce::Path& pitchMarks) const
    {
        const auto panel = getLocalBounds().toFloat().reduced(0.5f);
        const float radius = juce::jmin(8.0f, UIColors::currentThemeStyle().controlRadius);
        g.setColour(UIColors::darkControlFace.withAlpha(0.90f));
        g.fillRoundedRectangle(panel, radius);
        g.setColour(UIColors::noteBlock.withAlpha(0.85f));
        g.strokePath(pitchMarks, juce::PathStrokeType(1.5f));
        const auto view = viewport();
        if (!view.isEmpty()) {
            const float corner = juce::jmin(4.0f, radius);
            g.setColour(juce::Colour(0xff2a2a2a).withAlpha(0.55f));
            g.fillRoundedRectangle(view, corner);
            g.setColour(juce::Colour(0xff888888).withAlpha(0.60f));
            g.drawRoundedRectangle(view, corner, 1.0f);
        }
        UIColors::drawPanelFrame(g, panel, radius);
    }

    std::function<void(float)> onNavigate;
    std::function<void()> onFit;

private:
    void mouseDown(const juce::MouseEvent& e) override
    {
        if (!e.mods.isLeftButtonDown() || track().isEmpty())
            return;
        const auto view = viewport();
        grabOffset_ = e.position.y >= view.getY() && e.position.y < view.getBottom()
            ? e.position.y - view.getY() : view.getHeight() * 0.5f;
        navigate(e.position.y);
    }

    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (e.mods.isLeftButtonDown())
            navigate(e.position.y);
    }

    void mouseDoubleClick(const juce::MouseEvent& e) override
    {
        if (e.mods.isLeftButtonDown() && onFit)
            onFit();
    }

    void navigate(float y)
    {
        const auto bounds = track();
        if (bounds.isEmpty() || !onNavigate)
            return;
        const float offset = (y - bounds.getY() - grabOffset_) / bounds.getHeight() * totalHeight_;
        onNavigate(std::clamp(offset, 0.0f, totalHeight_ - visibleHeight_));
    }

    float totalHeight_ = 1.0f;
    float visibleHeight_ = 1.0f;
    float scrollOffset_ = 0.0f;
    float grabOffset_ = 0.0f;
};

} // namespace OpenTune
