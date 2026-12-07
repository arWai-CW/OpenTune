#include "../Standalone/UI/PianoRollComponent.h"
#include "../Standalone/UI/PianoRoll/PianoRollTimeMap.h"
#include "../Content/ContentEditCommands.h"
#include "../Content/EditableContentSnapshot.h"
#include "../Utils/LocalizationManager.h"
#include <array>

namespace OpenTune {

namespace {
constexpr std::array<float, 9> gainChoices{0, -3, -6, -10, -12, -15, -20, -24, -36};

juce::String gainLabel(float gain) { return juce::String(gain, gain == std::floor(gain) ? 0 : 1) + " dB"; }

juce::String regionName(VocalCleanup::Kind kind)
{
    return kind == VocalCleanup::Kind::Breath ? LOC_RAW("Breath") : LOC_RAW("Sibilant");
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

} // namespace OpenTune
