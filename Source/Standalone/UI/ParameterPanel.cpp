#include "ParameterPanel.h"
#include "ToolbarIcons.h"
#include "UiAssets.h"
#include "../../Utils/PitchControlConfig.h"
#include "../../Utils/LocalizationManager.h"
#include "../../Utils/Note.h"
#include <cmath>
#include <algorithm>
#include <array>

namespace OpenTune {

namespace {

constexpr float kAuroraSidebarChromeIntensity = 0.42f;
constexpr float kAuroraSidebarCurveBlendStart = 0.26f;
constexpr float kAuroraSidebarCurveBlendEnd = 0.44f;
constexpr float kAuroraSidebarCoreStart = 0.42f;
constexpr float kAuroraSidebarCoreEnd = 0.86f;
constexpr float kAuroraSidebarBottomLiftEnd = 1.0f;
constexpr float kAuroraSidebarCurveOpacity = 0.70f;

float smoothStep(float start, float end, float position)
{
    const auto t = juce::jlimit(0.0f, 1.0f, (position - start) / (end - start));
    return t * t * (3.0f - 2.0f * t);
}

float fixedDitherNoise(int x, int y)
{
    auto phase = 0.06711056f * static_cast<float>(x) + 0.00583715f * static_cast<float>(y);
    phase -= std::floor(phase);
    phase *= 52.9829189f;
    return phase - std::floor(phase) - 0.5f;
}

juce::Image makeAuroraSidebarSurfaceCurve(int width, int height)
{
    const auto curveTop = juce::Colour(0xFF0D2A43);
    const auto curveBottom = juce::Colour(0xFF0A2139);
    const auto bottomLift = juce::Colour(0xFF0B2A46);
    juce::Image surface(juce::Image::ARGB, width, height, true);

    {
        juce::Image::BitmapData pixels(surface, juce::Image::BitmapData::writeOnly);

        for (int y = 0; y < height; ++y)
        {
            const auto position = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
            const auto curveBlend = smoothStep(kAuroraSidebarCurveBlendStart, kAuroraSidebarCurveBlendEnd, position);
            const auto coreBlend = smoothStep(kAuroraSidebarCoreStart, kAuroraSidebarCoreEnd, position);
            const auto bottomBlend = smoothStep(kAuroraSidebarCoreEnd, kAuroraSidebarBottomLiftEnd, position);
            const auto curveChannel = [coreBlend, bottomBlend](juce::uint8 top,
                                                                juce::uint8 bottom,
                                                                juce::uint8 lift)
            {
                const auto core = static_cast<float>(top) + (static_cast<float>(bottom) - top) * coreBlend;
                return core + (static_cast<float>(lift) - core) * bottomBlend;
            };
            const auto red = curveChannel(curveTop.getRed(), curveBottom.getRed(), bottomLift.getRed());
            const auto green = curveChannel(curveTop.getGreen(), curveBottom.getGreen(), bottomLift.getGreen());
            const auto blue = curveChannel(curveTop.getBlue(), curveBottom.getBlue(), bottomLift.getBlue());
            const auto alpha = static_cast<juce::uint8>(juce::roundToInt(255.0f * kAuroraSidebarCurveOpacity * curveBlend));

            for (int x = 0; x < width; ++x)
            {
                const auto dither = fixedDitherNoise(x, y);
                pixels.setPixelColour(x,
                                      y,
                                      juce::Colour(static_cast<juce::uint8>(juce::jlimit(0, 255, juce::roundToInt(red + dither))),
                                                   static_cast<juce::uint8>(juce::jlimit(0, 255, juce::roundToInt(green + dither))),
                                                   static_cast<juce::uint8>(juce::jlimit(0, 255, juce::roundToInt(blue + dither))),
                                                   alpha));
            }
        }
    }

    return surface;
}

juce::String buildAutoButtonTooltip(const ParameterPanel::AutoButtonPresentation& presentation)
{
    juce::String tooltip = presentation.tooltip;
    if (tooltip.isEmpty()) {
        tooltip = LOC_RAW("AUTO corrects pitch by snapping to nearby scale notes.");
    }

    return tooltip;
}

/** 分组工具按钮的右下角箭头命中区边长。 */
constexpr int kGroupArrowZoneSize = 14;
/** 长按触发子工具 flyout 的毫秒数。 */
constexpr int kGroupLongPressMs = 280;
/** hover 停留多久后展开 flyout（防抖，避免鼠标快速扫过时闪烁）。 */
constexpr int kGroupHoverOpenMs = 90;
/** 鼠标离开按钮 / flyout 后的宽限关闭时间（跨间隙移动时不立即收起）。 */
constexpr int kGroupHoverGraceMs = 160;
/** flyout 关闭后禁止 hover 重开的冷却期（避免点击外部关闭时立刻又弹出）。 */
constexpr int kGroupHoverCooldownMs = 350;
/** flyout 内图标按钮边长。 */
constexpr int kFlyoutItemSize = 34;
constexpr int kFlyoutItemGap = 3;
constexpr int kFlyoutPadding = 4;
/** flyout 与按钮之间的纵向间隙。 */
constexpr int kFlyoutVerticalGap = 2;
/** hover / Escape 轮询间隔。 */
constexpr int kFlyoutPollMs = 30;

/** 同一时刻仅允许一个分组 flyout 打开（跨实例互斥，同一时刻只有一只鼠标）。
 *  类型擦除为 juce::Component*：GroupToolButton / ToolGroupFlyout 均为私有嵌套类，
 *  类外（即使同一翻译单元）不能按名引用；使用点以 static_cast 还原。 */
juce::Component* currentlyOpenFlyout = nullptr;

/** 子工具的图标 / 本地化名称 / tooltip 元数据。 */
struct GroupToolMeta {
    juce::String localizedName;
    juce::String tooltip;
    juce::Path icon;
};

GroupToolMeta getGroupToolMeta(ToolId tool)
{
    switch (tool)
    {
        case ToolId::Pitch:
            return { LOC(kToolODPitch), LOC(kToolODPitch), ToolbarIcons::getPitchToolIcon() };
        case ToolId::PitchModulation:
            return { LOC(kToolODPitchModulation), LOC(kToolODPitchModulation), ToolbarIcons::getPitchModulationToolIcon() };
        case ToolId::PitchDrift:
            return { LOC(kToolODPitchDrift), LOC(kToolODPitchDrift), ToolbarIcons::getPitchDriftToolIcon() };
        case ToolId::PitchTransition:
            return { LOC_RAW("Pitch transition"), LOC_RAW("Pitch transition"), ToolbarIcons::getPitchTransitionToolIcon() };
        case ToolId::DrawNote:
            return { LOC(kTooltipDrawNote), LOC(kTooltipDrawNote), ToolbarIcons::getDrawNoteIcon() };
        case ToolId::LineAnchor:
            return { LOC(kTooltipLineAnchor), LOC(kTooltipLineAnchor), ToolbarIcons::getLineAnchorIcon() };
        case ToolId::HandDraw:
            return { LOC(kTooltipHandDraw), LOC(kTooltipHandDraw), ToolbarIcons::getHandDrawIcon() };
        case ToolId::Eraser:
            return { LOC(kEraser), LOC(kTooltipEraser), ToolbarIcons::getEraseIcon() };
        default:
            return {};
    }
}

/** OpenDyne Pitch 组成员（固定）。 */
std::vector<ToolId> pitchGroupMembers()
{
    return { ToolId::Pitch, ToolId::PitchModulation, ToolId::PitchDrift, ToolId::PitchTransition };
}

/** Draw 组成员随模式 / mix 开关变化。 */
std::vector<ToolId> drawGroupMembers(bool openDyne, bool mixEnabled)
{
    if (!openDyne)
        return { ToolId::DrawNote, ToolId::LineAnchor, ToolId::HandDraw, ToolId::Eraser };
    if (mixEnabled)
        return { ToolId::DrawNote, ToolId::LineAnchor, ToolId::HandDraw, ToolId::Eraser };
    return { ToolId::HandDraw, ToolId::Eraser };
}

} // namespace

ParameterPanel::ToolIconButton::ToolIconButton(int toolId, const juce::String& name, const juce::String& tooltip)
    : juce::Button(name), toolId_(toolId)
{
    setTooltip(tooltip);
    setClickingTogglesState(true);
}

void ParameterPanel::ToolIconButton::paintButton(juce::Graphics& g, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown)
{
    auto bounds = getLocalBounds().toFloat().reduced(2.0f);

    const auto themeId = UIColors::currentThemeId();

    if (themeId == ThemeId::Overdose)
    {
        const auto active = getToggleState() || shouldDrawButtonAsDown;
        const auto radius = UIColors::currentThemeStyle().controlRadius;

        // 阴影（增强立体感）
        juce::DropShadow softShadow;
        softShadow.colour = juce::Colour(Overdose::Colors::SoftShadow).withAlpha(active ? 0.25f : 0.18f);
        softShadow.radius = active ? 10 : 8;
        softShadow.offset = { 0, active ? 3 : 2 };
        juce::Path shape;
        shape.addRoundedRectangle(bounds, radius);
        softShadow.drawForPath(g, shape);

        // 主体渐变
        if (active)
        {
            // 激活：粉色玻璃渐变（参考图：饱满的玻璃质感粉色，更强渐变，极饱和）
            juce::ColourGradient fill(juce::Colour(0xFFFFFAFE),  // 顶部极亮粉
                                       bounds.getX(), bounds.getY(),
                                       juce::Colour(0xFFD80050),  // 底部深粉
                                       bounds.getX(), bounds.getBottom(),
                                       false);
            fill.addColour(0.05f, juce::Colour(0xFFFFD0F8));
            fill.addColour(0.35f, juce::Colour(0xFFFFA0E8));
            g.setGradientFill(fill);
            g.fillRoundedRectangle(bounds, radius);

            // 顶部玻璃高光（更强，覆盖上半部分，明显反光）
            auto highlightRect = bounds.reduced(1.0f).withHeight(bounds.getHeight() * 0.65f);
            juce::ColourGradient hl(juce::Colour(0xFFFFFFFF).withAlpha(0.90f),
                                     highlightRect.getX(), highlightRect.getY(),
                                     juce::Colours::transparentWhite,
                                     highlightRect.getX(), highlightRect.getBottom(), false);
            g.setGradientFill(hl);
            g.fillRoundedRectangle(highlightRect, radius - 1.0f);

            // 顶部镜面高光点（增强玻璃感，更大更亮）
            {
                juce::Graphics::ScopedSaveState clip(g);
                juce::Path clipPath;
                clipPath.addRoundedRectangle(bounds, radius);
                g.reduceClipRegion(clipPath);
                auto specular = juce::Rectangle<float>(bounds.getX() + bounds.getWidth() * 0.10f,
                                                       bounds.getY() + bounds.getHeight() * 0.04f,
                                                       bounds.getWidth() * 0.60f,
                                                       bounds.getHeight() * 0.28f);
                juce::ColourGradient spec(
                    juce::Colour(0xFFFFFFFF).withAlpha(0.98f),
                    specular.getTopLeft(),
                    juce::Colours::transparentWhite,
                    specular.getBottomRight(), false);
                g.setGradientFill(spec);
                g.fillEllipse(specular);
            }

            // 边框（深粉，更强）
            g.setColour(juce::Colour(0xFFE01080).withAlpha(0.70f));
            g.drawRoundedRectangle(bounds.reduced(0.5f), radius, 1.0f);
        }
        else
        {
            // 普通：玻璃质感（白→淡紫，更通透）
            juce::ColourGradient bg(juce::Colour(0xFFFFFCFF).withAlpha(0.92f),
                                     bounds.getX(), bounds.getY(),
                                     juce::Colour(0xFFF0E8F8).withAlpha(0.88f),
                                     bounds.getX(), bounds.getBottom(), false);
            g.setGradientFill(bg);
            g.fillRoundedRectangle(bounds, radius);

            // 顶部高光（更强）
            auto highlightRect = bounds.reduced(1.0f).withHeight(bounds.getHeight() * 0.45f);
            juce::ColourGradient hl(juce::Colour(0xFFFFFFFF).withAlpha(0.50f),
                                     highlightRect.getX(), highlightRect.getY(),
                                     juce::Colours::transparentWhite,
                                     highlightRect.getX(), highlightRect.getBottom(), false);
            g.setGradientFill(hl);
            g.fillRoundedRectangle(highlightRect, radius - 1.0f);

            // 边框（淡粉）
            if (shouldDrawButtonAsHighlighted)
            {
                g.setColour(juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.45f));
                g.drawRoundedRectangle(bounds.reduced(0.5f), radius, 1.0f);
            }
            else
            {
                g.setColour(juce::Colour(Overdose::Colors::PanelBorder).withAlpha(0.30f));
                g.drawRoundedRectangle(bounds.reduced(0.5f), radius, 0.8f);
            }
        }
    }
    else if (themeId == ThemeId::Aurora)
    {
        const auto active = getToggleState();
        UIColors::drawAuroraButtonChrome(g,
                                         bounds,
                                         UIColors::currentThemeStyle().controlRadius,
                                         shouldDrawButtonAsHighlighted,
                                         shouldDrawButtonAsDown,
                                         active,
                                         {},
                                         {},
                                         nullptr,
                                         kAuroraSidebarChromeIntensity);
    }
    else
    {
        auto base = getToggleState() ? UIColors::accent : UIColors::buttonNormal;
        getLookAndFeel().drawButtonBackground(g, *this, base, shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);
    }

    const auto active = themeId == ThemeId::Overdose && (getToggleState() || shouldDrawButtonAsDown);
    const bool isOverdose = (themeId == ThemeId::Overdose);

    if (textIcon_.isNotEmpty())
    {
        if (subTextIcon_.isNotEmpty())
        {
            auto textArea = getLocalBounds().toFloat();
            const float mainFontSize = 16.0f;
            const float subFontSize = 11.0f;

            auto mainArea = textArea.removeFromTop(textArea.getHeight() * 0.55f);
            g.setColour(active ? juce::Colours::white.withAlpha(0.96f)
                               : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.90f)
                                             : UIColors::textPrimary));
            g.setFont(UIColors::getUIFont(mainFontSize));
            g.drawText(textIcon_, mainArea, juce::Justification::centredBottom);

            g.setColour(UIColors::textSecondary);
            g.setFont(UIColors::getUIFont(subFontSize));
            g.drawText(subTextIcon_, textArea, juce::Justification::centredTop);
        }
        else
        {
            g.setColour(active ? juce::Colours::white.withAlpha(0.96f)
                               : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.90f)
                                             : UIColors::textPrimary));
            g.setFont(UIColors::getUIFont(16.0f));
            g.drawText(textIcon_, getLocalBounds().toFloat(), juce::Justification::centred);
        }
    }
    else if (!iconPath_.isEmpty())
    {
        const bool legacyIcon = toolId_ == static_cast<int>(ToolId::Eraser);
        auto iconArea = getLocalBounds().toFloat();
        if (legacyIcon)
            iconArea = iconArea.reduced(10.0f);
        auto iconColor = active ? juce::Colours::white.withAlpha(0.96f)
                                : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.85f)
                                              : UIColors::textPrimary);

        // Hover: subtle scale-up (1.08x) and brightness boost
        if (shouldDrawButtonAsHighlighted && !shouldDrawButtonAsDown)
        {
            const float hoverScale = 1.08f;
            iconArea = iconArea.withSizeKeepingCentre(iconArea.getWidth() * hoverScale, iconArea.getHeight() * hoverScale);
            iconColor = active ? iconColor : iconColor.brighter(0.15f);
        }

        if (legacyIcon)
            ToolbarIcons::drawIcon(g, iconPath_, iconArea, iconColor);
        else
            ToolbarIcons::drawToolButtonIcon(g, iconPath_, iconArea, iconColor);
    }

}

// ============================================================================
// GroupToolButton / ToolGroupFlyout Implementation
//（Melodyne 式 hover 展开的分组工具按钮 + 悬浮图标选单）
//
// 交互约定：
// - hover 停留 ~90ms（桌面鼠标）即展开图标 flyout；右下角箭头区点击、
//   右键点击、或长按 ~280ms（触摸）立即展开；
// - flyout 挂载于 getTopLevelComponent()，不被 ToolStrip 高度裁剪；
//   鼠标在按钮或 flyout 上即保持打开，离开两者超过 ~160ms 宽限期后关闭；
//   点击外部 / Escape / 选中子工具也会干净关闭；
// - flyout 内点击子工具：更新 remembered 子工具、图标 / tooltip / title /
//   toggle 状态，经由 onSubToolSelected 通知上层调用 onToolClicked() 后关闭；
// - 主区域点击且分组非当前活动工具：直接选中 remembered 子工具（1-click 快切）；
// - 同一时刻只允许一个分组 flyout 打开（currentlyOpenFlyout 互斥）。
// ============================================================================

/** 悬浮图标选单：水平排列的子工具图标按钮，按 remembered 子工具高亮活动项。
 *  常驻存活（隐藏即关闭），避免在自身事件回调中被销毁的生命周期隐患。 */
// juce::Component 本身已公开继承 MouseListener，重复私有继承会造成 this→MouseListener
// 的二义转换（add/removeGlobalMouseListener 处）；全局监听直接复用 Component 的基类。
class ParameterPanel::GroupToolButton::ToolGroupFlyout : public juce::Component,
                                                         private juce::Timer
{
public:
    explicit ToolGroupFlyout(GroupToolButton& owner)
        : owner_(owner)
    {
        setWantsKeyboardFocus(false);
    }

    ~ToolGroupFlyout() override
    {
        juce::Desktop::getInstance().removeGlobalMouseListener(this);
        if (currentlyOpenFlyout == this)
            currentlyOpenFlyout = nullptr;
    }

    /** 展开 flyout：重建子项、定位到按钮正下方（clamp 于顶层组件内）并开始轮询。 */
    void open()
    {
        if (currentlyOpenFlyout != nullptr && currentlyOpenFlyout != this)
            static_cast<ToolGroupFlyout*>(currentlyOpenFlyout)->close();

        rebuildItems();

        auto* topLevel = owner_.getTopLevelComponent();
        if (topLevel == nullptr)
            return;

        if (getParentComponent() != topLevel)
        {
            if (getParentComponent() != nullptr)
                getParentComponent()->removeChildComponent(this);
            topLevel->addChildComponent(this);
        }

        setTitle(owner_.getTitle().isNotEmpty() ? owner_.getTitle() : owner_.getName());
        updatePosition();
        setVisible(true);
        toFront(false);

        lastInsideMs_ = juce::Time::getMillisecondCounterHiRes();
        juce::Desktop::getInstance().removeGlobalMouseListener(this);
        juce::Desktop::getInstance().addGlobalMouseListener(this);
        currentlyOpenFlyout = this;
        startTimer(kFlyoutPollMs);
    }

    /** 关闭 flyout（隐藏 + 停止轮询 + 摘除全局监听）。可重入。 */
    void close()
    {
        if (currentlyOpenFlyout == this)
            currentlyOpenFlyout = nullptr;
        stopTimer();
        juce::Desktop::getInstance().removeGlobalMouseListener(this);
        if (isVisible())
            setVisible(false);
    }

    void paint(juce::Graphics& g) override
    {
        auto bounds = getLocalBounds().toFloat().reduced(0.5f);
        const auto radius = juce::jmin(UIColors::currentThemeStyle().controlRadius + 2.0f, 10.0f);

        // 圆角背景 + 边框 + 轻微浮起阴影（颜色 token 已随主题切换）
        juce::DropShadow shadow;
        shadow.colour = juce::Colours::black.withAlpha(0.30f);
        shadow.radius = 10;
        shadow.offset = { 0, 3 };
        juce::Path shape;
        shape.addRoundedRectangle(bounds, radius);
        shadow.drawForPath(g, shape);

        g.setColour(UIColors::backgroundMedium);
        g.fillRoundedRectangle(bounds, radius);
        g.setColour(UIColors::panelBorder.withAlpha(0.85f));
        g.drawRoundedRectangle(bounds, radius, 1.0f);
    }

    void resized() override
    {
        layoutItems();
    }

private:
    /** flyout 专用图标按钮：抑制 tooltip。
     *  TooltipWindow 挂载于编辑器 contentRoot_ 内（非 desktop 级窗口），
     *  而 flyout 挂在顶层窗口、z-order 位于 contentRoot_ 之上，任何 tooltip
     *  只会被 flyout 遮住、露出一条灰色残边 —— 直接禁用避免视觉杂讯。 */
    struct FlyoutToolButton : public ToolIconButton
    {
        using ToolIconButton::ToolIconButton;
        juce::String getTooltip() override { return {}; }
    };

    /** 水平排布子项：独立于 resized() 调用，绝不依赖 setBounds 恰好改变尺寸
     *  才触发 resized() —— 重开 flyout / 切换成员数相同的分组时尺寸不变，
     *  rebuilt 出来的全新子按钮若只等 resized() 会永远停留在零尺寸、完全画不出。 */
    void layoutItems()
    {
        auto row = getLocalBounds().reduced(kFlyoutPadding);
        for (auto* item : items_)
        {
            item->setBounds(row.removeFromLeft(kFlyoutItemSize));
            row.removeFromLeft(kFlyoutItemGap);
        }
    }

    void rebuildItems()
    {
        items_.clear();
        const auto& members = owner_.getMembers();
        for (const auto tool : members)
        {
            const auto meta = getGroupToolMeta(tool);
            auto* item = items_.add(new FlyoutToolButton(static_cast<int>(tool), meta.localizedName, meta.tooltip));
            item->setIcon(meta.icon);
            item->setTitle(meta.localizedName);
            // 活动高亮：remembered 即当前活动子工具（setActiveTool 会同步更新 remembered）
            item->setToggleState(tool == owner_.getRememberedTool(), juce::dontSendNotification);
            const auto selectedTool = tool;
            item->onClick = [this, selectedTool]
            {
                if (owner_.onSubToolSelected)
                    owner_.onSubToolSelected(selectedTool);
                owner_.closeFlyout();
            };
            addAndMakeVisible(*item);
        }

        const int count = static_cast<int>(members.size());
        const int width = count > 0 ? kFlyoutPadding * 2 + count * kFlyoutItemSize + (count - 1) * kFlyoutItemGap
                                    : kFlyoutPadding * 2;
        setSize(width, kFlyoutPadding * 2 + kFlyoutItemSize);
        // 显式布局：尺寸未变化时 setSize() 不触发 resized()，
        // 新建子项必须在此处立即拿到有效 bounds（幂等，重复调用无害）。
        layoutItems();
    }

    /** 定位到按钮正下方；水平方向 clamp 在顶层组件范围内。 */
    void updatePosition()
    {
        auto* parent = getParentComponent();
        if (parent == nullptr)
            return;

        const auto ownerArea = parent->getLocalArea(&owner_, owner_.getLocalBounds());
        const int maxX = juce::jmax(0, parent->getWidth() - getWidth());
        const int x = juce::jlimit(0, maxX, ownerArea.getX());
        const int y = ownerArea.getBottom() + kFlyoutVerticalGap;
        setTopLeftPosition(x, y);
    }

    void timerCallback() override
    {
        // Escape 关闭（flyout 不抢键盘焦点，轮询按键状态最可靠）
        if (juce::KeyPress::isKeyCurrentlyDown(juce::KeyPress::escapeKey))
        {
            owner_.closeFlyout();
            return;
        }

        const bool overButton = owner_.isMouseOverOrDragging(false);
        const bool overFlyout = isMouseOverOrDragging(true);
        const auto now = juce::Time::getMillisecondCounterHiRes();

        if (overButton || overFlyout)
        {
            lastInsideMs_ = now;
        }
        else if (now - lastInsideMs_ > static_cast<double>(kGroupHoverGraceMs))
        {
            owner_.closeFlyout();
            return;
        }

        // 按钮可能随布局 / 滚动移动，打开期间跟随重定位
        updatePosition();
    }

    /** 全局点击：落在 flyout 与按钮之外时关闭。 */
    void mouseDown(const juce::MouseEvent& e) override
    {
        if (!isVisible())
            return;
        if (e.eventComponent == this || isParentOf(e.eventComponent)
            || e.eventComponent == &owner_ || owner_.isParentOf(e.eventComponent))
            return;
        owner_.closeFlyout();
    }

    void mouseDrag(const juce::MouseEvent&) override {}

    GroupToolButton& owner_;
    juce::OwnedArray<ToolIconButton> items_;
    double lastInsideMs_ = 0.0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ToolGroupFlyout)
};

ParameterPanel::GroupToolButton::GroupToolButton(const juce::String& name, const juce::String& tooltip)
    : ToolIconButton(0, name, tooltip)
{
    flyout_ = std::make_unique<ToolGroupFlyout>(*this);
}

ParameterPanel::GroupToolButton::~GroupToolButton()
{
    stopTimer();
    // flyout_ 析构会自动摘除全局监听并清除互斥指针（成员析构顺序保证其随按钮销毁）
}

void ParameterPanel::GroupToolButton::setMembers(std::vector<ToolId> members, ToolId fallback)
{
    // 成员列表更换时强制收起 flyout：其内容在 open() 时按旧成员快照重建，
    // 不收起就会继续显示已过期的成员列表；getTooltip() 在 flyout 可见期间
    // 也恒返回空串，会连带影响逻辑判断与测试断言。
    closeFlyout(false);

    members_ = std::move(members);
    fallback_ = fallback;

    // 当前记住的子工具已不在成员列表时回退到该模式默认工具
    if (std::find(members_.begin(), members_.end(), remembered_) == members_.end())
        remembered_ = fallback_;

    refreshSubToolState();
}

void ParameterPanel::GroupToolButton::setRememberedTool(ToolId tool)
{
    remembered_ = tool;
    refreshSubToolState();
}

bool ParameterPanel::GroupToolButton::containsTool(int toolId) const
{
    return std::find(members_.begin(), members_.end(), static_cast<ToolId>(toolId)) != members_.end();
}

void ParameterPanel::GroupToolButton::refreshSubToolState()
{
    const auto meta = getGroupToolMeta(remembered_);
    if (!meta.icon.isEmpty())
        setIcon(meta.icon);
    setTooltip(meta.tooltip);
    setTitle(meta.localizedName);
    repaint();
}

juce::String ParameterPanel::GroupToolButton::getTooltip()
{
    // flyout 打开期间不报告 tooltip：TooltipWindow 轮询读到空串会立即 hideTip()，
    // 已弹出的提示随之消失，且不会在 flyout 背后重复弹出。
    if (flyout_ != nullptr && flyout_->isVisible())
        return {};
    return ToolIconButton::getTooltip();
}

void ParameterPanel::GroupToolButton::openFlyout()
{
    if (flyout_ == nullptr || members_.empty() || !isShowing())
        return;
    flyout_->open();
}

void ParameterPanel::GroupToolButton::closeFlyout(bool startHoverCooldown)
{
    if (flyout_ != nullptr)
        flyout_->close();
    if (startHoverCooldown)
        hoverCooldownUntilMs_ = juce::Time::getMillisecondCounterHiRes() + kGroupHoverCooldownMs;
}

void ParameterPanel::GroupToolButton::paintButton(juce::Graphics& g, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown)
{
    ToolIconButton::paintButton(g, shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);

    // 右下角小三角箭头标记：指示可展开子工具
    const float zone = static_cast<float>(kGroupArrowZoneSize);
    const float right = static_cast<float>(getWidth()) - 3.0f;
    const float bottom = static_cast<float>(getHeight()) - 3.0f;

    juce::Path triangle;
    triangle.addTriangle(right - zone * 0.55f, bottom,
                         right, bottom,
                         right, bottom - zone * 0.55f);

    const bool isOverdose = (UIColors::currentThemeId() == ThemeId::Overdose);
    const auto arrowColour = getToggleState()
        ? juce::Colours::white.withAlpha(0.90f)
        : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.85f)
                      : UIColors::textPrimary.withAlpha(0.75f));
    g.setColour(arrowColour);
    g.fillPath(triangle);
}

void ParameterPanel::GroupToolButton::mouseEnter(const juce::MouseEvent& e)
{
    // 触摸没有 hover 概念：按压已由长按手势覆盖，不启动 hover 防抖
    if (!e.source.isTouch())
    {
        hoverEnteredAtMs_ = juce::Time::getMillisecondCounterHiRes();
        startTimer(kFlyoutPollMs);
    }
    ToolIconButton::mouseEnter(e);
}

void ParameterPanel::GroupToolButton::mouseExit(const juce::MouseEvent& e)
{
    hoverEnteredAtMs_ = -1.0;
    ToolIconButton::mouseExit(e);
}

void ParameterPanel::GroupToolButton::mouseDown(const juce::MouseEvent& e)
{
    // 右键点击：立即展开 flyout，不改变 toggle / 活动工具。
    // 跳过基类 mouseDown/mouseUp，按钮 internal down-state 不进不出，保持稳定。
    if (e.mods.isPopupMenu())
    {
        skipClickActions_ = true;
        longPressDeadlineMs_ = -1.0;
        openFlyout();
        return;
    }

    skipClickActions_ = false;

    // 右下角箭头命中区：立即展开 flyout（同样跳过基类点击逻辑）
    const auto arrowZone = juce::Rectangle<int>(getWidth() - kGroupArrowZoneSize,
                                                getHeight() - kGroupArrowZoneSize,
                                                kGroupArrowZoneSize, kGroupArrowZoneSize);
    if (arrowZone.contains(e.getPosition()))
    {
        skipClickActions_ = true;
        longPressDeadlineMs_ = -1.0;
        openFlyout();
        return;
    }

    // 正常按下：走基类逻辑（radio auto-toggle 由上层点击回调统一同步），并启动长按计时
    longPressDeadlineMs_ = juce::Time::getMillisecondCounterHiRes() + kGroupLongPressMs;
    startTimer(kFlyoutPollMs);
    ToolIconButton::mouseDown(e);
}

void ParameterPanel::GroupToolButton::mouseDrag(const juce::MouseEvent& e)
{
    longPressDeadlineMs_ = -1.0;
    if (!skipClickActions_)
        ToolIconButton::mouseDrag(e);
}

void ParameterPanel::GroupToolButton::mouseUp(const juce::MouseEvent& e)
{
    longPressDeadlineMs_ = -1.0;
    if (skipClickActions_)
    {
        skipClickActions_ = false;
        return;
    }
    ToolIconButton::mouseUp(e);
}

void ParameterPanel::GroupToolButton::visibilityChanged()
{
    ToolIconButton::visibilityChanged();
    // 按钮隐藏 / 模式切换时干净收起 flyout
    if (!isShowing())
        closeFlyout(false);
}

void ParameterPanel::GroupToolButton::timerCallback()
{
    const auto now = juce::Time::getMillisecondCounterHiRes();

    // 长按展开 flyout：标记 suppress 后续 onClick（mouseUp 时 JUCE 仍会触发 clicked），
    // 由上层消费该标记以避免误切换工具，并统一重同步 toggle 状态。
    if (longPressDeadlineMs_ > 0.0 && now >= longPressDeadlineMs_)
    {
        longPressDeadlineMs_ = -1.0;
        if (!isCurrentlyBlockedByAnotherModalComponent() && isShowing())
        {
            suppressNextClick_ = true;
            openFlyout();
        }
    }

    // hover 防抖：停留超过 kGroupHoverOpenMs 且过了冷却期才自动展开，
    // 鼠标快速扫过按钮时不闪烁。
    // 触摸输入没有 hover 概念（isTouchMode 不存在于本版 JUCE，改用主输入源类型判断）。
    if (hoverEnteredAtMs_ > 0.0 && !juce::Desktop::getInstance().getMainMouseSource().isTouch())
    {
        const bool coolingDown = now < hoverCooldownUntilMs_;
        const bool open = flyout_ != nullptr && flyout_->isVisible();
        if (!coolingDown && !open && now - hoverEnteredAtMs_ >= static_cast<double>(kGroupHoverOpenMs)
            && isMouseOverOrDragging(false) && isShowing())
        {
            openFlyout();
        }
    }

    // 无需继续计时：flyout 打开后由其自身轮询负责关闭逻辑
    const bool open = flyout_ != nullptr && flyout_->isVisible();
    if (longPressDeadlineMs_ <= 0.0 && hoverEnteredAtMs_ <= 0.0 && !open)
        stopTimer();
}

// ============================================================================
// LargeKnobLookAndFeel Implementation
// ============================================================================

LargeKnobLookAndFeel::LargeKnobLookAndFeel()
{
    // Set default colors for text boxes
    setColour(juce::Slider::textBoxTextColourId, UIColors::textPrimary);
    setColour(juce::Slider::textBoxBackgroundColourId, UIColors::backgroundDark);
    setColour(juce::Slider::textBoxOutlineColourId, UIColors::panelBorder);
}

void LargeKnobLookAndFeel::drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height,
                                           float sliderPosProportional, float rotaryStartAngle,
                                           float rotaryEndAngle, juce::Slider& slider)
{
    const auto themeId = UIColors::currentThemeId();
    if (themeId == ThemeId::Overdose)
    {
        auto bounds = juce::Rectangle<float>(static_cast<float>(x),
                                            static_cast<float>(y),
                                            static_cast<float>(width),
                                            static_cast<float>(height)).reduced(2.0f);
        UIColors::drawOverdoseKnob(g,
                                   bounds,
                                   sliderPosProportional,
                                   slider.isMouseOverOrDragging(),
                                   rotaryStartAngle,
                                   rotaryEndAngle,
                                   &slider);
        return;
    }

    if (themeId == ThemeId::Aurora)
    {
        auto bounds = juce::Rectangle<float>(static_cast<float>(x),
                                            static_cast<float>(y),
                                            static_cast<float>(width),
                                            static_cast<float>(height)).reduced(2.0f);
        UIColors::drawAuroraKnob(g,
                                 bounds,
                                 sliderPosProportional,
                                 slider.isMouseOverOrDragging(),
                                 rotaryStartAngle,
                                 rotaryEndAngle,
                                 &slider);
        return;
    }

    if (themeId == ThemeId::BlueBreeze)
    {
        auto bounds = juce::Rectangle<float>(static_cast<float>(x),
                                            static_cast<float>(y),
                                            static_cast<float>(width),
                                            static_cast<float>(height)).reduced(2.0f);
        UIColors::drawBlueBreezePianoKnob(g,
                                          bounds,
                                          sliderPosProportional,
                                          slider.isMouseOverOrDragging(),
                                          rotaryStartAngle,
                                          rotaryEndAngle,
                                          &slider);
        return;
    }

    // Piano Black Minimalist Knob
    auto bounds = juce::Rectangle<float>(static_cast<float>(x), static_cast<float>(y), static_cast<float>(width), static_cast<float>(height)).reduced(2.0f);
    auto radius = juce::jmin(bounds.getWidth(), bounds.getHeight()) * 0.5f;
    auto center = bounds.getCentre();
    auto trackRadius = radius * 0.85f;

    // 1. Shadow for depth
    juce::DropShadow ds;
    ds.radius = 10;
    ds.offset = { 0, 4 };
    ds.colour = UIColors::backgroundDark.withAlpha(0.50f);
    
    juce::Path shadowPath;
    shadowPath.addEllipse(center.x - trackRadius, center.y - trackRadius, trackRadius * 2, trackRadius * 2);
    ds.drawForPath(g, shadowPath);

    // 2. Piano Black Body
    // Main body - deep black
    g.setColour(juce::Colour(0xff0a0a0a)); 
    g.fillEllipse(center.x - trackRadius, center.y - trackRadius, trackRadius * 2, trackRadius * 2);

    // Glossy reflection (top half)
    juce::Path glossPath;
    glossPath.addEllipse(center.x - trackRadius * 0.9f, center.y - trackRadius * 0.9f, trackRadius * 1.8f, trackRadius * 1.0f);
    
    juce::ColourGradient glossGradient(
        juce::Colours::white.withAlpha(0.15f), center.x, center.y - trackRadius,
        juce::Colours::transparentWhite, center.x, center.y, false);
    
    g.setGradientFill(glossGradient);
    g.fillPath(glossPath);

    // Subtle rim highlight (bottom-right)
    g.setColour(juce::Colours::white.withAlpha(0.1f));
    g.drawEllipse(center.x - trackRadius, center.y - trackRadius, trackRadius * 2, trackRadius * 2, 1.0f);

    // 3. Pointer (White Dot)
    float currentAngle = rotaryStartAngle + sliderPosProportional * (rotaryEndAngle - rotaryStartAngle);
    
    // Position dot slightly inside the rim
    float dotDistance = trackRadius * 0.75f; 
    float dotRadius = trackRadius * 0.08f; 
    
    float dotX = center.x + dotDistance * std::sin(currentAngle);
    float dotY = center.y - dotDistance * std::cos(currentAngle);
    
    // Dot shadow/glow
    juce::Path dotPath;
    dotPath.addEllipse(dotX - dotRadius, dotY - dotRadius, dotRadius * 2, dotRadius * 2);
    
    // Dot body
    g.setColour(juce::Colours::white);
    g.fillPath(dotPath);
}

// ============================================================================
// ParameterPanel Implementation
// ============================================================================

ParameterPanel::ParameterPanel()
    : viewport_(*this), contentComponent_(*this)
{
    viewport_.setScrollBarsShown(true, false);
    viewport_.setScrollBarThickness(UIColors::scrollBarThickness);
    addAndMakeVisible(viewport_);
    viewport_.setViewedComponent(&contentComponent_, false);

    // ========== Pitch Correction Section ==========
    setupHeader(pitchCorrectionHeader_, LOC(kPitchCorrection));
    contentComponent_.addAndMakeVisible(pitchCorrectionHeader_);

    setupLabel(retuneSpeedLabel_, LOC(kRetuneSpeed));
    retuneSpeedLabel_.setJustificationType(juce::Justification::centred);
    contentComponent_.addAndMakeVisible(retuneSpeedLabel_);

    setupLargeKnob(retuneSpeedSlider_, 0.0, 100.0, PitchControlConfig::kDefaultRetuneSpeedPercent, "%");
    retuneSpeedSlider_.getProperties().set("minimalKnob", true);
    // Accessibility: key steps (normal, Alt, Page). onCommit waits until the keys stop.
    retuneSpeedSlider_.setKeySteps(1.0, 0.1, 10.0);
    retuneSpeedSlider_.onCommit = [this] { onRetuneSpeedChanged(); };
    contentComponent_.addAndMakeVisible(retuneSpeedSlider_);
    retuneSpeedSlider_.setTooltip(LOC(kTooltipRetuneSpeed));

    setupLabel(flexTuneLabel_, LOC_RAW("Flex-Tune"));
    setupLabel(humanizeLabel_, LOC_RAW("Humanize"));
    for (auto* label : {&flexTuneLabel_, &humanizeLabel_}) {
        label->setJustificationType(juce::Justification::centred);
        contentComponent_.addAndMakeVisible(*label);
    }
    setupLargeKnob(flexTuneSlider_, 0.0, Note::kMaxFlexTuneCents, 0.0, " ct");
    setupLargeKnob(humanizeSlider_, 0.0, 100.0, 0.0, "%");
    for (auto* slider : {&flexTuneSlider_, &humanizeSlider_}) {
        slider->getProperties().set("minimalKnob", true);
        slider->setChangeNotificationOnlyOnRelease(true);
        slider->setCommitUnchangedReset(true);
        slider->setKeySteps(1.0, 0.1, 10.0);
        slider->setEnabled(false);
        contentComponent_.addAndMakeVisible(*slider);
    }
    flexTuneSlider_.setTooltip(LOC_RAW("Selected notes: keep natural pitch outside this distance from the target. Zero is off."));
    humanizeSlider_.setTooltip(LOC_RAW("Selected notes: slow correction on long sustains without changing the attack."));
    flexTuneSlider_.onCommit = [this] {
        listeners_.call([this](Listener& l) { l.flexTuneChanged(static_cast<float>(flexTuneSlider_.getValue())); });
    };
    humanizeSlider_.onCommit = [this] {
        listeners_.call([this](Listener& l) { l.humanizeChanged(static_cast<float>(humanizeSlider_.getValue()) / 100.0f); });
    };

    setupLabel(vibratoDepthLabel_, LOC(kVibratoDepth));
    vibratoDepthLabel_.setJustificationType(juce::Justification::centred);
    contentComponent_.addAndMakeVisible(vibratoDepthLabel_);

    setupLargeKnob(vibratoDepthSlider_, 0.0, 100.0, PitchControlConfig::kDefaultVibratoDepth, "%");
    vibratoDepthSlider_.getProperties().set("minimalKnob", true);
    vibratoDepthSlider_.setKeySteps(1.0, 0.1, 10.0);
    vibratoDepthSlider_.onCommit = [this] { onVibratoDepthChanged(); };
    contentComponent_.addAndMakeVisible(vibratoDepthSlider_);
    vibratoDepthSlider_.setTooltip(LOC(kTooltipVibratoDepth));

    setupLabel(vibratoRateLabel_, LOC(kVibratoRate));
    vibratoRateLabel_.setJustificationType(juce::Justification::centred);
    contentComponent_.addAndMakeVisible(vibratoRateLabel_);

    setupLargeKnob(vibratoRateSlider_, 3.0, 12.0, PitchControlConfig::kDefaultVibratoRateHz, " Hz");
    vibratoRateSlider_.getProperties().set("minimalKnob", true);
    vibratoRateSlider_.setKeySteps(0.1, 0.01, 1.0);
    vibratoRateSlider_.onCommit = [this] { onVibratoRateChanged(); };
    contentComponent_.addAndMakeVisible(vibratoRateSlider_);
    vibratoRateSlider_.setTooltip(LOC(kTooltipVibratoRate));

    setupLabel(noteSplitLabel_, LOC(kNoteSplit));
    noteSplitLabel_.setJustificationType(juce::Justification::centred);
    contentComponent_.addAndMakeVisible(noteSplitLabel_);

    setupLargeKnob(noteSplitSlider_,
                   PitchControlConfig::kMinNoteSplitCents,
                   PitchControlConfig::kMaxNoteSplitCents,
                   PitchControlConfig::kDefaultNoteSplitCents,
                   " cents");
    noteSplitSlider_.getProperties().set("minimalKnob", true);
    // NoteSplit 触发范围重分割（拓扑重建+undo 事务），代价远高于其他参数旋钮：
    // 拖动期间不逐格提交，释放时才通知一次（滚轮/键盘无拖拽语义，逐次提交，频率低可接受）。
    noteSplitSlider_.setChangeNotificationOnlyOnRelease(true);
    noteSplitSlider_.setKeySteps(5.0, 1.0, 20.0);
    noteSplitSlider_.onCommit = [this] { onNoteSplitChanged(); };
    contentComponent_.addAndMakeVisible(noteSplitSlider_);
    noteSplitSlider_.setTooltip(LOC(kTooltipNoteSplit));

    // ========== Tools Section ==========
    autoTuneToolButton_ = std::make_unique<ToolIconButton>(0, "Auto", LOC(kTooltipAutoTune));
    autoTuneToolButton_->setClickingTogglesState(false);
    autoTuneToolButton_->setTextIcon("AUTO");
    autoTuneToolButton_->onClick = [this] {
        listeners_.call([](Listener& l) { l.autoTuneRequested(); });
    };
    toolStrip_.addAndMakeVisible(*autoTuneToolButton_);

    selectToolButton_ = std::make_unique<ToolIconButton>(1, "Select", LOC(kTooltipSelect));
    selectToolButton_->setRadioGroupId(1001);
    selectToolButton_->setToggleState(true, juce::dontSendNotification);
    selectToolButton_->setIcon(ToolbarIcons::getSelectIcon());
    selectToolButton_->onClick = [this] { onToolClicked(1); };
    toolStrip_.addAndMakeVisible(*selectToolButton_);

    // ── 分组工具按钮（Photoshop/Melodyne 式）：Draw 组两种模式皆有，Pitch 组仅 OpenDyne ──
    // Draw 组成员随模式变化（见 drawGroupMembers），初始按 OpenTune 布局（默认 DrawNote）。
    drawGroupButton_ = std::make_unique<GroupToolButton>("DrawGroup", LOC(kTooltipDrawNote));
    drawGroupButton_->setRadioGroupId(1001);
    drawGroupButton_->setMembers(drawGroupMembers(false, false), ToolId::DrawNote);
    drawGroupButton_->onSubToolSelected = [this](ToolId tool) {
        // 选单选择：更新 remembered 子工具、图标 / tooltip / title / toggle 状态后再通知上层
        drawGroupButton_->setRememberedTool(tool);
        activeToolId_ = static_cast<int>(tool);
        syncToolToggleStates();
        onToolClicked(static_cast<int>(tool));
    };
    drawGroupButton_->onClick = [this] { handleGroupButtonClick(*drawGroupButton_); };
    toolStrip_.addAndMakeVisible(*drawGroupButton_);

    // Pitch 组成员固定（默认 Pitch），仅 OpenDyne 可见
    pitchGroupButton_ = std::make_unique<GroupToolButton>("PitchGroup", LOC(kToolODPitch));
    pitchGroupButton_->setRadioGroupId(1001);
    pitchGroupButton_->setMembers(pitchGroupMembers(), ToolId::Pitch);
    pitchGroupButton_->onSubToolSelected = [this](ToolId tool) {
        pitchGroupButton_->setRememberedTool(tool);
        activeToolId_ = static_cast<int>(tool);
        syncToolToggleStates();
        onToolClicked(static_cast<int>(tool));
    };
    pitchGroupButton_->onClick = [this] { handleGroupButtonClick(*pitchGroupButton_); };
    toolStrip_.addChildComponent(*pitchGroupButton_);

    // Pitch Shift action button
    pitchShiftButton_ = std::make_unique<juce::TextButton>(LOC(kPitchShift) + "...");
    // No tooltip: it repeated the button text, and NVDA read "Pitch Shift..., Pitch Shift".
    pitchShiftButton_->getProperties().set(UIColors::auroraChromeIntensityProperty,
                                           kAuroraSidebarChromeIntensity);
    pitchShiftButton_->onClick = [this] {
        listeners_.call(&Listener::pitchShiftRequested);
    };
    contentComponent_.addAndMakeVisible(*pitchShiftButton_);

    // ⚡️ vocal-time-stretch §8.4 — Time tool palette button.
    // toolId=5 matches ToolId::TimeTool; tooltip uses 'T' shortcut to align
    // with PianoRollToolHandler::keyPressed binding.
    timeToolButton_ = std::make_unique<ToolIconButton>(5, "TimeTool", LOC(kTooltipTimeTool) + "\nT");
    timeToolButton_->setRadioGroupId(1001);
    timeToolButton_->setIcon(ToolbarIcons::getTimeToolIcon());
    timeToolButton_->onClick = [this] { onToolClicked(5); };
    // Time 两种模式均仅在 experimental 开启时可见
    toolStrip_.addChildComponent(*timeToolButton_);

    // ── OpenDyne 工具按钮（OpenDyne 专属，OpenTune 初态隐藏） ──
    volumeEnvelopeToolButton_ = std::make_unique<ToolIconButton>(7, "VolumeEnvelope", LOC(kToolODVolumeEnvelope));
    volumeEnvelopeToolButton_->setRadioGroupId(1001);
    volumeEnvelopeToolButton_->setIcon(ToolbarIcons::getVolumeEnvelopeToolIcon());
    volumeEnvelopeToolButton_->onClick = [this] { onToolClicked(7); };
    toolStrip_.addChildComponent(*volumeEnvelopeToolButton_);

    scissorsToolButton_ = std::make_unique<ToolIconButton>(8, "Scissors", LOC(kToolODScissors));
    scissorsToolButton_->setRadioGroupId(1001);
    scissorsToolButton_->setIcon(ToolbarIcons::getScissorsToolIcon());
    scissorsToolButton_->onClick = [this] { onToolClicked(8); };
    toolStrip_.addChildComponent(*scissorsToolButton_);

    // EQ tool button (visible in both OpenTune and OpenDyne modes)
    eqToolButton_ = std::make_unique<ToolIconButton>(11, "EQ", LOC_RAW("EQ frequency equalizer"));
    eqToolButton_->setRadioGroupId(1001);
    eqToolButton_->setIcon(ToolbarIcons::getEqIcon());
    eqToolButton_->onClick = [this] { onToolClicked(11); };
    toolStrip_.addAndMakeVisible(*eqToolButton_);

    // ── Pitch Grid 模式选择器（OpenDyne 专属，初态隐藏） ──
    pitchGridSelector_.addItem(LOC(kNoSnap), 1);
    pitchGridSelector_.addItem(LOC(kChromatic), 2);
    pitchGridSelector_.addItem(LOC(kKeyScale), 3);
    pitchGridSelector_.setSelectedId(3, juce::dontSendNotification);  // 默认 Key Scale
    pitchGridSelector_.onChange = [this] {
        if (onPitchGridModeChanged) {
            int id = pitchGridSelector_.getSelectedId();
            onPitchGridModeChanged(static_cast<PitchGridMode>(id - 1));
        }
    };
    pitchGridSelector_.setColour(juce::ComboBox::backgroundColourId, UIColors::backgroundLight);
    pitchGridSelector_.setColour(juce::ComboBox::textColourId, UIColors::textPrimary);
    pitchGridSelector_.setColour(juce::ComboBox::outlineColourId, UIColors::panelBorder);
    pitchGridSelector_.getProperties().set("noArrow", true);
    pitchGridSelector_.setJustificationType(juce::Justification::centred);
    pitchGridSelector_.setScrollWheelEnabled(true);
    toolStrip_.addChildComponent(pitchGridSelector_);

    // Accessibility: the viewport itself took Tab focus and NVDA read it
    // as "unknown". Controls inside it remain reachable with Tab.
    viewport_.setWantsKeyboardFocus(false);
    // Scroll bars are mouse-only and NVDA read them as "scroll bar 0".
    viewport_.getVerticalScrollBar().setAccessible(false);
    viewport_.getHorizontalScrollBar().setAccessible(false);
    // Knob captions and section headers: JUCE exposes a label's text both as name and as
    // value, so NVDA read them twice. The knobs now carry the names themselves.
    for (auto* caption : { &pitchCorrectionHeader_, &retuneSpeedLabel_, &vibratoDepthLabel_,
                           &vibratoRateLabel_, &noteSplitLabel_ })
        caption->setAccessible(false);
    applyAccessibilityTitles();
    juce::Desktop::getInstance().addFocusChangeListener(this);
}

// Screen reader names: knob captions are separate Labels, so the value boxes
// and tool buttons (internal names like PitchModulation) were read without a proper name.
void ParameterPanel::applyAccessibilityTitles()
{
    // The value editor picks up the knob name too (see LargeKnobLookAndFeel::createSliderTextBox).
    retuneSpeedSlider_.setTitle(LOC(kRetuneSpeed));
    flexTuneLabel_.setText(LOC_RAW("Flex-Tune"), juce::dontSendNotification);
    humanizeLabel_.setText(LOC_RAW("Humanize"), juce::dontSendNotification);
    flexTuneSlider_.setTitle(LOC_RAW("Flex-Tune"));
    humanizeSlider_.setTitle(LOC_RAW("Humanize"));
    vibratoDepthSlider_.setTitle(LOC(kVibratoDepth));
    vibratoRateSlider_.setTitle(LOC(kVibratoRate));
    noteSplitSlider_.setTitle(LOC(kNoteSplit));

    const auto titleButton = [](const std::unique_ptr<ToolIconButton>& button, const juce::String& title) {
        if (button != nullptr)
            button->setTitle(title);
    };
    titleButton(selectToolButton_, LOC(kToolODSelect));
    titleButton(timeToolButton_, LOC_RAW("Time tool"));
    titleButton(volumeEnvelopeToolButton_, LOC(kToolODVolumeEnvelope));
    titleButton(scissorsToolButton_, LOC(kToolODScissors));
    // 分组按钮的 title / tooltip / 图标随 remembered 子工具走，统一由 refreshSubToolState 刷新
    if (drawGroupButton_)  drawGroupButton_->refreshSubToolState();
    if (pitchGroupButton_) pitchGroupButton_->refreshSubToolState();

    pitchGridSelector_.setTitle(LOC_RAW("Pitch snap"));
#if JUCE_IOS
    refreshTouchToolTexts();
#endif
}

ParameterPanel::~ParameterPanel()
{
    juce::Desktop::getInstance().removeFocusChangeListener(this);
    retuneSpeedSlider_.setLookAndFeel(nullptr);
    flexTuneSlider_.setLookAndFeel(nullptr);
    humanizeSlider_.setLookAndFeel(nullptr);
    vibratoDepthSlider_.setLookAndFeel(nullptr);
    vibratoRateSlider_.setLookAndFeel(nullptr);
    noteSplitSlider_.setLookAndFeel(nullptr);
}

void ParameterPanel::rebuildAuroraSidebarSurface(juce::Graphics& g, juce::Rectangle<float> bounds)
{
    const auto scale = UiAssets::getEffectiveScaleFactor(g);
    const auto width = static_cast<int>(std::ceil(bounds.getWidth() * scale));
    const auto height = static_cast<int>(std::ceil(bounds.getHeight() * scale));

    if (auroraSidebarSurface_.getWidth() == width
        && auroraSidebarSurface_.getHeight() == height
        && juce::approximatelyEqual(auroraSidebarSurfaceScale_, scale))
        return;

    // 位图物理像素 = ceil(逻辑尺寸 × 有效倍率)；显示时映射回逻辑 bounds
    auroraSidebarSurface_ = makeAuroraSidebarSurfaceCurve(width, height);
    auroraSidebarSurfaceScale_ = scale;
}

void ParameterPanel::paint(juce::Graphics& g)
{
    const auto& style = UIColors::currentThemeStyle();
    const auto themeId = UIColors::currentThemeId();
    // 阴影边距：背景在 reduced(12) 区域内绘制，阴影在边距内渲染
    const float shadowMargin = 12.0f;
    auto bounds = getLocalBounds().toFloat().reduced(shadowMargin);

    // Background Shadow (if needed, though MainControlPanel usually handles the main shadow)
    UIColors::drawShadow(g, bounds);

    if (themeId == ThemeId::Overdose)
    {
        // 面板 chrome 固定；Overdose 标题装饰由内容组件随内容滚动绘制
        UIColors::fillOverdosePanelBackground(g, bounds, style.panelRadius);
        return;
    }

    if (themeId == ThemeId::Aurora)
    {
        UIColors::fillAuroraSidebarShell(g, bounds, style.panelRadius);
        rebuildAuroraSidebarSurface(g, bounds);
        {
            juce::Graphics::ScopedSaveState clipState(g);
            juce::Path panelShape;
            panelShape.addRoundedRectangle(bounds, style.panelRadius);
            g.reduceClipRegion(panelShape);
            g.setImageResamplingQuality(juce::Graphics::highResamplingQuality);
            g.drawImage(auroraSidebarSurface_, bounds, juce::RectanglePlacement::stretchToFit, false);
        }
        UIColors::drawAuroraSidebarShellFrame(g, bounds, style.panelRadius);
        return;
    }

    // Create rounded path for background and clipping
    juce::Path backgroundPath;
    backgroundPath.addRoundedRectangle(bounds, style.panelRadius);
    g.reduceClipRegion(backgroundPath);
    
    // Fill Background
    UIColors::fillPanelBackground(g, bounds, style.panelRadius);
    
    // Draw Frame
    UIColors::drawPanelFrame(g, bounds, style.panelRadius);
}

void ParameterPanel::paintOverChildren(juce::Graphics& g)
{
    // 纵向滚动视口边缘轻微上下渐隐（插件 / standalone 共用同一面板）。
    // - 绘制在滚动内容之上：仅当对应方向仍有可滚动内容时显示；
    // - 渐变基色取当前主题面板/视口背景，宽度避开竖向滚动条；
    // - 深度复用 layoutContent() 的 innerPadding=8 首尾留白，
    //   滚动到两端时首尾控件不会被渐隐覆盖；
    // - 滚动中由 FadingViewport::visibleAreaChanged 触发 repaint 跟随。
    const auto viewportBounds = viewport_.getBounds().toFloat();
    if (viewportBounds.isEmpty())
        return;

    const auto& viewed = viewport_.getViewedComponent();
    if (viewed == nullptr)
        return;
    const int contentHeight = viewed->getHeight();
    const int viewHeight = viewport_.getHeight();
    if (contentHeight <= viewHeight)
        return;

    const int scrollY = viewport_.getViewPositionY();
    const int maxScrollY = contentHeight - viewHeight;
    const bool canScrollUp = scrollY > 0;
    const bool canScrollDown = scrollY < maxScrollY;
    if (!canScrollUp && !canScrollDown)
        return;

    // 深度 = layoutContent() 使用的 innerPadding（首尾留白）
    const float fadeDepth = 8.0f;
    const float fadeWidth = static_cast<float>(viewport_.getMaximumVisibleWidth());

    // 与各主题面板/视口背景协调：BlueBreeze/Overdose 及默认主题用 panel 背景，
    // Aurora 主题 shell 背景较深，取其底部深色。
    const auto fadeColour = UIColors::currentThemeId() == ThemeId::Aurora
        ? UIColors::auroraSidebarShellBottom
        : UIColors::backgroundDark;

    const auto topRect = juce::Rectangle<float>(viewportBounds.getX(), viewportBounds.getY(), fadeWidth, fadeDepth);
    const auto bottomRect = juce::Rectangle<float>(viewportBounds.getX(),
                                                   viewportBounds.getBottom() - fadeDepth,
                                                   fadeWidth,
                                                   fadeDepth);

    if (canScrollUp)
    {
        juce::ColourGradient fade(fadeColour.withAlpha(0.9f),
                                  topRect.getCentreX(), topRect.getY(),
                                  fadeColour.withAlpha(0.0f),
                                  topRect.getCentreX(), topRect.getBottom(), false);
        g.setGradientFill(fade);
        g.fillRect(topRect);
    }

    if (canScrollDown)
    {
        juce::ColourGradient fade(fadeColour.withAlpha(0.0f),
                                  bottomRect.getCentreX(), bottomRect.getY(),
                                  fadeColour.withAlpha(0.9f),
                                  bottomRect.getCentreX(), bottomRect.getBottom(), false);
        g.setGradientFill(fade);
        g.fillRect(bottomRect);
    }
}

void ParameterPanel::ContentComponent::paint(juce::Graphics& g)
{
    if (UIColors::currentThemeId() != ThemeId::Overdose)
        return;

    const auto drawSectionHeader = [&](const juce::Label& header)
    {
        if (!header.isVisible())
            return;

        auto headerBounds = header.getBounds().toFloat();
        if (headerBounds.isEmpty())
            return;

        // 粉色半透明下划线，比之前更明显
        const float lineY = headerBounds.getBottom() - 1.5f;
        g.setColour(juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.32f));
        g.drawLine(headerBounds.getX() + 6.0f, lineY,
                   headerBounds.getRight() - 6.0f, lineY, 1.0f);

        // 标题文字柔光底层（label 自身 paint 在上层）
        g.setColour(juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.08f));
        g.drawText(header.getText(), headerBounds.translated(0.0f, -0.5f),
                   juce::Justification::centred);
    };

    drawSectionHeader(owner_.pitchCorrectionHeader_);
}

void ParameterPanel::resized()
{
    auroraSidebarSurface_ = juce::Image();

    // 面板 chrome 固定：阴影边距内是唯一 Viewport
    const int shadowMargin = 12;
    viewport_.setBounds(getLocalBounds().reduced(shadowMargin));

    const int viewportWidth = viewport_.getWidth();
    const int viewportHeight = viewport_.getHeight();

    // 宽度先取 Viewport 全宽；内容高度完全由实际布局 bottom + 底部内边距产生
    int contentWidth = viewportWidth;
    int contentHeight = layoutContent(contentWidth);

    // 内容溢出时纵向滚动条按需出现，可用宽度相应缩窄后重排
    if (contentHeight > viewportHeight)
    {
        contentWidth = viewportWidth - UIColors::scrollBarThickness;
        contentHeight = layoutContent(contentWidth);
    }

    contentComponent_.setSize(contentWidth, contentHeight);
}

int ParameterPanel::layoutContent(int width)
{
    const auto themeId = UIColors::currentThemeId();
    const bool isBlueBreeze = (themeId == ThemeId::BlueBreeze || themeId == ThemeId::Overdose);

    // 旋钮尺寸：BlueBreeze 主题使用更大尺寸 (115px)，其他主题使用 92px
    const int knobSize = isBlueBreeze ? 115 : 92;

    // 内容组件本地坐标：左右各 8px 内边距（阴影边距已由 Viewport bounds 承担）
    const int innerPadding = 8;
    const int contentLeft = innerPadding;
    const int contentWidth = width - innerPadding * 2;
    const int colWidth = contentWidth / 2;

    const int headerHeight = 24;
    const int labelHeight = 20;
    const int spacing = 12;
    const int pitchShiftButtonHeight = 28;
    const int rowHeight = labelHeight + knobSize + 8;

    // ══════════════════════════════════════════════════════════════════
    // 绝对坐标 y 游标排布 —— 不消费矩形、不 clamp 尺寸
    // 控件 setBounds 永远给完整尺寸，高度不足时由 Viewport 滚动显示
    // ══════════════════════════════════════════════════════════════════
    int y = innerPadding;

    // ── Pitch Correction 标题 ──
    pitchCorrectionHeader_.setBounds(contentLeft, y, contentWidth, headerHeight);
    y += headerHeight + spacing;

    // ── Row 1: Retune Speed | Vibrato Depth ──
    retuneSpeedLabel_.setBounds(contentLeft, y, colWidth, labelHeight);
    retuneSpeedSlider_.setBounds(contentLeft + 4, y + labelHeight, colWidth - 8, rowHeight - labelHeight);

    vibratoDepthLabel_.setBounds(contentLeft + colWidth, y, contentWidth - colWidth, labelHeight);
    vibratoDepthSlider_.setBounds(contentLeft + colWidth + 4, y + labelHeight, contentWidth - colWidth - 8, rowHeight - labelHeight);

    y += rowHeight + spacing;

    // ── Row 2: Vibrato Rate | Note Split ──
    vibratoRateLabel_.setBounds(contentLeft, y, colWidth, labelHeight);
    vibratoRateSlider_.setBounds(contentLeft + 4, y + labelHeight, colWidth - 8, rowHeight - labelHeight);

    noteSplitLabel_.setBounds(contentLeft + colWidth, y, contentWidth - colWidth, labelHeight);
    noteSplitSlider_.setBounds(contentLeft + colWidth + 4, y + labelHeight, contentWidth - colWidth - 8, rowHeight - labelHeight);

    y += rowHeight + spacing;

    flexTuneLabel_.setBounds(contentLeft, y, colWidth, labelHeight);
    flexTuneSlider_.setBounds(contentLeft + 4, y + labelHeight, colWidth - 8, rowHeight - labelHeight);
    humanizeLabel_.setBounds(contentLeft + colWidth, y, contentWidth - colWidth, labelHeight);
    humanizeSlider_.setBounds(contentLeft + colWidth + 4, y + labelHeight, contentWidth - colWidth - 8, rowHeight - labelHeight);
    y += rowHeight + spacing;

    // ── Pitch Shift 按钮 ──
    pitchShiftButton_->setBounds(contentLeft + 4, y, contentWidth - 8, pitchShiftButtonHeight);
    return y + pitchShiftButtonHeight + innerPadding;
}

void ParameterPanel::ToolStrip::resized()
{
    // 分组布局（Phase 2A）：
    // OpenDyne: Select, Scissors, PitchGroup, DrawGroup, VolumeEnvelope, [TimeTool], AUTO/SNAP, EQ
    // OpenTune: Select, DrawGroup, [TimeTool], AUTO, EQ
    const std::array<juce::Button*, 8> buttons {
        owner_.selectToolButton_.get(),
        owner_.scissorsToolButton_.get(),
        static_cast<juce::Button*>(owner_.pitchGroupButton_.get()),
        static_cast<juce::Button*>(owner_.drawGroupButton_.get()),
        owner_.volumeEnvelopeToolButton_.get(),
        owner_.timeToolButton_.get(),
        owner_.autoTuneToolButton_.get(),
        owner_.eqToolButton_.get(),
    };
    const auto isVisible = [](auto* button) { return button != nullptr && button->isVisible(); };
    const int count = static_cast<int>(std::count_if(buttons.begin(), buttons.end(), isVisible));
    if (count == 0)
        return;

    auto row = getLocalBounds();
    const int gridWidth = owner_.openDyneMode_ ? juce::jmin(144, row.getWidth() / 3) : 0;
    const int gapCount = owner_.openDyneMode_ ? count : count - 1;
    const int gap = row.getWidth() - gridWidth < count * 28 + gapCount * 4 ? 2 : 4;
    const int buttonWidth = juce::jlimit(0, 44, (row.getWidth() - gridWidth - gap * gapCount) / count);

    for (auto* button : buttons)
    {
        if (isVisible(button))
        {
            button->setBounds(row.removeFromLeft(buttonWidth));
            row.removeFromLeft(gap);
        }
    }
    if (owner_.openDyneMode_)
        owner_.pitchGridSelector_.setBounds(row.removeFromLeft(gridWidth).withSizeKeepingCentre(gridWidth, 26));
}

void ParameterPanel::applyTheme()
{
    auroraSidebarSurface_ = juce::Image();
    pitchCorrectionHeader_.setColour(juce::Label::textColourId, UIColors::textPrimary);

    retuneSpeedLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);
    flexTuneLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);
    humanizeLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);
    vibratoDepthLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);
    vibratoRateLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);
    noteSplitLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);

    largeKnobLookAndFeel_.setColour(juce::Slider::textBoxTextColourId, UIColors::textPrimary);
    largeKnobLookAndFeel_.setColour(juce::Slider::textBoxBackgroundColourId, UIColors::backgroundDark);
    largeKnobLookAndFeel_.setColour(juce::Slider::textBoxOutlineColourId, UIColors::panelBorder);

    if (pitchShiftButton_) {
        pitchShiftButton_->setColour(juce::TextButton::buttonColourId, UIColors::backgroundMedium);
        pitchShiftButton_->setColour(juce::TextButton::textColourOffId, UIColors::textPrimary);
    }

    pitchGridSelector_.setColour(juce::ComboBox::backgroundColourId, UIColors::backgroundLight);
    pitchGridSelector_.setColour(juce::ComboBox::textColourId, UIColors::textPrimary);
    pitchGridSelector_.setColour(juce::ComboBox::outlineColourId, UIColors::panelBorder);

    resized();
    repaint();
    toolStrip_.repaint();
}

void ParameterPanel::refreshLocalizedText()
{
    applyAccessibilityTitles();

    // 更新 Pitch Correction 部分
    pitchCorrectionHeader_.setText(LOC(kPitchCorrection), juce::dontSendNotification);
    retuneSpeedLabel_.setText(LOC(kRetuneSpeed), juce::dontSendNotification);
    vibratoDepthLabel_.setText(LOC(kVibratoDepth), juce::dontSendNotification);
    vibratoRateLabel_.setText(LOC(kVibratoRate), juce::dontSendNotification);
    noteSplitLabel_.setText(LOC(kNoteSplit), juce::dontSendNotification);
    
    if (pitchShiftButton_) {
        setPitchShiftIndicator(pitchShiftSemitone_, pitchShiftCents_);
    }
    pitchGridSelector_.changeItemText(1, LOC(kNoSnap));
    pitchGridSelector_.changeItemText(2, LOC(kChromatic));
    pitchGridSelector_.changeItemText(3, LOC(kKeyScale));
    
    // 更新工具按钮 tooltip
    setAutoButtonPresentation(autoButtonPresentation_);
    if (selectToolButton_)
        selectToolButton_->setTooltip(LOC(kTooltipSelect));
    if (timeToolButton_)
        timeToolButton_->setTooltip(LOC(kTooltipTimeTool));
    if (volumeEnvelopeToolButton_)
        volumeEnvelopeToolButton_->setTooltip(LOC(kToolODVolumeEnvelope));
    if (scissorsToolButton_)
        scissorsToolButton_->setTooltip(LOC(kToolODScissors));
    // 分组按钮的本地化文本随 remembered 子工具刷新（applyAccessibilityTitles 亦调用）
    if (drawGroupButton_)  drawGroupButton_->refreshSubToolState();
    if (pitchGroupButton_) pitchGroupButton_->refreshSubToolState();

#if JUCE_IOS
    refreshTouchToolTexts();
#endif
    repaint();
}

#if JUCE_IOS
void ParameterPanel::refreshTouchToolTexts()
{
    const auto setText = [](ToolIconButton* button, const juce::String& name, const char* usage) {
        if (button != nullptr)
            button->getProperties().set(TouchTooltipPresenter::kTouchTextProperty,
                                        usage != nullptr ? name + "\n" + LOC_RAW(usage) : name);
    };

    if (openDyneMode_)
        setText(selectToolButton_.get(), LOC(kTooltipSelect),
                "Tap a note to select it. Drag empty space to scroll.");
    else
        setText(selectToolButton_.get(), LOC(kTooltipSelect),
                "Tap a note to select it, drag a note to correct its pitch. Drag empty space to scroll.\n"
                "After editing notes, switch back to this cursor tool so you can scroll and edit normally.");

    setText(timeToolButton_.get(), LOC(kTooltipTimeTool), nullptr);
    setText(volumeEnvelopeToolButton_.get(), LOC(kToolODVolumeEnvelope),
            "Drag a note up or down to change its volume.");
    setText(scissorsToolButton_.get(), LOC(kToolODScissors), "Tap inside a note to split it there.");

    // 分组按钮：触摸提示随 remembered 子工具显示对应使用说明
    const auto usageForTool = [](ToolId tool) -> const char* {
        switch (tool) {
            case ToolId::DrawNote: return "Drag sideways to draw a new note.";
            case ToolId::LineAnchor: return "Tap to place anchors; the pitch follows straight lines between them.";
            case ToolId::HandDraw: return "Drag to draw the pitch curve freehand.";
            case ToolId::Eraser: return "Drag over notes or pitch to erase them.";
            case ToolId::Pitch: return "Drag a note up or down to change its pitch.";
            case ToolId::PitchModulation: return "Drag a note up or down to scale its vibrato.";
            case ToolId::PitchDrift: return "Drag a note up or down to scale its slow pitch drift.";
            case ToolId::PitchTransition:
                return "Drag a note boundary up to lengthen or down to shorten the pitch transition. Double-click for Auto.";
            default: return nullptr;
        }
    };
    const auto setGroupText = [&](GroupToolButton* group) {
        if (group == nullptr)
            return;
        const auto meta = getGroupToolMeta(group->getRememberedTool());
        setText(group, meta.localizedName, usageForTool(group->getRememberedTool()));
    };
    setGroupText(drawGroupButton_.get());
    setGroupText(pitchGroupButton_.get());
}
#endif

void ParameterPanel::setPitchShiftIndicator(int semitone, int cents)
{
    pitchShiftSemitone_ = semitone;
    pitchShiftCents_ = cents;
    if (pitchShiftButton_ == nullptr) return;
    if (semitone == 0 && cents == 0) {
        pitchShiftButton_->setButtonText(LOC(kPitchShift) + "...");
    } else {
        juce::String text = LOC(kPitchShift) + ": ";
        if (semitone != 0) text += juce::String(semitone > 0 ? "+" : "") + juce::String(semitone) + "st";
        if (cents != 0) {
            if (semitone != 0) text += " ";
            text += juce::String(cents > 0 ? "+" : "") + juce::String(cents) + "c";
        }
        pitchShiftButton_->setButtonText(text);
    }
}

void ParameterPanel::setupHeader(juce::Label& label, const juce::String& text)
{
    label.setText(text, juce::dontSendNotification);
    label.setFont(UIColors::getHeaderFont(14.0f)); // Bold header font
    label.setColour(juce::Label::textColourId, UIColors::textPrimary);
    label.setJustificationType(juce::Justification::centred);
}

void ParameterPanel::setupLabel(juce::Label& label, const juce::String& text)
{
    label.setText(text, juce::dontSendNotification);
    label.setFont(UIColors::getUIFont(12.0f));
    label.setColour(juce::Label::textColourId, UIColors::textSecondary);
}

void ParameterPanel::setupLargeKnob(juce::Slider& slider, double min, double max, double defaultVal, const juce::String& suffix)
{
    slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
    // 文本框略加宽加高，减少“薄片感”
    slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 84, 28);
    slider.setRange(min, max, 0.01);
    slider.setValue(defaultVal);
    slider.setRotaryParameters(juce::degreesToRadians(210.0f), juce::degreesToRadians(510.0f), true);
    slider.setDoubleClickReturnValue(true, defaultVal);
    slider.setTextValueSuffix(suffix);
    slider.setLookAndFeel(&largeKnobLookAndFeel_);
}

void ParameterPanel::addListener(Listener* listener)
{
    listeners_.add(listener);
}

void ParameterPanel::removeListener(Listener* listener)
{
    listeners_.remove(listener);
}

void ParameterPanel::setActiveTool(int toolId)
{
    activeToolId_ = toolId;

    // 活动工具属于某分组时：更新该组 remembered 子工具（图标 / tooltip / title 随之刷新）
    const auto asTool = static_cast<ToolId>(toolId);
    if (pitchGroupButton_ && pitchGroupButton_->containsTool(toolId))
        pitchGroupButton_->setRememberedTool(asTool);
    if (drawGroupButton_ && drawGroupButton_->containsTool(toolId))
        drawGroupButton_->setRememberedTool(asTool);

    syncToolToggleStates();
}

void ParameterPanel::syncToolToggleStates()
{
    const int toolId = activeToolId_;
    if (selectToolButton_) selectToolButton_->setToggleState(toolId == 1, juce::dontSendNotification);
    if (timeToolButton_) timeToolButton_->setToggleState(toolId == 5 && experimentalFeaturesEnabled_, juce::dontSendNotification);
    // OpenDyne 工具
    if (volumeEnvelopeToolButton_) volumeEnvelopeToolButton_->setToggleState(toolId == 7, juce::dontSendNotification);
    if (scissorsToolButton_) scissorsToolButton_->setToggleState(toolId == 8, juce::dontSendNotification);
    if (eqToolButton_) eqToolButton_->setToggleState(toolId == 11, juce::dontSendNotification);
    // 分组按钮：任一成员为活动工具时该组为 toggle 状态
    if (pitchGroupButton_) pitchGroupButton_->setToggleState(pitchGroupButton_->containsTool(toolId), juce::dontSendNotification);
    if (drawGroupButton_)  drawGroupButton_->setToggleState(drawGroupButton_->containsTool(toolId), juce::dontSendNotification);
}

void ParameterPanel::handleGroupButtonClick(GroupToolButton& group)
{
    // 长按 / 特殊手势消费：JUCE 在 mouseUp 时仍会触发 clicked，此处吞掉该次点击
    const bool suppressed = group.consumeSuppressedClick();

    // radio auto-toggle 在本次点击中可能已改变状态，先统一重同步回正确状态
    syncToolToggleStates();

    if (suppressed)
        return;

    // 分组已是当前活动工具：确保 flyout 展开（hover 冷却期可能阻止了自动展开），不做其他切换
    if (group.containsTool(activeToolId_))
    {
        group.openFlyout();
        return;
    }

    // 1-click 快切：直接选中该组 remembered 子工具。
    // radio auto-toggle 已先行切到正确视觉状态，这里同步面板状态并通知上层。
    activeToolId_ = static_cast<int>(group.getRememberedTool());
    syncToolToggleStates();
    onToolClicked(static_cast<int>(group.getRememberedTool()));
}

void ParameterPanel::setExperimentalFeaturesEnabled(bool enabled)
{
    if (experimentalFeaturesEnabled_ == enabled) {
        return;
    }

    experimentalFeaturesEnabled_ = enabled;
    if (timeToolButton_ != nullptr) {
        if (!enabled) {
            timeToolButton_->setToggleState(false, juce::dontSendNotification);
            timeToolButton_->setBounds({});
        }
        timeToolButton_->setVisible(enabled);
    }
    toolStrip_.resized();
}

void ParameterPanel::setOpenDyneMode(bool enabled, bool mixEnabled)
{
    mixEnabled = enabled && mixEnabled;
    if (openDyneMode_ == enabled && openDyneMixEnabled_ == mixEnabled) {
        return;
    }

    openDyneMode_ = enabled;
    openDyneMixEnabled_ = mixEnabled;

    // Draw 组成员随模式 / mix 变化：remembered 工具不在新成员列表时回退该模式默认
    // （OpenTune 默认 DrawNote，OpenDyne 默认 HandDraw）
    if (drawGroupButton_)
        drawGroupButton_->setMembers(drawGroupMembers(enabled, mixEnabled),
                                     enabled ? ToolId::HandDraw : ToolId::DrawNote);

    // Select 与 AUTO 在两种布局均保留，恒可见；Draw 组两种模式均可见
    if (drawGroupButton_)    drawGroupButton_->setVisible(true);

    // Pitch 组仅 OpenDyne 可见；VolumeEnvelope/Scissors 保持独立按钮
    if (pitchGroupButton_)             pitchGroupButton_->setVisible(enabled);
    if (volumeEnvelopeToolButton_)     volumeEnvelopeToolButton_->setVisible(enabled);
    if (scissorsToolButton_)           scissorsToolButton_->setVisible(enabled);
    pitchGridSelector_.setVisible(enabled);

    // Time 在两种模式均仅受 experimental 开关控制
    if (timeToolButton_)
        timeToolButton_->setVisible(experimentalFeaturesEnabled_);

    // Select tooltip 的快捷键随 scheme 切换（OpenDyne F1 / OpenTune 3）
    refreshLocalizedText();
    syncToolToggleStates();
    toolStrip_.resized();
}

void ParameterPanel::setAutoButtonPresentation(const AutoButtonPresentation& presentation)
{
    autoButtonPresentation_ = presentation;
    if (autoTuneToolButton_ == nullptr) {
        return;
    }

    // OpenTune（CorrectedF0Primary）显示 AUTO；OpenDyne（NotesPrimary）显示 SNAP。
    // setOpenDyneMode → refreshLocalizedText → setAutoButtonPresentation 自动同步。
    autoTuneToolButton_->setTextIcon(openDyneMode_ ? "SNAP" : "AUTO");
    autoTuneToolButton_->setTooltip(buildAutoButtonTooltip(autoButtonPresentation_));
}

// Getters and Setters

void ParameterPanel::setRetuneSpeed(float speed)
{
    retuneSpeedSlider_.setValue(speed, juce::dontSendNotification);
}

float ParameterPanel::getRetuneSpeed() const
{
    return static_cast<float>(retuneSpeedSlider_.getValue());
}

void ParameterPanel::setVibratoDepth(float value)
{
    vibratoDepthSlider_.setValue(value, juce::dontSendNotification);
}

float ParameterPanel::getVibratoDepth() const
{
    return static_cast<float>(vibratoDepthSlider_.getValue());
}

void ParameterPanel::setVibratoRate(float value)
{
    vibratoRateSlider_.setValue(value, juce::dontSendNotification);
}

void ParameterPanel::setNotePitchControls(bool enabled, float flexTuneCents, float humanize)
{
    flexTuneSlider_.setEnabled(enabled);
    humanizeSlider_.setEnabled(enabled);
    flexTuneSlider_.setValue(flexTuneCents, juce::dontSendNotification);
    humanizeSlider_.setValue(humanize * 100.0f, juce::dontSendNotification);
}

void ParameterPanel::commitPendingEdits()
{
    retuneSpeedSlider_.commitPending();
    flexTuneSlider_.commitPending();
    humanizeSlider_.commitPending();
    vibratoDepthSlider_.commitPending();
    vibratoRateSlider_.commitPending();
    noteSplitSlider_.commitPending();
}

void ParameterPanel::cancelPendingEdits()
{
    retuneSpeedSlider_.cancelPending();
    flexTuneSlider_.cancelPending();
    humanizeSlider_.cancelPending();
    vibratoDepthSlider_.cancelPending();
    vibratoRateSlider_.cancelPending();
    noteSplitSlider_.cancelPending();
}

float ParameterPanel::getVibratoRate() const
{
    return static_cast<float>(vibratoRateSlider_.getValue());
}

juce::Component* ParameterPanel::getToolComponent(ToolId tool)
{
    switch (tool)
    {
        case ToolId::AutoTune: return autoTuneToolButton_.get();
        case ToolId::Select: return selectToolButton_.get();
        // 分组成员映射到所属分组按钮（demo tour / 测试依然拿到有效可见组件）
        case ToolId::DrawNote:
        case ToolId::LineAnchor:
        case ToolId::HandDraw:
        case ToolId::Eraser: return drawGroupButton_.get();
        case ToolId::Pitch:
        case ToolId::PitchModulation:
        case ToolId::PitchDrift:
        case ToolId::PitchTransition: return pitchGroupButton_.get();
        case ToolId::TimeTool: return timeToolButton_.get();
        case ToolId::VolumeEnvelope: return volumeEnvelopeToolButton_.get();
        case ToolId::Scissors: return scissorsToolButton_.get();
        case ToolId::Eq: return eqToolButton_.get();
    }
    return nullptr;
}

juce::Component& ParameterPanel::getRetuneSpeedControl() { return retuneSpeedSlider_; }
juce::Component& ParameterPanel::getVibratoDepthControl() { return vibratoDepthSlider_; }
juce::Component& ParameterPanel::getVibratoRateControl() { return vibratoRateSlider_; }
juce::Component& ParameterPanel::getPitchGridControl() { return pitchGridSelector_; }

void ParameterPanel::revealControl(juce::Component& control)
{
    if (control.getParentComponent() != &contentComponent_)
        return;

    const auto bounds = control.getBounds();
    const auto visible = viewport_.getViewArea();
    const int currentY = viewport_.getViewPositionY();
    int targetY = currentY;
    if (bounds.getY() < currentY)
        targetY = bounds.getY();
    else if (bounds.getBottom() > currentY + visible.getHeight())
        targetY = bounds.getBottom() - visible.getHeight();
    if (targetY != currentY)
        viewport_.setViewPosition(viewport_.getViewPositionX(), targetY);
}

void ParameterPanel::globalFocusChanged(juce::Component* focusedComponent)
{
    // revealControl works with direct children of the content, so climb up from
    // inner parts such as a knob value editor.
    for (auto* c = focusedComponent; c != nullptr; c = c->getParentComponent()) {
        if (c->getParentComponent() == &contentComponent_) {
            revealControl(*c);
            return;
        }
    }
}

int ParameterPanel::getContentScrollY() const { return viewport_.getViewPositionY(); }

void ParameterPanel::setContentScrollY(int y)
{
    viewport_.setViewPosition(viewport_.getViewPositionX(), y);
}

void ParameterPanel::onRetuneSpeedChanged()
{
    listeners_.call([this](Listener& l) { l.retuneSpeedChanged(static_cast<float>(retuneSpeedSlider_.getValue())); });
}

void ParameterPanel::onVibratoDepthChanged()
{
    listeners_.call([this](Listener& l) { l.vibratoDepthChanged(static_cast<float>(vibratoDepthSlider_.getValue())); });
}

void ParameterPanel::onVibratoRateChanged()
{
    listeners_.call([this](Listener& l) { l.vibratoRateChanged(static_cast<float>(vibratoRateSlider_.getValue())); });
}

void ParameterPanel::onNoteSplitChanged()
{
    listeners_.call([this](Listener& l) { l.noteSplitChanged(static_cast<float>(noteSplitSlider_.getValue())); });
}

void ParameterPanel::onToolClicked(int toolId)
{
    listeners_.call([this, toolId](Listener& l) { l.toolSelected(toolId); });
}

} // namespace OpenTune
