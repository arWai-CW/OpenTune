#include "EditorService.h"
#include "PluginProcessor.h"

#if JucePlugin_Build_Standalone
#include "StandaloneArrangement.h"
#else
#include "Plugin/Capture/CaptureSession.h"
#if JucePlugin_Enable_ARA
#include "ARA/OpenTuneDocumentController.h"
#include "Reference/ReferenceEditor.h"
#endif
#endif

namespace OpenTune::MCP {
namespace {

juce::String identifier(const char* prefix, uint64_t value)
{
    return prefix + juce::String(static_cast<juce::uint64>(value));
}

} // namespace

#if JucePlugin_Build_Standalone
Catalog standaloneCatalog(OpenTuneAudioProcessor& processor)
{
    Catalog catalog{"standalone", {}, {}};
    if (const auto* arrangement = processor.getStandaloneArrangement())
        for (int track = 0; track < arrangement->getVisibleTrackCount(); ++track) {
            const auto trackId = identifier("track-", arrangement->getTrackIdentity(track));
            catalog.tracks.push_back({trackId, "Track " + juce::String(track + 1)});
            const auto count = arrangement->getNumPlacements(track);
            for (int index = 0; index < count; ++index) {
                StandaloneArrangement::Placement placement;
                if (!arrangement->getPlacementByIndex(track, index, placement) || !placement.isValid())
                    continue;
                auto content = processor.getContentSnapshot(placement.contentKey);
                const auto start = content && content->timeGrid ? content->timeGrid->tauForward(placement.clipInSeconds)
                                                               : placement.clipInSeconds;
                catalog.clips.push_back({identifier("clip-", placement.placementId), trackId, placement.name,
                    {placement.timelineStartSeconds, placement.durationSeconds, start, placement.durationSeconds},
                    std::move(content), {}});
            }
        }
    return catalog;
}
#else
std::optional<Catalog> pluginCatalog(OpenTuneAudioProcessor& processor,
                                    [[maybe_unused]] const PluginUI::ReferenceEditor* reference)
{
#if JucePlugin_Enable_ARA
    if (auto* controller = processor.getDocumentController()) {
        if (controller->getDocumentController()->isHostEditingDocument())
            return std::nullopt;
        Catalog catalog{"ara", {}, {}};
        if (auto* document = controller->getDocument()) {
            int index = 0;
            for (auto* track : document->getRegionSequences()) {
                const auto trackId = identifier("track-", ++index);
                const bool selected = reference && reference->selectedPitchReferenceTrack() == track;
                catalog.tracks.push_back({trackId, juce::String::fromUTF8(track->getName()), selected});
                for (const auto& region : controller->getPlaybackRegionProjectionsFor(track->getPlaybackRegions())) {
                    auto projection = region.contentProjection;
                    if (!projection.isValid())
                        projection = {region.startInPlaybackTime, region.durationInPlaybackTime,
                                      0, region.durationInPlaybackTime};
                    if (!projection.isValid() || !region.playbackRegion)
                        continue;
                    auto content = controller->readContentSnapshot(region.contentKey);
                    auto curve = selected && content
                        ? reference->readMcpReferenceCurve(region.contentKey, *content, region.contentProjection)
                        : nullptr;
                    catalog.clips.push_back({identifier("region-", region.regionId), trackId,
                        juce::String::fromUTF8(region.playbackRegion->getName()), projection,
                        std::move(content), std::move(curve)});
                }
            }
        }
        return catalog;
    }
#endif
    Catalog catalog{"capture", {}, {}};
    const juce::String trackId = "capture-track";
    catalog.tracks.push_back({trackId, "Capture"});
    if (const auto* session = processor.getCaptureSession())
        for (const auto& segment : session->listSegments())
            if (segment.durationSeconds > 0)
                catalog.clips.push_back({identifier("capture-", segment.contentKey.objectId), trackId, "Capture",
                    {segment.T_start, segment.durationSeconds, 0, segment.durationSeconds},
                    processor.getContentSnapshot(segment.contentKey), {}});
    return catalog;
}
#endif

} // namespace OpenTune::MCP
