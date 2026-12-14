#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <memory>

#include "UI/UIColors.h"
#include "Utils/ContentAnalysisState.h"
#include "Utils/LocalizationManager.h"

namespace OpenTune::PluginUI {

// 非模态横幅：当编辑器当前聚焦的 ARA 片段尚无可用音频分析时，
// 在 PianoRoll 顶部居中显示。除可选的 "Read Audio" 按钮外仅为展示用途；
// 该按钮复用编辑器常规 Read 流程，TransportBar 的录音/读取按钮仍是正式入口。
class AnalysisStateHintComponent : public juce::Component
{
public:
    AnalysisStateHintComponent()
    {
        // allowClicksOnThisComponent=false 使横幅背景不拦截点击，透传给下层 PianoRoll；
        // allowClicksOnChildComponents=true 让 Read 按钮可点。
        setInterceptsMouseClicks(false, true);
        setWantsKeyboardFocus(false);

        readButton_ = std::make_unique<juce::TextButton>();
        styleReadButton();
        readButton_->setTooltip(LOC(kTooltipRecord));
        readButton_->onClick = [this] {
            if (onReadAudio_)
                onReadAudio_();
        };
        addChildComponent(*readButton_);

        updateContent();
    }

    void setOnReadAudio(std::function<void()> callback)
    {
        onReadAudio_ = std::move(callback);
    }

    void setState(OriginalF0State state)
    {
        if (state_ == state)
            return;
        state_ = state;
        updateContent();
    }

    void refreshLocalizedText()
    {
        updateContent();
    }

    void lookAndFeelChanged() override
    {
        juce::Component::lookAndFeelChanged();
        styleReadButton();
        repaint();
    }

    void resized() override
    {
        juce::Component::resized();
        layoutButton();
    }

    void paint(juce::Graphics& g) override
    {
        if (state_ == OriginalF0State::Ready)
            return;

        const auto bounds = getLocalBounds().toFloat();
        g.setColour(UIColors::backgroundDark.withAlpha(0.92f));
        g.fillRoundedRectangle(bounds, 8.0f);
        g.setColour(UIColors::panelBorder.withAlpha(0.7f));
        g.drawRoundedRectangle(bounds.reduced(0.5f), 8.0f, 1.0f);

        auto textBounds = getLocalBounds().reduced(14, 0);
        if (readButton_ != nullptr && readButton_->isVisible())
            textBounds.removeFromRight(readButton_->getWidth() + 20);
        g.setColour(UIColors::textPrimary);
        g.setFont(UIColors::getUIFontExact(13.0f));
        g.drawFittedText(message_, textBounds, juce::Justification::centredLeft, 2);
    }

    // Accessibility: 读屏可按静态文本导航读到提示内容；隐藏时标记 ignored。
    // Read 按钮是普通 TextButton 子组件，自带无障碍支持。
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        class HintAccessibilityHandler final : public juce::AccessibilityHandler
        {
        public:
            explicit HintAccessibilityHandler(AnalysisStateHintComponent& owner)
                : juce::AccessibilityHandler(owner, juce::AccessibilityRole::staticText),
                  owner_(owner) {}

            juce::String getTitle() const override { return owner_.message_; }

            juce::AccessibleState getCurrentState() const override
            {
                auto state = juce::AccessibilityHandler::getCurrentState();
                return owner_.state_ == OriginalF0State::Ready ? state.withIgnored() : state;
            }

        private:
            AnalysisStateHintComponent& owner_;
        };

        return std::make_unique<HintAccessibilityHandler>(*this);
    }

private:
    void styleReadButton()
    {
        if (readButton_ == nullptr)
            return;
        readButton_->setColour(juce::TextButton::buttonColourId, UIColors::accent);
        readButton_->setColour(juce::TextButton::textColourOffId, UIColors::textPrimary);
        readButton_->setColour(juce::TextButton::textColourOnId, UIColors::textPrimary);
    }

    void updateContent()
    {
        switch (state_)
        {
            case OriginalF0State::NotRequested:
                message_ = LOC(kAnalysisHintNeedsRead);
                showReadButton_ = true;
                break;
            case OriginalF0State::Extracting:
                message_ = LOC(kAnalysisHintAnalyzing);
                showReadButton_ = false;
                break;
            case OriginalF0State::Failed:
                message_ = LOC(kAnalysisHintFailed);
                showReadButton_ = true;
                break;
            case OriginalF0State::Ready:
            default:
                message_.clear();
                showReadButton_ = false;
                break;
        }

        if (readButton_ != nullptr)
        {
            readButton_->setButtonText(LOC(kTooltipRecord));
            readButton_->setVisible(showReadButton_);
            layoutButton();
        }

        const bool visible = state_ != OriginalF0State::Ready;
        if (isVisible() != visible)
            setVisible(visible);
        repaint();
    }

    void layoutButton()
    {
        if (readButton_ == nullptr || getWidth() <= 0)
            return;

        const int buttonHeight = 26;
        const int textWidth = juce::roundToInt(
            UIColors::getUIFontExact(13.0f).getStringWidthFloat(readButton_->getButtonText()));
        const int buttonWidth = juce::jlimit(76, 160, textWidth + 28);
        readButton_->setBounds(getLocalBounds().getRight() - buttonWidth - 10,
                               (getHeight() - buttonHeight) / 2,
                               buttonWidth,
                               buttonHeight);
    }

    OriginalF0State state_{ OriginalF0State::Ready };
    juce::String message_;
    bool showReadButton_{ false };
    std::unique_ptr<juce::TextButton> readButton_;
    std::function<void()> onReadAudio_;
};

} // namespace OpenTune::PluginUI
