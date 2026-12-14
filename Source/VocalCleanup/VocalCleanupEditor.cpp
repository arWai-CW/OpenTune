#include "../Standalone/UI/PianoRollComponent.h"
#include "../Standalone/UI/PianoRoll/PianoRollTimeMap.h"
#include "../Content/ContentEditCommands.h"
#include "../Content/EditableContentSnapshot.h"
#include "../Utils/LocalizationManager.h"
#include <array>
#include <optional>

namespace OpenTune {

namespace {
constexpr std::array<float, 9> gainChoices{0, -3, -6, -10, -12, -15, -20, -24, -36};

juce::String gainLabel(float gain) { return juce::String(gain, gain == std::floor(gain) ? 0 : 1) + " dB"; }

juce::String regionName(VocalCleanup::Kind kind)
{
    return kind == VocalCleanup::Kind::Breath ? LOC_RAW("Breath") : LOC_RAW("Sibilant");
}

struct CleanupBatchControls {
    juce::Rectangle<int> breathButton;
    juce::Rectangle<int> sibilantButton;
    bool breathEnabled = false;
    bool sibilantEnabled = false;
    std::optional<float> breathGain;
    std::optional<float> sibilantGain;
};

juce::String batchGainLabel(std::optional<float> gain)
{
    if (!gain.has_value()) return LOC_RAW("Mixed");
    return gainLabel(*gain);
}
}

PianoRollComponent::CleanupLane PianoRollComponent::cleanupLane(const EditableContentSnapshot& snapshot) const
{
    CleanupLane lane;
    const auto projection = activeContentProjection();
    if (isTimeView() || contentCommands_ == nullptr || snapshot.audioBuffer == nullptr
        || snapshot.audioSampleRate < 12000.0 || !projection.isValid())
        return lane;

    const auto viewport = timeAxisRect().withTrimmedTop(rulerHeight_);
    lane.scanButton = juce::Rectangle<int>(viewport.getX() + 4, viewport.getY() + 4, 156, 22)
        .getIntersection(viewport);
    const auto coords = makeViewMapper();
    const PianoRollTimeMap map(projection, *snapshot.timeGrid, coords);
    const auto visible = viewport.withLeft(std::max(viewport.getX(), coords.timeToX(projection.timelineStartSeconds)))
        .withRight(std::min(viewport.getRight(), coords.timeToX(projection.timelineEndSeconds())));
    for (size_t i = 0; i < snapshot.vocalCleanup.size(); ++i) {
        const auto& region = snapshot.vocalCleanup[i];
        const int x = map.sourceToX(region.begin);
        const int end = map.sourceToX(region.end);
        if (end <= visible.getX() || x >= visible.getRight())
            continue;
        const auto marker = juce::Rectangle<int>(x, viewport.getY() + 30,
            std::max(5, end - x), 20).getIntersection(visible);
        if (!marker.isEmpty())
            lane.markers.emplace_back(i, marker);
    }
    return lane;
}

static CleanupBatchControls cleanupBatchControls(const EditableContentSnapshot& snapshot,
                                          const juce::Rectangle<int>& scanButton,
                                          const juce::Rectangle<int>& viewport)
{
    CleanupBatchControls controls;
    if (scanButton.isEmpty() || viewport.isEmpty())
        return controls;

    const int buttonY = scanButton.getY();
    const int buttonH = scanButton.getHeight();
    const int gap = 4;
    int nextX = scanButton.getRight() + gap;
    const int maxX = viewport.getRight() - 4;

    // 單列佈局：空間不足時縮小寬度，絕不換行（避免與下方 marker 列重疊）
    auto placeButton = [&](juce::Rectangle<int>& rect, const juce::String& label) {
        const int remaining = juce::jmax(0, maxX - nextX);
        const int textWidth = juce::roundToInt(juce::TextLayout::getStringWidth(
            juce::Font(12.0f), label));
        const int btnW = juce::jmin(remaining, juce::jmax(48, textWidth + 16));
        rect = juce::Rectangle<int>(nextX, buttonY, btnW, buttonH)
            .getIntersection(viewport);
        nextX = rect.getRight() + gap;
    };

    // 計算各類型的統一 gain 或 Mixed
    auto computeGain = [&](VocalCleanup::Kind kind) -> std::optional<float> {
        std::optional<float> result;
        bool first = true;
        for (const auto& region : snapshot.vocalCleanup) {
            if (region.kind != kind) continue;
            if (first) {
                result = region.gainDb;
                first = false;
            } else if (result.has_value() && std::abs(*result - region.gainDb) > 0.01f) {
                return std::nullopt;
            }
        }
        return result;
    };

    controls.breathGain = computeGain(VocalCleanup::Kind::Breath);
    controls.sibilantGain = computeGain(VocalCleanup::Kind::Sibilant);

    for (const auto& region : snapshot.vocalCleanup) {
        if (region.kind == VocalCleanup::Kind::Breath) controls.breathEnabled = true;
        if (region.kind == VocalCleanup::Kind::Sibilant) controls.sibilantEnabled = true;
    }

    const juce::String breathLabel = controls.breathEnabled
        ? regionName(VocalCleanup::Kind::Breath) + " " + batchGainLabel(controls.breathGain)
        : regionName(VocalCleanup::Kind::Breath);
    const juce::String sibilantLabel = controls.sibilantEnabled
        ? regionName(VocalCleanup::Kind::Sibilant) + " " + batchGainLabel(controls.sibilantGain)
        : regionName(VocalCleanup::Kind::Sibilant);

    placeButton(controls.breathButton, breathLabel);
    placeButton(controls.sibilantButton, sibilantLabel);

    return controls;
}

void PianoRollComponent::drawCleanupLane(juce::Graphics& g)
{
    const auto snapshot = readEditedSnapshot();
    if (snapshot == nullptr)
        return;
    const auto lane = cleanupLane(*snapshot);
    if (lane.scanButton.isEmpty())
        return;

    g.setFont(13.0f);
    g.setColour(juce::Colour(0xff243242));
    g.fillRoundedRectangle(lane.scanButton.toFloat(), 4.0f);
    g.setColour(juce::Colour(0xffe2edf9));
    const auto label = cleanupScanningKey_ == editedContentKey_ ? LOC_RAW("Scanning vocal cleanup…")
        : cleanupEmptyResultKey_ == editedContentKey_ && snapshot->vocalCleanup.empty()
            ? LOC_RAW("No breaths or sibilants")
            : LOC_RAW("Scan breaths & sibilants");
    g.drawFittedText(label, lane.scanButton.reduced(4, 0), juce::Justification::centred, 1);

    for (const auto& [index, bounds] : lane.markers) {
        const auto& region = snapshot->vocalCleanup[index];
        const bool breath = region.kind == VocalCleanup::Kind::Breath;
        g.setColour(juce::Colour(breath ? 0xffffbd59 : 0xff58dded));
        g.fillRoundedRectangle(bounds.toFloat(), 3.0f);
        g.setColour(juce::Colour(0xff112131));
        const auto marker = bounds.getWidth() >= 95
            ? regionName(region.kind) + " " + gainLabel(region.gainDb)
            : bounds.getWidth() >= 40 ? regionName(region.kind) : juce::String(breath ? "B" : "S");
        if (bounds.getWidth() >= 12)
            g.drawFittedText(marker, bounds.reduced(2, 0), juce::Justification::centred, 1);
    }

    // 批次調整按鈕
    const auto laneViewport = timeAxisRect().withTrimmedTop(rulerHeight_);
    const auto controls = cleanupBatchControls(*snapshot, lane.scanButton, laneViewport);
    auto drawBatchButton = [&](const juce::Rectangle<int>& rect, const juce::String& label, bool enabled) {
        if (rect.isEmpty()) return;
        g.setFont(12.0f);
        g.setColour(enabled ? juce::Colour(0xff2a3b4d) : juce::Colour(0xff3a4a5d));
        g.fillRoundedRectangle(rect.toFloat(), 4.0f);
        g.setColour(enabled ? juce::Colour(0xffe2edf9) : juce::Colour(0xff8a9aaa));
        g.drawFittedText(label, rect.reduced(4, 0), juce::Justification::centred, 1);
    };

    drawBatchButton(controls.breathButton,
        controls.breathEnabled
            ? regionName(VocalCleanup::Kind::Breath) + " " + batchGainLabel(controls.breathGain)
            : regionName(VocalCleanup::Kind::Breath),
        controls.breathEnabled);
    drawBatchButton(controls.sibilantButton,
        controls.sibilantEnabled
            ? regionName(VocalCleanup::Kind::Sibilant) + " " + batchGainLabel(controls.sibilantGain)
            : regionName(VocalCleanup::Kind::Sibilant),
        controls.sibilantEnabled);
}

bool PianoRollComponent::cleanupMouseDown(const juce::MouseEvent& e)
{
    if (e.y < rulerHeight_ + 4 || e.y >= rulerHeight_ + 50 || isTimeView())
        return false;
    const auto snapshot = readEditedSnapshot();
    if (snapshot == nullptr)
        return false;
    const auto lane = cleanupLane(*snapshot);
    if (lane.scanButton.contains(e.getPosition())) {
        if (e.getNumberOfClicks() == 1)
            scanVocalCleanup(snapshot);
        return true;
    }

    const auto controls = cleanupBatchControls(*snapshot, lane.scanButton,
        timeAxisRect().withTrimmedTop(rulerHeight_));

    auto showBatchMenu = [&](VocalCleanup::Kind kind, const juce::Rectangle<int>& buttonRect) {
        juce::PopupMenu menu;
        const auto currentGain = kind == VocalCleanup::Kind::Breath ? controls.breathGain : controls.sibilantGain;
        menu.addSectionHeader(regionName(kind) + " — " + batchGainLabel(currentGain));
        if (kind == VocalCleanup::Kind::Sibilant)
            menu.addSectionHeader(LOC_RAW("High frequencies only"));
        for (size_t i = 0; i < gainChoices.size(); ++i)
            menu.addItem(static_cast<int>(i + 1), gainLabel(gainChoices[i]), true,
                currentGain.has_value() && *currentGain == gainChoices[i]);
        const auto key = editedContentKey_;
        juce::Component::SafePointer<PianoRollComponent> safe(this);
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetScreenArea(
            localAreaToGlobal(buttonRect)), [safe, snapshot, kind, key](int item) {
                if (!safe || item <= 0 || safe->editedContentKey_ != key || !safe->contentCommands_)
                    return;
                const auto current = safe->readEditedSnapshot();
                if (!current || current->vocalCleanup != snapshot->vocalCleanup)
                    return;
                auto regions = current->vocalCleanup;
                const float newGain = gainChoices[static_cast<size_t>(item - 1)];
                bool changed = false;
                for (auto& region : regions) {
                    if (region.kind == kind && region.gainDb != newGain) {
                        region.gainDb = newGain;
                        changed = true;
                    }
                }
                if (changed && safe->contentCommands_->commitVocalCleanup(key, std::move(regions)))
                    safe->repaint();
            });
    };

    // 無區段的批次按鈕仍消耗點擊，避免誤觸下方音符編輯區
    if (e.getNumberOfClicks() == 1) {
        if (controls.breathButton.contains(e.getPosition())) {
            if (controls.breathEnabled)
                showBatchMenu(VocalCleanup::Kind::Breath, controls.breathButton);
            return true;
        }
        if (controls.sibilantButton.contains(e.getPosition())) {
            if (controls.sibilantEnabled)
                showBatchMenu(VocalCleanup::Kind::Sibilant, controls.sibilantButton);
            return true;
        }
    }

    for (const auto& [index, bounds] : lane.markers) {
        if (!bounds.contains(e.getPosition()))
            continue;
        if (e.getNumberOfClicks() > 1)
            return true;
        const auto& region = snapshot->vocalCleanup[index];
        juce::PopupMenu menu;
        menu.addSectionHeader(regionName(region.kind) + " — " + gainLabel(region.gainDb));
        if (region.kind == VocalCleanup::Kind::Sibilant)
            menu.addSectionHeader(LOC_RAW("High frequencies only"));
        for (size_t i = 0; i < gainChoices.size(); ++i)
            menu.addItem(static_cast<int>(i + 1), gainLabel(gainChoices[i]), true, region.gainDb == gainChoices[i]);
        const auto key = editedContentKey_;
        juce::Component::SafePointer<PianoRollComponent> safe(this);
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetScreenArea(
            localAreaToGlobal(bounds)), [safe, snapshot, index, key](int item) {
                if (!safe || item <= 0 || safe->editedContentKey_ != key || !safe->contentCommands_)
                    return;
                const auto current = safe->readEditedSnapshot();
                if (!current || current->vocalCleanup != snapshot->vocalCleanup)
                    return;
                auto regions = current->vocalCleanup;
                regions[index].gainDb = gainChoices[static_cast<size_t>(item - 1)];
                if (safe->contentCommands_->commitVocalCleanup(key, std::move(regions)))
                    safe->repaint();
            });
        return true;
    }
    return false;
}

void PianoRollComponent::scanVocalCleanup(std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    if (cleanupScanningKey_.isValid())
        return;
    if (!cleanupWorker_)
        cleanupWorker_ = std::make_unique<juce::ThreadPool>(1);
    const auto key = editedContentKey_;
    cleanupScanningKey_ = key;
    repaint();
    juce::Component::SafePointer<PianoRollComponent> safe(this);
    cleanupWorker_->addJob([safe, key, snapshot = std::move(snapshot)] {
        const auto* job = juce::ThreadPoolJob::getCurrentThreadPoolJob();
        const auto cancelled = [job] { return job != nullptr && job->shouldExit(); };
        const auto& audio = *snapshot->audioBuffer;
        const int count = audio.getNumSamples();
        VocalCleanup::Regions regions;
        if (audio.getNumChannels() > 0 && count > 0) {
            int channel = 0;
            float peak = 0.0f;
            for (int i = 0; i < audio.getNumChannels(); ++i) {
                const float rms = audio.getRMSLevel(i, 0, count);
                if (rms > peak) {
                    channel = i;
                    peak = rms;
                }
            }
            const float* input = audio.getReadPointer(channel);
            regions = VocalCleanup::detect(count, snapshot->audioSampleRate,
                                             [input](int sample) { return input[sample]; }, cancelled);
        }
        if (cancelled())
            return;
        juce::MessageManager::callAsync([safe, key, snapshot, regions = std::move(regions)]() mutable {
            if (!safe)
                return;
            safe->cleanupScanningKey_ = {};
            safe->repaint();
            const auto current = safe->readSnapshotFor(key);
            if (!safe->contentCommands_ || !current || current->audioBuffer != snapshot->audioBuffer
                || current->vocalCleanup != snapshot->vocalCleanup)
                return;
            safe->cleanupEmptyResultKey_ = regions.empty() ? key : ContentKey{};
            auto previous = current->vocalCleanup.begin();
            for (auto& region : regions) {
                while (previous != current->vocalCleanup.end() && previous->end <= region.begin)
                    ++previous;
                if (previous != current->vocalCleanup.end() && previous->kind == region.kind
                    && previous->begin < region.end)
                    region.gainDb = previous->gainDb;
            }
            safe->contentCommands_->commitVocalCleanup(key, std::move(regions));
        });
    });
}

void PianoRollComponent::drawCleanupBackground(juce::Graphics& g)
{
    const auto snapshot = readEditedSnapshot();
    if (snapshot == nullptr || snapshot->vocalCleanup.empty())
        return;

    const auto projection = activeContentProjection();
    if (!projection.isValid())
        return;

    // 染色範圍：content 區域（timeAxisRect 扣掉頂部 ruler，已排除 piano keys 與水平捲軸）
    const auto contentRect = timeAxisRect().withTrimmedTop(rulerHeight_);
    if (contentRect.isEmpty())
        return;
    const int contentLeft = contentRect.getX();
    const int contentTop = contentRect.getY();
    const int contentRight = contentRect.getRight();
    const int contentBottom = contentRect.getBottom();

    juce::Graphics::ScopedSaveState ss(g);
    g.reduceClipRegion(contentRect);

    const auto coords = makeViewMapper();
    const PianoRollTimeMap map(projection, *snapshot->timeGrid, coords);

    for (const auto& region : snapshot->vocalCleanup) {
        const bool breath = region.kind == VocalCleanup::Kind::Breath;
        const juce::Colour baseColour(breath ? 0xffffbd59 : 0xff58dded);

        const int x1 = map.sourceToX(region.begin);
        const int x2 = map.sourceToX(region.end);
        if (x2 <= contentLeft || x1 >= contentRight)
            continue;

        const int drawX = juce::jmax(x1, contentLeft);
        const int drawRight = juce::jmin(x2, contentRight);
        if (drawRight <= drawX)
            continue;

        // 根據 gainDb 調整透明度：gainDb == 0 時最淡，有衰減時略微加深
        const float gain = region.gainDb;
        float alpha;
        if (gain == 0.0f) {
            alpha = 0.08f; // 無衰減：極淡
        } else if (gain > -6.0f) {
            alpha = 0.12f; // 輕微衰減
        } else if (gain > -15.0f) {
            alpha = 0.16f; // 中等衰減
        } else {
            alpha = 0.20f; // 重度衰減
        }

        // 填充整個 content 高度
        g.setColour(baseColour.withAlpha(alpha));
        g.fillRect(static_cast<float>(drawX), static_cast<float>(contentTop),
                   static_cast<float>(drawRight - drawX),
                   static_cast<float>(contentBottom - contentTop));

        // 頂部細線標記，增強辨識度
        g.setColour(baseColour.withAlpha(0.35f));
        g.fillRect(static_cast<float>(drawX), static_cast<float>(contentTop),
                   static_cast<float>(drawRight - drawX), 2.0f);

        // 左右邊界細線
        g.setColour(baseColour.withAlpha(0.20f));
        g.fillRect(static_cast<float>(drawX), static_cast<float>(contentTop), 1.0f,
                   static_cast<float>(contentBottom - contentTop));
        g.fillRect(static_cast<float>(drawRight - 1), static_cast<float>(contentTop), 1.0f,
                   static_cast<float>(contentBottom - contentTop));
    }
}

} // namespace OpenTune
