#pragma once

#include "PluginProcessor.h"
#include "ReferenceLeadIsolation.h"
#include "UI/TransportBarComponent.h"

#include <functional>
#include <map>
#include <optional>

namespace OpenTune {

class ParameterPanel;
class PianoRollComponent;
class TopBarComponent;
class TimingAlignmentPreview;

namespace PluginUI {

class ReferenceEditor : private juce::ARARegionSequenceListener, private juce::Timer
{
public:
    struct ActivePlacement
    {
        const juce::ARARegionSequence* focusedAraTrack;
        std::optional<PianoRollPlacementIdentity> activePlacementIdentity;
    };

    using ResolveScope = std::function<std::vector<juce::ARAPlaybackRegion*>()>;
    using GetEditorView = std::function<const juce::ARAEditorView*()>;
    using FocusedTrack = std::function<const juce::ARARegionSequence*()>;
    using SyncPlacement = std::function<ActivePlacement()>;

    ReferenceEditor(OpenTuneAudioProcessor&, juce::Component&, ParameterPanel&, PianoRollComponent&,
                    TopBarComponent&, ResolveScope, GetEditorView, FocusedTrack, SyncPlacement);
    ~ReferenceEditor() override;

    void extendTransportMenu(int menuIndex, juce::PopupMenu&);
    void refreshControls();
    void syncOverlay(const juce::ARARegionSequence* focusedTrack, ContentKey activeContent);
    const juce::ARARegionSequence* selectedPitchReferenceTrack() const { return pitchReferenceTrack_; }
    std::shared_ptr<const PitchCurveSnapshot> readMcpReferenceCurve(
        ContentKey, const EditableContentSnapshot&, const ContentTimelineProjection&) const;

private:
    juce::PopupMenu createPitchReferenceMenu();
    bool canAlignTimingToReference() const;
    void setPitchReferenceTrack(juce::ARARegionSequence*);
    void tuneToPitchReference();
    void moveTuneToPitchReference();
    void alignTimingToPitchReference();
    void restoreOriginalClipTiming();
    void toggleLeadIsolation();
    bool hasUsableIsolatedLead() const;
    bool focusedOnReferenceTrack() const;
    void promptForLeadModel(const juce::String&);
    void chooseLeadModel();
    bool refreshLeadModelVersion();
    void startLeadAnalysis(std::vector<ReferenceLeadIsolation::Input>, bool isolate);
    void cancelLeadAnalysis();
    void timerCallback() override;
    void didUpdateRegionSequenceProperties(juce::ARARegionSequence*) override;
    void willDestroyRegionSequence(juce::ARARegionSequence*) override;

    OpenTuneAudioProcessor& processorRef_;
    juce::Component& contentRoot_;
    ParameterPanel& parameterPanel_;
    PianoRollComponent& pianoRoll_;
    TopBarComponent& topBar_;
    ResolveScope resolveScope_;
    GetEditorView getEditorView_;
    FocusedTrack focusedTrack_;
    SyncPlacement syncPlacement_;

    UnifiedToolbarButton referenceTrackButton_, tuneToReferenceButton_, moveTuneToReferenceButton_, alignTimingButton_;
    UnifiedToolbarButton isolateLeadButton_;
    juce::ARARegionSequence* pitchReferenceTrack_ = nullptr;
    std::unique_ptr<juce::ThreadPool> timingAlignmentWorker_;
    std::unique_ptr<TimingAlignmentPreview> timingAlignmentPreview_;
    std::optional<int> lastTimingAlignmentStrength_;
    bool timingAlignmentRunning_ = false;

    struct LeadCacheEntry
    {
        std::weak_ptr<const juce::AudioBuffer<float>> buffer;
        uint64_t revision{0};
        double rate{0}, pitchOriginSeconds{0};
        std::optional<bool> harmony;
        std::shared_ptr<const PitchCurveSnapshot> isolatedPitch; // Empty curve: no voiced lead.
        bool matches(const ReferenceLeadIsolation::Input&) const;
    };
    enum class LeadAvailability
    {
        noReference,
        analyzing,
        noHarmony,
        ready
    };

    std::map<ReferenceLeadIsolation::CacheKey, LeadCacheEntry> leadCache_;
    using ReferenceNoteCache = std::map<std::pair<std::shared_ptr<const PitchCurveSnapshot>, float>, std::vector<Note>>;
    ReferenceNoteCache referenceNoteCache_;
    std::vector<ReferenceLeadIsolation::Input> harmonyInputs_;
    LeadAvailability leadAvailability_ = LeadAvailability::noReference;
    std::unique_ptr<juce::ThreadPool> leadWorker_;
    std::shared_ptr<ReferenceLeadIsolation::Run> leadRun_;
    juce::File leadModelPath_;
    ReferenceLeadIsolation::ModelVersion leadModelVersion_;
    std::unique_ptr<juce::FileChooser> leadModelChooser_;
    const juce::ARARegionSequence* lastFocusedTrack_ = nullptr;
    ContentKey lastActiveContent_;
    bool isolatingLead_ = false;
    bool useIsolatedLead_ = false;

    JUCE_DECLARE_WEAK_REFERENCEABLE(ReferenceEditor)
};

} // namespace PluginUI
} // namespace OpenTune
