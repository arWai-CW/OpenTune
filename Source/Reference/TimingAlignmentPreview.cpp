#include "TimingAlignmentPreview.h"

#include "Utils/LocalizationManager.h"

#include <cmath>

namespace OpenTune {
namespace {
class TimingStrengthControl final : public juce::Component
{
    class Slider final : public juce::Slider
    {
    public:
        double snapValue(double attemptedValue, DragMode dragMode) override
        {
            if (dragMode == notDragging)
                return attemptedValue;
            if (attemptedValue >= 47.0 && attemptedValue <= 53.0)
                return 50.0;
            if (attemptedValue >= 97.0)
                return 100.0;
            return attemptedValue;
        }

        void focusGained(FocusChangeType cause) override
        {
            juce::Slider::focusGained(cause);
            if (cause == focusChangedByMouseClick)
                return;

            auto* control = getParentComponent();
            auto* parent = control;
            while (parent != nullptr
                   && dynamic_cast<juce::Viewport*>(parent) == nullptr)
                parent = parent->getParentComponent();

            auto* viewport = dynamic_cast<juce::Viewport*>(parent);
            auto* viewedComponent = viewport != nullptr ? viewport->getViewedComponent() : nullptr;
            if (viewport == nullptr || viewedComponent == nullptr)
                return;

            while (control != nullptr && control->getParentComponent() != viewedComponent)
                control = control->getParentComponent();
            if (control == nullptr)
                return;

            const auto bounds = control->getBounds();
            const auto visible = viewport->getViewArea();
            const int currentY = viewport->getViewPositionY();
            int targetY = currentY;
            if (bounds.getY() < currentY)
                targetY = bounds.getY();
            else if (bounds.getBottom() > currentY + visible.getHeight())
                targetY = bounds.getBottom() - visible.getHeight();
            if (targetY != currentY)
                viewport->setViewPosition(viewport->getViewPositionX(), targetY);
        }
    };

public:
    using PlanForStrength = std::function<TimingAlignment(double)>;

    TimingStrengthControl(const juce::String& clipName, int initialStrength,
                          TimingAlignment initialPlan, PlanForStrength planForStrength)
        : planForStrength_(std::move(planForStrength)), currentPlan_(std::move(initialPlan))
    {
        clipLabel_.setText(clipName, juce::dontSendNotification);
        clipLabel_.setFont(juce::Font(juce::FontOptions(14.0f, juce::Font::bold)));
        addAndMakeVisible(clipLabel_);

        slider_.setSliderStyle(juce::Slider::LinearHorizontal);
        slider_.setTextBoxStyle(juce::Slider::TextBoxRight, true, 54, 20);
        slider_.setRange(0, 100, 1);
        slider_.setScrollWheelEnabled(false);
        slider_.setTextValueSuffix("%");
        slider_.setTitle(clipName);
        slider_.setWantsKeyboardFocus(true);
        slider_.setDoubleClickReturnValue(true, initialStrength);
        slider_.onValueChange = [this] {
            const int strength = static_cast<int>(std::lround(slider_.getValue()));
            currentPlan_ = strength == 0 ? TimingAlignment{} : planForStrength_(strength / 100.0);
            updateReadout();
        };
        slider_.setValue(initialStrength, juce::dontSendNotification);
        addAndMakeVisible(slider_);

        gentleLabel_.setText(LOC(kTimingGentle), juce::dontSendNotification);
        gentleLabel_.setFont(juce::Font(juce::FontOptions(11.0f)));
        gentleLabel_.setJustificationType(juce::Justification::centred);
        addAndMakeVisible(gentleLabel_);

        tightLabel_.setText(LOC(kTimingTight), juce::dontSendNotification);
        tightLabel_.setFont(juce::Font(juce::FontOptions(11.0f)));
        tightLabel_.setJustificationType(juce::Justification::centredRight);
        addAndMakeVisible(tightLabel_);

        readout_.setJustificationType(juce::Justification::centredLeft);
        addAndMakeVisible(readout_);
        updateReadout();
        setSize(460, 76);
    }

    int strengthPercent() const
    {
        return static_cast<int>(std::lround(slider_.getValue()));
    }

    const TimingAlignment& plan() const { return currentPlan_; }

    void resized() override
    {
        clipLabel_.setBounds(0, 0, getWidth(), 18);
        slider_.setBounds(0, 18, getWidth(), 25);

        const int labelWidth = juce::jmin(160, getWidth() / 2);
        const int gentleX = juce::roundToInt(slider_.getPositionOfValue(50.0) * slider_.getWidth())
            - labelWidth / 2;
        const int tightX = juce::roundToInt(slider_.getPositionOfValue(100.0) * slider_.getWidth())
            - labelWidth;
        gentleLabel_.setBounds(juce::jlimit(0, getWidth() - labelWidth, gentleX),
                               43, labelWidth, 16);
        tightLabel_.setBounds(juce::jlimit(0, getWidth() - labelWidth, tightX),
                              43, labelWidth, 16);
        readout_.setBounds(0, 59, getWidth(), 16);
    }

private:
    void updateReadout()
    {
        const auto text = strengthPercent() == 0 ? LOC(kSkip)
            : !currentPlan_.grid ? LOC(kNoSafeTimingAtStrength)
            : Loc::format(LOC(kTimingAlignmentResult), juce::String(currentPlan_.movedAnchors),
                          juce::String(static_cast<int>(std::lround(currentPlan_.maxMoveSeconds * 1000))));
        readout_.setText(text, juce::dontSendNotification);
    }

    PlanForStrength planForStrength_;
    TimingAlignment currentPlan_;
    juce::Label clipLabel_, gentleLabel_, tightLabel_, readout_;
    Slider slider_;
};

class TimingStrengthRows final : public juce::Component
{
public:
    void addControl(std::unique_ptr<TimingStrengthControl> control)
    {
        addAndMakeVisible(control.get());
        controls_.push_back(std::move(control));
        resized();
    }

    int naturalHeight() const
    {
        constexpr int rowSpacing = 6;
        return controls_.empty() ? 0
            : static_cast<int>(controls_.size()) * 76
                + static_cast<int>(controls_.size() - 1) * rowSpacing;
    }

    size_t size() const { return controls_.size(); }

    TimingStrengthControl& control(size_t index) const { return *controls_[index]; }

    void resized() override
    {
        constexpr int rowSpacing = 6;
        int y = 0;
        for (auto& control : controls_) {
            control->setBounds(0, y, getWidth(), 76);
            y += 76 + rowSpacing;
        }
    }

private:
    std::vector<std::unique_ptr<TimingStrengthControl>> controls_;
};

class TimingStrengthPreview final : public juce::Component
{
public:
    TimingStrengthPreview()
    {
        viewport_.setScrollBarsShown(true, false);
        viewport_.setViewedComponent(&rows_, false);
        addAndMakeVisible(viewport_);
        setSize(460, 1);
    }

    void addControl(std::unique_ptr<TimingStrengthControl> control)
    {
        rows_.addControl(std::move(control));
        resized();
    }

    int naturalHeight() const { return rows_.naturalHeight(); }
    size_t size() const { return rows_.size(); }
    TimingStrengthControl& control(size_t index) const { return rows_.control(index); }

    void setVisibleHeight(int height)
    {
        setSize(460, height);
    }

    void resized() override
    {
        viewport_.setBounds(getLocalBounds());
        rows_.setSize(viewport_.getMaximumVisibleWidth(), rows_.naturalHeight());
    }

private:
    TimingStrengthRows rows_;
    juce::Viewport viewport_;
};

} // namespace

TimingAlignmentPreview::TimingAlignmentPreview(juce::Component& parent, const juce::String& title,
    const juce::String& detail, std::vector<TimingPreviewRow> options, std::optional<int> lastStrength)
    : rows_(std::make_unique<TimingStrengthPreview>()),
      window_(std::make_unique<juce::AlertWindow>(title, detail, juce::MessageBoxIconType::NoIcon, &parent))
{
    auto& rows = static_cast<TimingStrengthPreview&>(*rows_);
    for (auto& option : options) {
        int initialStrength = 0;
        TimingAlignment initialPlan;
        if (lastStrength) {
            initialPlan = option.plan(*lastStrength / 100.0);
            if (initialPlan.grid)
                initialStrength = *lastStrength;
        }
        if (!initialStrength) {
            constexpr std::array<int, 10> order{5, 10, 4, 6, 3, 7, 2, 8, 1, 9};
            for (const auto probe : order) {
                if (option.probes[static_cast<size_t>(probe - 1)].grid) {
                    initialStrength = probe * 10;
                    initialPlan = std::move(option.probes[static_cast<size_t>(probe - 1)]);
                    break;
                }
            }
        }
        rows.addControl(std::make_unique<TimingStrengthControl>(
            option.label, initialStrength, std::move(initialPlan), std::move(option.plan)));
    }
    window_->addButton(LOC_RAW("Apply"), 1, juce::KeyPress(juce::KeyPress::returnKey));
    window_->addButton(LOC(kCancel), 0, juce::KeyPress(juce::KeyPress::escapeKey));
    constexpr int dialogMargin = 16;
    const int availableHeight = parent.getHeight() - dialogMargin * 2;
    const int maxViewportHeight = juce::jmax(1, availableHeight - window_->getHeight() - 10);
    rows.setVisibleHeight(juce::jmin(rows.naturalHeight(), maxViewportHeight));
    window_->addCustomComponent(&rows);
    window_->setCentrePosition(parent.getWidth() / 2, parent.getHeight() / 2);
    parent.addChildComponent(*window_);
}

TimingAlignmentPreview::~TimingAlignmentPreview()
{
    masterReference.clear();
}

void TimingAlignmentPreview::show(Completion completion)
{
    const juce::WeakReference<TimingAlignmentPreview> safe(this);
    window_->enterModalState(true, juce::ModalCallbackFunction::create(
        [safe, completion = std::move(completion)](int choice) {
            if (safe == nullptr)
                return;
            std::vector<TimingPreviewChoice> choices;
            if (choice == 1) {
                const auto& rows = static_cast<const TimingStrengthPreview&>(*safe->rows_);
                for (size_t i = 0; i < rows.size(); ++i)
                    choices.push_back({rows.control(i).strengthPercent(), rows.control(i).plan().grid});
            }
            completion(std::move(choices));
        }));
}

} // namespace OpenTune
