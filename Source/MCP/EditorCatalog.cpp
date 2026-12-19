#include "EditorService.h"
#include "EditTools.h"
#include "PluginProcessor.h"

#include <stdexcept>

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
    catalog.contentEpoch = processor.getContentTransientEpoch();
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
                    std::move(content), {}, placement.contentKey});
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
        catalog.contentEpoch = processor.getContentTransientEpoch();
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
                        std::move(content), std::move(curve), region.contentKey});
                }
            }
        }
        return catalog;
    }
#endif
    Catalog catalog{"capture", {}, {}};
    catalog.contentEpoch = processor.getContentTransientEpoch();
    const juce::String trackId = "capture-track";
    catalog.tracks.push_back({trackId, "Capture"});
    if (const auto* session = processor.getCaptureSession())
        for (const auto& segment : session->listSegments())
            if (segment.durationSeconds > 0)
                catalog.clips.push_back({identifier("capture-", segment.contentKey.objectId), trackId, "Capture",
                    {segment.T_start, segment.durationSeconds, 0, segment.durationSeconds},
                    processor.getContentSnapshot(segment.contentKey), {}, segment.contentKey});
    return catalog;
}
#endif

juce::var applyEditorNoteEdits(OpenTuneAudioProcessor& processor, Catalog catalog, const juce::var& args,
                              float defaultRetuneSpeed, bool shiftManualWithPitchMoves)
{
    const auto* manager = juce::MessageManager::getInstanceWithoutCreating();
    const auto commands = processor.getContentCommands();
    if (!manager || !manager->isThisTheMessageThread() || !commands)
        throw std::invalid_argument("OpenTune cannot edit notes right now");
    return editNotes(std::move(catalog), args, defaultRetuneSpeed, shiftManualWithPitchMoves,
        [&](ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
            const std::vector<F0FrameRange>& writes, std::vector<NoteRangeSeconds> ranges,
            const juce::String& description) -> ContentCommitSnapshot {
            auto result = commands->commitNotesAndSegmentsUndoableInRanges(
                key, std::move(notes), std::move(segments), writes, std::move(ranges), description);
            return result.undoAction ? std::move(result.snapshot) : nullptr;
        });
}

} // namespace OpenTune::MCP
