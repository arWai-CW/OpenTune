#include "ToolSelectionBar.h"
#include "../ToolbarIcons.h"
#include "../UIColors.h"
#include "Utils/LocalizationManager.h"
#include <algorithm>
#include <utility>

namespace OpenTune {

namespace {

juce::Path makeToolIcon(ToolId id) {
    switch (id) {
        case ToolId::Select:          return ToolbarIcons::getSelectIcon();
        case ToolId::Pitch:           return ToolbarIcons::getPitchToolIcon();
        case ToolId::PitchModulation: return ToolbarIcons::getPitchModulationToolIcon();
        case ToolId::PitchDrift:      return ToolbarIcons::getPitchDriftToolIcon();
        case ToolId::PitchTransition: return ToolbarIcons::getPitchTransitionToolIcon();
        case ToolId::VolumeEnvelope:  return ToolbarIcons::getVolumeEnvelopeToolIcon();
        case ToolId::TimeTool:        return ToolbarIcons::getTimeToolIcon();
        case ToolId::Scissors:        return ToolbarIcons::getScissorsToolIcon();
        case ToolId::Eq:              return ToolbarIcons::getEqIcon();
        case ToolId::DrawNote:       return ToolbarIcons::getDrawNoteIcon();
        case ToolId::LineAnchor:     return ToolbarIcons::getLineAnchorIcon();
        case ToolId::HandDraw:       return ToolbarIcons::getHandDrawIcon();
        case ToolId::Eraser:          return ToolbarIcons::getEraseIcon();
        default:                      return {};
    }
}

class ToolSelectionBarComponent final : public ToolSelectionBar, private juce::Timer {
public:
    // 工具按功能分組，組間以細分隔線區隔；空組/連續/首尾分隔線一律不產生。
    static int toolGroup(ToolId tool, bool openDyne)
    {
        if (openDyne) {
            switch (tool) {
                case ToolId::Select:
                case ToolId::Scissors:        return 0;
                case ToolId::Pitch:
                case ToolId::PitchModulation:
                case ToolId::PitchDrift:
                case ToolId::PitchTransition: return 1;
                case ToolId::DrawNote:
                case ToolId::LineAnchor:
                case ToolId::HandDraw:
                case ToolId::Eraser:          return 2;
                case ToolId::VolumeEnvelope:
                case ToolId::TimeTool:
                case ToolId::Eq:              return 3;
                default:                      return 3;
            }
        }
        switch (tool) {
            case ToolId::Select:    return 0;
            case ToolId::TimeTool:  return 2;
            default:                return 1;
        }
    }

    ToolSelectionBarComponent(juce::Component& owner, const std::vector<ToolMenuEntry>& entries,
                              Callbacks callbacks)
        : owner_(owner), callbacks_(std::move(callbacks))
    {
        setComponentID("pianoRollToolSelectionBar");
        const auto state = callbacks_.readToolState();
        const bool openDyne = state.openDyne;
        // 折疊成 cell：Pitch 組與 Draw 組的連續成員收合為單一 group button，
        // 其餘工具各佔一個按鈕；組間插入一條分隔線，空組/連續/首尾分隔線一律不產生。
        struct Cell {
            int group = 0;
            std::vector<const ToolMenuEntry*> members;
        };
        std::vector<Cell> cells;
        const auto isFoldGroup = [openDyne](int group) {
            return openDyne ? (group == 1 || group == 2) : (group == 1);
        };
        for (const auto& entry : entries) {
            const int group = toolGroup(entry.tool, openDyne);
            if (isFoldGroup(group) && !cells.empty() && cells.back().group == group)
                cells.back().members.push_back(&entry);
            else
                cells.push_back({group, {&entry}});
        }
        const int unit = size + gap;
        const int sepStep = separatorWidth + gap;
        const int availWidth = std::max(owner.getWidth() - 2 * pad + gap, unit);
        int x = pad;
        int y = pad;
        // 折行佈局：寬度取最長行的實際內容寬，而非視口可用寬，否則 pop-up 寬度永遠
        // 達到 getWidth()，游標位置一被 clamp 到 0 就偏離右鍵點擊位置。
        int rowWidth = 0;
        int prevCellGroup = -1;
        for (const auto& cell : cells) {
            const bool needSeparator = prevCellGroup >= 0 && cell.group != prevCellGroup;
            const int itemWidth = needSeparator ? sepStep + size : size;
            if (x + itemWidth > pad + availWidth) {
                x = pad;
                y += unit;
            }
            if (needSeparator) {
                juce::Rectangle<int> sepBounds(x, y + 4, separatorWidth, size - 8);
                separatorBounds_.push_back(sepBounds);
                x += sepStep;
            }
            prevCellGroup = cell.group;
            const bool grouped = isFoldGroup(cell.group);
            const bool isPitchGroup = openDyne && cell.group == 1;
            const ToolId displayTool = grouped
                ? resolveGroupTool(cell.members, isPitchGroup)
                : cell.members.front()->tool;
            // tooltip 顯示當前代表的子工具名稱與快捷鍵。
            juce::String tooltip;
            for (const auto* member : cell.members) {
                if (member->tool == displayTool) {
                    tooltip = member->name;
                    if (const auto shortcut = callbacks_.shortcut(*member); shortcut.isNotEmpty())
                        tooltip += "\n" + shortcut;
                    break;
                }
            }
            auto button = std::make_unique<IconButton>(displayTool, tooltip);
            const auto groupActive = std::any_of(cell.members.begin(), cell.members.end(),
                                                 [current = state.current](const auto* m) { return m->tool == current; });
            button->setToggleState(groupActive, juce::dontSendNotification);
            button->setBounds(x, y, size, size);
            if (grouped) {
                // 複製值而非指標：entries 是暫存向量，建構後即失效。
                for (const auto* member : cell.members)
                    button->groupMembers.push_back(*member);
                // 點擊永遠直接啟用記憶的子工具並關閉工具條；子工具挑選改用 hover 觸發的
                // Melodyne 式 icon flyout（見 updateHoverState），badge 僅為視覺提示。
                button->onClick = [this, raw = button.get(), isPitchGroup] {
                    choose(resolveGroupTool(raw->groupMembers, isPitchGroup));
                };
            } else {
                button->onClick = [this, tool = displayTool] { choose(tool); };
            }
            addAndMakeVisible(*button);
            buttons_.push_back(std::move(button));
            x += unit;
            rowWidth = std::max(rowWidth, x - gap);
        }
        const int width = pad + std::max(rowWidth, resetWidth);
        int height = y + size + pad;
        if (callbacks_.resetEntries) {
            // 單一精簡 Reset 按鈕：hover/點擊展開 Reset flyout 列表，不再平鋪一排文字按鈕。
            height += gap;
            auto button = std::make_unique<juce::TextButton>(LOC_RAW("Reset") + juce::String::fromUTF8(" \xE2\x96\xB8"));
            button->setBounds(pad, height, resetWidth, size);
            button->setTooltip(LOC_RAW("Reset"));
            // 點擊切換 Reset flyout（hover 已開時第一次點擊收起），絕不空手關閉工具條。
            button->onClick = [this] { onResetButtonClicked(); };
            addAndMakeVisible(*button);
            resetButton_ = button.get();
            buttons_.push_back(std::move(button));
            height += size + pad;
        }
        setSize(width, height);
        juce::Desktop::getInstance().addGlobalMouseListener(this);
        startTimerHz(25);   // hover 狀態機輪詢（40ms tick，含 60ms 開啟去抖）
    }

    ~ToolSelectionBarComponent() override
    {
        // flyout 掛在 owner 上而非本元件，必須在此一併銷毀（dismissToolPopup 只 reset 工具條）。
        stopTimer();
        closeGroupFlyout();
        closeResetFlyout();
        juce::Desktop::getInstance().removeGlobalMouseListener(this);
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        if (e.eventComponent == &owner_ && e.mods.isPopupMenu())
            return;
        // 作用中的 flyout 視為工具條內部：點擊 flyout 項目絕不能先觸發整條關閉，
        // 否則項目的 click handler 會隨工具條一起被銷毀而從不執行。
        const auto insideFlyout = [this](juce::Component* c) {
            if (c == nullptr)
                return false;
            if (groupFlyout_ != nullptr
                && (c == groupFlyout_.get() || groupFlyout_->isParentOf(c)))
                return true;
            return resetFlyout_ != nullptr
                && (c == resetFlyout_.get() || resetFlyout_->isParentOf(c));
        };
        if (e.eventComponent != this && !isParentOf(e.eventComponent) && !insideFlyout(e.eventComponent)) {
            const auto dismiss = callbacks_.dismiss;
            dismiss();
        }
    }

    // position 為 owner（PianoRollComponent）座標；拖曳期間滑鼠事件被 owner 捕獲，
    // 因此 hover/釋放的 hit-test 全部由這裡與 timer 的座標輪詢負責。
    void drag(juce::Point<int> ownerPosition, bool moved) override
    {
        dragging_ = true;
        moved_ |= moved;
        lastDragPos_ = ownerPosition;
        updateHoverState();
    }

    void release(juce::Point<int> ownerPosition, bool moved) override
    {
        dragging_ = false;
        lastDragPos_ = ownerPosition;
        updateHoverState();

        // flyout 優先命中：拖入 icon flyout 後釋放選取該子工具；
        // 拖入 Reset flyout 後釋放直接執行該 reset 項目（兩者都收乾淨）。
        if (groupFlyout_ != nullptr)
            if (const auto tool = groupFlyout_->toolAt(ownerPosition)) {
                choose(*tool);
                return;
            }
        if (resetFlyout_ != nullptr)
            if (const int row = resetFlyout_->rowAt(ownerPosition); row >= 0) {
                resetFlyout_->triggerRow(row);
                return;
            }

        const auto barLocal = ownerPosition - getPosition();
        if (auto* button = moved_ || moved ? buttonAt(barLocal) : nullptr) {
            // 釋放在 Reset 按鈕上：列表已由拖入時開啟，保持展開不做動作。
            if (button != resetButton_) {
                // 右鍵拖放釋放永遠直接啟用記憶的子工具並關閉工具條（保持單一手勢快速操作），
                // 即使釋放在 badge 或已使用中的 group button 上也不開 flyout。
                if (auto* iconButton = dynamic_cast<IconButton*>(button);
                    iconButton != nullptr && !iconButton->groupMembers.empty()) {
                    const auto first = iconButton->groupMembers.front().tool;
                    const bool isPitchGroup = first == ToolId::Pitch;
                    choose(resolveGroupTool(iconButton->groupMembers, isPitchGroup));
                    return;
                }
                const auto action = button->onClick;
                action();
                return;
            }
        }
        highlight(barLocal);
    }

    void paint(juce::Graphics& g) override
    {
        const auto bounds = getLocalBounds().toFloat();
        const auto& style = UIColors::currentThemeStyle();
        const auto radius = style.controlRadius;
        g.setColour(juce::Colours::black.withAlpha(style.shadowAlpha * 0.5f));
        g.fillRoundedRectangle(bounds.translated(0, 2).expanded(0, 2), radius + 2.0f);
        if (UIColors::currentThemeId() == ThemeId::Overdose) {
            g.setGradientFill(juce::ColourGradient(
                UIColors::backgroundDark.brighter(0.06f), bounds.getX(), bounds.getY(),
                UIColors::backgroundDark.darker(0.08f), bounds.getX(), bounds.getBottom(), false));
        } else {
            g.setColour(UIColors::backgroundDark);
        }
        g.fillRoundedRectangle(bounds, radius);
        // 工具組間的分隔線。
        g.setColour(UIColors::textSecondary.withAlpha(0.35f));
        for (const auto& sep : separatorBounds_)
            g.fillRect(sep);
        g.setColour(UIColors::panelBorder.withAlpha(0.1f));
        g.drawLine(bounds.getX() + radius, bounds.getY() + 0.5f,
                   bounds.getRight() - radius, bounds.getY() + 0.5f, 1.0f);
    }

private:
    class IconButton final : public juce::Button {
    public:
        IconButton(ToolId tool, const juce::String& tooltip)
            : juce::Button(tooltip), tool_(tool), icon_(makeToolIcon(tool))
        {
            setTooltip(tooltip);
            setClickingTogglesState(false);
        }
        // group button：非空 groupMembers 表示此按鈕代表一組子工具，右下角繪製箭頭 badge。
        std::vector<ToolMenuEntry> groupMembers;
        ToolId displayTool() const noexcept { return tool_; }
        static constexpr int badgeSize = 12;
        juce::Rectangle<int> badgeArea() const
        {
            const auto bounds = getLocalBounds();
            return {bounds.getRight() - badgeSize, bounds.getBottom() - badgeSize, badgeSize, badgeSize};
        }
        void paintButton(juce::Graphics& g, bool highlighted, bool) override
        {
            const auto bounds = getLocalBounds().toFloat().reduced(1.0f);
            const bool active = getToggleState();
            const auto themeId = UIColors::currentThemeId();
            const auto radius = UIColors::currentThemeStyle().controlRadius;
            if (active) {
                if (themeId == ThemeId::Overdose) {
                    juce::ColourGradient fill(juce::Colour(0xFFFFFAFE), bounds.getX(), bounds.getY(),
                                               juce::Colour(0xFFD80050), bounds.getX(), bounds.getBottom(), false);
                    fill.addColour(0.35f, juce::Colour(0xFFFFA0E8));
                    g.setGradientFill(fill);
                } else {
                    g.setColour(UIColors::accent.withAlpha(0.85f));
                }
                g.fillRoundedRectangle(bounds, radius);
            }
            if (highlighted) {
                g.setColour(juce::Colours::white.withAlpha(0.22f));
                g.fillRoundedRectangle(bounds, radius);
            }
            auto iconColor = active ? juce::Colours::white : UIColors::textPrimary;
            if (themeId == ThemeId::Overdose && !active)
                iconColor = juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.85f);
            if (tool_ == ToolId::Eraser) {
                const auto iconSize = bounds.getWidth() * 0.55f;
                ToolbarIcons::drawIcon(g, icon_, bounds.withSizeKeepingCentre(iconSize, iconSize), iconColor);
            } else {
                ToolbarIcons::drawToolButtonIcon(g, icon_, getLocalBounds().toFloat(), iconColor);
            }
            // group button 的右下角箭頭 badge：低調的小三角形，提示可開子工具選單。
            if (!groupMembers.empty()) {
                const auto badge = badgeArea().toFloat();
                juce::Path triangle;
                triangle.addTriangle(badge.getX() + 2.0f, badge.getBottom() - 1.0f,
                                     badge.getRight() - 1.0f, badge.getY() + 2.0f,
                                     badge.getRight() - 1.0f, badge.getBottom() - 1.0f);
                g.setColour(iconColor.withMultipliedAlpha(0.7f));
                g.fillPath(triangle);
            }
        }
    private:
        ToolId tool_;
        juce::Path icon_;
    };

    juce::Button* buttonAt(juce::Point<int> position) const
    {
        for (const auto& button : buttons_)
            if (button->getBounds().contains(position))
                return button.get();
        return nullptr;
    }

    void highlight(juce::Point<int> position)
    {
        auto* hovered = buttonAt(position);
        for (const auto& button : buttons_)
            button->setState(button.get() == hovered ? juce::Button::buttonOver : juce::Button::buttonNormal);
    }

    // 決定 group button 代表哪個子工具：優先使用者記憶值，其次模式預設，最後第一個可用成員。
    template <typename Member>
    ToolId resolveGroupTool(const std::vector<Member>& members, bool pitchGroup) const
    {
        const auto contains = [&members](ToolId tool) {
            return std::any_of(members.begin(), members.end(),
                               [tool](const Member& m) { return memberTool(m) == tool; });
        };
        const auto state = callbacks_.readToolState();
        if (pitchGroup) {
            if (contains(state.rememberedPitch))
                return state.rememberedPitch;
            if (contains(ToolId::Pitch))
                return ToolId::Pitch;
        } else {
            // 記憶值僅採用當前可用的成員（allowsTuneDrawingTools() 關閉時 DrawNote/LineAnchor 不在組內）。
            if (state.rememberedDraw.has_value() && contains(*state.rememberedDraw))
                return *state.rememberedDraw;
            // 模式預設：OpenTune 為 DrawNote（混音關閉時不可用），OpenDyne 為 HandDraw。
            if (!state.openDyne && contains(ToolId::DrawNote))
                return ToolId::DrawNote;
            if (contains(ToolId::HandDraw))
                return ToolId::HandDraw;
        }
        return members.empty() ? ToolId::Select : memberTool(members.front());
    }
    void choose(ToolId tool)
    {
        const auto selectTool = callbacks_.selectTool;
        selectTool(tool);
    }

    // 與工具條相同的浮層外觀（陰影 + 圓角底色 + 頂緣亮線），供兩種 flyout 共用。
    static void paintPopupChrome(juce::Graphics& g, const juce::Rectangle<float>& bounds)
    {
        const auto& style = UIColors::currentThemeStyle();
        const auto radius = style.controlRadius;
        g.setColour(juce::Colours::black.withAlpha(style.shadowAlpha * 0.5f));
        g.fillRoundedRectangle(bounds.translated(0, 2).expanded(0, 2), radius + 2.0f);
        if (UIColors::currentThemeId() == ThemeId::Overdose) {
            g.setGradientFill(juce::ColourGradient(
                UIColors::backgroundDark.brighter(0.06f), bounds.getX(), bounds.getY(),
                UIColors::backgroundDark.darker(0.08f), bounds.getX(), bounds.getBottom(), false));
        } else {
            g.setColour(UIColors::backgroundDark);
        }
        g.fillRoundedRectangle(bounds, radius);
        g.setColour(UIColors::panelBorder.withAlpha(0.1f));
        g.drawLine(bounds.getX() + radius, bounds.getY() + 0.5f,
                   bounds.getRight() - radius, bounds.getY() + 0.5f, 1.0f);
    }

    // Melodyne 式 icon flyout：掛在 owner（PianoRollComponent）上，不受工具條邊界裁切。
    // 垂直 icon 條，沿用 IconButton 外觀與使用中高亮；點擊子工具直接 choose()。
    class GroupFlyout final : public juce::Component {
    public:
        GroupFlyout(ToolSelectionBarComponent& bar, const std::vector<ToolMenuEntry>& members)
        {
            setComponentID("pianoRollToolGroupFlyout");
            int y = flyoutPad;
            for (const auto& member : members) {
                juce::String tooltip = member.name;
                if (const auto shortcut = bar.callbacks_.shortcut(member); shortcut.isNotEmpty())
                    tooltip += "\n" + shortcut;
                auto button = std::make_unique<IconButton>(member.tool, tooltip);
                button->setToggleState(member.tool == bar.callbacks_.readToolState().current, juce::dontSendNotification);
                button->setBounds(flyoutPad, y, size, size);
                const auto tool = member.tool;
                button->onClick = [&bar, tool] { bar.choose(tool); };
                addAndMakeVisible(*button);
                buttons_.push_back(std::move(button));
                y += size + gap;
            }
            setSize(size + 2 * flyoutPad, y - gap + flyoutPad);
        }

        void paint(juce::Graphics& g) override
        {
            paintPopupChrome(g, getLocalBounds().toFloat());
        }

        // position 為 owner 座標；回傳命中按鈕的工具，未命中回 nullopt。
        std::optional<ToolId> toolAt(juce::Point<int> ownerPosition) const
        {
            if (!getBounds().contains(ownerPosition))
                return std::nullopt;
            const auto local = ownerPosition - getPosition();
            for (const auto& button : buttons_)
                if (button->getBounds().contains(local))
                    return button->displayTool();
            return std::nullopt;
        }

        // 拖曳期間按鈕收不到 hover 事件，由外部手動同步高亮；非拖曳時交由按鈕自行處理。
        void highlightAt(juce::Point<int> ownerPosition)
        {
            const auto hit = toolAt(ownerPosition);
            for (const auto& button : buttons_)
                button->setState(hit.has_value() && button->displayTool() == *hit
                    ? juce::Button::buttonOver : juce::Button::buttonNormal);
        }

        void clearHover()
        {
            for (const auto& button : buttons_)
                button->setState(juce::Button::buttonNormal);
        }

    private:
        std::vector<std::unique_ptr<IconButton>> buttons_;
    };

    // Reset flyout：七個 reset 項目的文字列表，外觀對齊工具條/圖示浮層；
    // hover 高亮列，點擊列執行 resetNotes 後連同工具條一起收乾淨。
    class ResetFlyout final : public juce::Component {
    public:
        explicit ResetFlyout(std::vector<ResetMenuEntry> entries)
            : entries_(std::move(entries))
        {
            setComponentID("pianoRollResetFlyout");
            int textWidth = 0;
            for (const auto& entry : entries_)
                textWidth = std::max(textWidth,
                    juce::roundToInt(juce::TextLayout::getStringWidth(font, entry.label)));
            setSize(textWidth + 2 * rowPadX,
                    static_cast<int>(entries_.size()) * rowHeight + 2 * flyoutPad);
        }

        void paint(juce::Graphics& g) override
        {
            paintPopupChrome(g, getLocalBounds().toFloat());
            for (int row = 0; row < static_cast<int>(entries_.size()); ++row) {
                const auto rowBounds = juce::Rectangle<int>(flyoutPad / 2, flyoutPad + row * rowHeight,
                                                            getWidth() - flyoutPad, rowHeight).toFloat();
                if (row == hoverRow_) {
                    g.setColour(juce::Colours::white.withAlpha(0.22f));
                    g.fillRoundedRectangle(rowBounds, UIColors::currentThemeStyle().controlRadius);
                }
                g.setColour(UIColors::textPrimary);
                g.setFont(font);
                g.drawText(entries_[static_cast<size_t>(row)].label,
                           rowBounds.reduced(rowPadX - flyoutPad / 2.0f, 0.0f),
                           juce::Justification::centredLeft);
            }
        }

        // position 為 owner 座標；回傳命中列索引（未命中 -1）。
        int rowAt(juce::Point<int> ownerPosition) const
        {
            if (!getBounds().contains(ownerPosition))
                return -1;
            return rowAtLocal(ownerPosition - getPosition());
        }

        void updateHover(juce::Point<int> ownerPosition)
        {
            const int row = rowAt(ownerPosition);
            if (row != hoverRow_) {
                hoverRow_ = row;
                repaint();
            }
        }

        void clearHover()
        {
            if (hoverRow_ != -1) {
                hoverRow_ = -1;
                repaint();
            }
        }

        void mouseMove(const juce::MouseEvent& e) override
        {
            const int row = rowAtLocal(e.getPosition());
            if (row != hoverRow_) {
                hoverRow_ = row;
                repaint();
            }
        }

        void mouseExit(const juce::MouseEvent&) override { clearHover(); }

        void mouseUp(const juce::MouseEvent& e) override
        {
            if (e.mods.isLeftButtonDown())
                triggerRow(rowAtLocal(e.getPosition()));
        }

        // 先執行 resetNotes，再關閉工具條（連同本 flyout 銷毀）；倒序會讓 reset 永不執行。
        void triggerRow(int row)
        {
            if (row < 0 || row >= static_cast<int>(entries_.size()))
                return;
            const auto action = entries_[static_cast<size_t>(row)].action;
            action();
        }

    private:
        int rowAtLocal(juce::Point<int> local) const
        {
            const int row = (local.y - flyoutPad) / rowHeight;
            if (local.y < flyoutPad || row < 0 || row >= static_cast<int>(entries_.size()))
                return -1;
            return row;
        }

        static constexpr int rowHeight = 24;
        static constexpr int rowPadX = 12;
        const juce::Font font = UIColors::getUIFontExact(13.0f);
        std::vector<ResetMenuEntry> entries_;
        int hoverRow_ = -1;
    };

    // hover 狀態機：比對滑鼠目前所在（bar 按鈕 / flyout / 外部）決定 flyout 開關。
    // group button 開啟有 60ms 去抖避免快速掃過誤開；關閉有短延遲容忍移入 flyout 的過渡空隙。
    void updateHoverState()
    {
        // 右鍵拖曳期間事件被 owner 捕獲：以最近一次 drag/release 位置為準（合成事件測試不動真實滑鼠）；
        // 非拖曳 hover 才讀真實滑鼠位置。座標一律為 owner 座標：getMouseXYRelative 內部做正確的
        // screen→owner 轉換（含 Retina/宿主縮放），切勿用 getLocalPoint 手轉——螢幕座標不是 owner 區域座標，
        // 且非 static 版本轉出的是 bar 區域而非 owner 區域，兩者疊加會讓 hover hit-test 全部落空。
        const auto ownerPos = dragging_
            ? lastDragPos_
            : owner_.getMouseXYRelative();
        const auto barLocal = ownerPos - getPosition();
        // flyout 以 z-order 蓋在工具條前方且常與按鈕區重疊（group flyout 垂直跨過 Reset 列）：
        // 游標在任一 flyout 內時底層按鈕一律不得命中，否則移入 flyout 會誤觸 Reset 行而把 flyout 收掉。
        const bool shadowedByFlyout = (groupFlyout_ != nullptr && groupFlyout_->getBounds().contains(ownerPos))
            || (resetFlyout_ != nullptr && resetFlyout_->getBounds().contains(ownerPos));
        auto* hitButton = shadowedByFlyout ? nullptr : buttonAt(barLocal);
        auto* hitGroupAnchor = dynamic_cast<IconButton*>(hitButton);
        if (hitGroupAnchor != nullptr && hitGroupAnchor->groupMembers.empty())
            hitGroupAnchor = nullptr;
        const bool hitReset = hitButton != nullptr && hitButton == resetButton_;

        // 點擊收起後按住不動不再自動重開；滑離該按鈕即解除抑制。
        if (clickSuppressed_ != nullptr && hitButton != clickSuppressed_)
            clickSuppressed_ = nullptr;

        if (hitGroupAnchor != nullptr) {
            closeResetFlyout();
            if (groupFlyoutAnchor_ != hitGroupAnchor) {
                if (openCandidate_ == hitGroupAnchor) {
                    // 去抖計時在 timerCallback 到期後開啟。
                } else {
                    openCandidate_ = hitGroupAnchor;
                    openCandidateSince_ = juce::Time::getMillisecondCounter();
                }
            } else {
                openCandidate_ = nullptr;
            }
        } else if (hitReset) {
            closeGroupFlyout();
            if (resetFlyout_ == nullptr && clickSuppressed_ != resetButton_)
                openResetFlyout(false);
        } else {
            openCandidate_ = nullptr;
            const bool overGroupFlyout = groupFlyout_ != nullptr && groupFlyout_->getBounds().contains(ownerPos);
            const bool overGroupAnchor = groupFlyoutAnchor_ != nullptr
                && (groupFlyoutAnchor_->getBounds() + getPosition()).contains(ownerPos);
            const bool keepGroup = overGroupFlyout || overGroupAnchor;
            const bool overResetFlyout = resetFlyout_ != nullptr && resetFlyout_->getBounds().contains(ownerPos);
            const bool overResetButton = resetButton_ != nullptr
                && (resetButton_->getBounds() + getPosition()).contains(ownerPos);
            const bool keepReset = overResetFlyout || overResetButton;
            if (!keepGroup && groupFlyout_ != nullptr
                && (hitButton != nullptr || outsideSinceExpired()))
                closeGroupFlyout();
            if (!keepReset && resetFlyout_ != nullptr
                && (hitButton != nullptr || outsideSinceExpired()))
                closeResetFlyout();
            // 寬限計時：游標離開按鈕、工具條本體與 flyout 後才起算，跨越錨點與 flyout 間的空隙、
            // 或在工具條 padding 上停留都不收起；游標回到任一互動區（或 flyout 已關）即重置。
            const bool overAnything = hitButton != nullptr || keepGroup || keepReset
                || getBounds().contains(ownerPos)
                || (groupFlyout_ == nullptr && resetFlyout_ == nullptr);
            if (overAnything) {
                outsideSince_ = 0;
            } else if (outsideSince_ == 0) {
                outsideSince_ = juce::Time::getMillisecondCounter();
            }
        }

        // 右鍵拖曳期間滑鼠事件被 owner 捕獲，按鈕與列表自行 hover 無效，改由座標手動同步。
        if (dragging_) {
            highlight(barLocal);
            if (groupFlyout_ != nullptr)
                groupFlyout_->highlightAt(ownerPos);
            if (resetFlyout_ != nullptr)
                resetFlyout_->updateHover(ownerPos);
        }
    }

    bool outsideSinceExpired() const
    {
        return outsideSince_ != 0 && juce::Time::getMillisecondCounter() - outsideSince_ >= closeDelayMs;
    }

    void timerCallback() override
    {
        updateHoverState();
        // group button 的 60ms 去抖開啟：到期且游標仍在同一按鈕上才開。
        if (openCandidate_ != nullptr && groupFlyoutAnchor_ != openCandidate_
            && juce::Time::getMillisecondCounter() - openCandidateSince_ >= openDebounceMs) {
            const auto ownerPos = dragging_
                ? lastDragPos_
                : owner_.getMouseXYRelative();
            if (buttonAt(ownerPos - getPosition()) == openCandidate_)
                openFlyoutFor(*openCandidate_);
        }
    }

    void openFlyoutFor(IconButton& anchor)
    {
        // 互斥：開 group flyout 同時收掉 Reset flyout（反之亦然）。
        closeResetFlyout();
        auto flyout = std::make_unique<GroupFlyout>(*this, anchor.groupMembers);
        // owner 座標佈局：預設貼齊按鈕下方，下方空間不足改放上方，水平對齊按鈕左緣並收進 owner 範圍。
        const auto anchorInOwner = anchor.getBounds() + getPosition();
        const int fw = flyout->getWidth();
        const int fh = flyout->getHeight();
        int fx = juce::jlimit(0, std::max(0, owner_.getWidth() - fw), anchorInOwner.getX());
        int fy = anchorInOwner.getBottom() + 2;
        if (fy + fh > owner_.getHeight() && anchorInOwner.getY() - 2 - fh >= 0)
            fy = anchorInOwner.getY() - 2 - fh;
        fy = juce::jlimit(0, std::max(0, owner_.getHeight() - fh), fy);
        flyout->setTopLeftPosition(fx, fy);
        owner_.addAndMakeVisible(*flyout);
        flyout->toFront(false);
        groupFlyout_ = std::move(flyout);
        groupFlyoutAnchor_ = &anchor;
        openCandidate_ = nullptr;
        outsideSince_ = 0;
    }

    void openResetFlyout(bool byClick)
    {
        closeGroupFlyout();
        if (!callbacks_.resetEntries || resetButton_ == nullptr)
            return;
        resetFlyoutClickOpened_ = byClick;
        auto flyout = std::make_unique<ResetFlyout>(callbacks_.resetEntries());
        // owner 座標佈局：預設放按鈕右側（頂端對齊），右側放不下改放下方，最後收進 owner 範圍。
        const auto anchorInOwner = resetButton_->getBounds() + getPosition();
        const int fw = flyout->getWidth();
        const int fh = flyout->getHeight();
        int fx = anchorInOwner.getRight() + 2;
        int fy = anchorInOwner.getY();
        if (fx + fw > owner_.getWidth()) {
            fx = anchorInOwner.getX();
            fy = anchorInOwner.getBottom() + 2;
        }
        fx = juce::jlimit(0, std::max(0, owner_.getWidth() - fw), fx);
        fy = juce::jlimit(0, std::max(0, owner_.getHeight() - fh), fy);
        flyout->setTopLeftPosition(fx, fy);
        owner_.addAndMakeVisible(*flyout);
        flyout->toFront(false);
        resetFlyout_ = std::move(flyout);
        outsideSince_ = 0;
    }

    void closeGroupFlyout()
    {
        groupFlyout_.reset();
        groupFlyoutAnchor_ = nullptr;
    }

    void closeResetFlyout()
    {
        resetFlyout_.reset();
        resetFlyoutClickOpened_ = false;
    }

    void onResetButtonClicked()
    {
        // hover 已展開的 flyout 是使用者正要點按的目標：此時點擊絕不收起（游標就在按鈕上，
        // 收起後 hover 邏輯也理應讓它開著，來回切換只會讓選單閃現即消失）。
        // 唯有 flyout 本身是由點擊展開的（合成事件等 hover 未介入的路徑），第二次點擊才切換收起；
        // 無論哪條路徑工具條本身都保持開啟。
        if (resetFlyout_ != nullptr) {
            if (resetFlyoutClickOpened_) {
                closeResetFlyout();
                clickSuppressed_ = resetButton_;
            }
        } else {
            openResetFlyout(true);
        }
    }

    static ToolId memberTool(const ToolMenuEntry* m) noexcept { return m->tool; }
    static ToolId memberTool(const ToolMenuEntry& m) noexcept { return m.tool; }
    static constexpr int size = 32;
    static constexpr int gap = 4;
    static constexpr int pad = 6;
    static constexpr int separatorWidth = 2;
    static constexpr int resetWidth = 96;
    static constexpr int flyoutPad = 4;
    static constexpr juce::uint32 openDebounceMs = 60;
    static constexpr juce::uint32 closeDelayMs = 350;
    juce::Component& owner_;
    Callbacks callbacks_;
    std::vector<std::unique_ptr<juce::Button>> buttons_;
    std::vector<juce::Rectangle<int>> separatorBounds_;
    juce::Button* resetButton_ = nullptr;
    // hover flyout 狀態：同一時間至多一個 flyout 展開，錨點/去抖/抑制/延遲關閉各守其職。
    std::unique_ptr<GroupFlyout> groupFlyout_;
    std::unique_ptr<ResetFlyout> resetFlyout_;
    IconButton* groupFlyoutAnchor_ = nullptr;
    IconButton* openCandidate_ = nullptr;
    juce::uint32 openCandidateSince_ = 0;
    juce::Component* clickSuppressed_ = nullptr;
    bool resetFlyoutClickOpened_ = false;
    juce::uint32 outsideSince_ = 0;
    juce::Point<int> lastDragPos_;
    bool dragging_ = false;
    bool moved_ = false;
};

} // namespace

std::unique_ptr<ToolSelectionBar> ToolSelectionBar::create(juce::Component& owner,
                                                          const std::vector<ToolMenuEntry>& entries,
                                                          Callbacks callbacks)
{
    return std::make_unique<ToolSelectionBarComponent>(owner, entries, std::move(callbacks));
}

} // namespace OpenTune
