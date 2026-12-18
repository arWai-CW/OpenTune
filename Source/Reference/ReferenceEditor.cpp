#include "ReferenceEditor.h"

#include <algorithm>
#include <array>
#include <exception>
#include <set>
#include <stdexcept>

#include "ARA/OpenTuneDocumentController.h"
#include "Editor/ConfirmDialogContent.h"
#include "PluginProcessor.h"
#include "Reference/PitchReferenceSnapshot.h"
#include "Reference/TimingAlignment.h"
#include "Reference/TimingAlignmentPreview.h"
#include "Reference/VocalAlignmentFeatures.h"
#include "Runtime/ProcessF0Runtime.h"
#include "UI/ParameterPanel.h"
#include "UI/PianoRollComponent.h"
#include "UI/ToolbarIcons.h"
#include "UI/TopBarComponent.h"
#include "Utils/AppLogger.h"
#include "Utils/AppPreferences.h"
#include "Utils/LocalizationManager.h"
#include "Utils/ModelPathResolver.h"
#include "Utils/LeadModelLocation.h"
#include "Utils/ScreenReaderAnnouncer.h"
#include "Utils/TimeGridEditAction.h"

namespace OpenTune::PluginUI {

namespace {

juce::File readLeadModelPath()
{
    return LeadModelLocation::resolve();
}

bool rememberLeadModelPath(const juce::File& file)
{
    // Picking the models-folder copy clears any earlier explicit choice so it cannot shadow the default.
    return LeadModelLocation::rememberChosenFile(file == LeadModelLocation::modelsFolderFile() ? juce::File{} : file);
}

} // namespace

ReferenceEditor::ReferenceEditor(OpenTuneAudioProcessor& processor, juce::Component& contentRoot,
    ParameterPanel& parameterPanel, PianoRollComponent& pianoRoll, TopBarComponent& topBar,
    ResolveScope resolveScope, GetEditorView getEditorView, FocusedTrack focusedTrack, SyncPlacement syncPlacement)
    : processorRef_(processor), contentRoot_(contentRoot), parameterPanel_(parameterPanel),
      pianoRoll_(pianoRoll), topBar_(topBar), resolveScope_(std::move(resolveScope)),
      getEditorView_(std::move(getEditorView)), focusedTrack_(std::move(focusedTrack)),
      syncPlacement_(std::move(syncPlacement)),
      referenceTrackButton_(LOC(kReferenceTrack), ToolbarIcons::getTracksIcon()),
      tuneToReferenceButton_(LOC(kTuneToPitchReference), ToolbarIcons::getAutoTuneIcon()),
      moveTuneToReferenceButton_(LOC(kMoveTuneToPitchReference), ToolbarIcons::getAutoTuneIcon()),
      alignTimingButton_(LOC(kAlignTimingToReference), ToolbarIcons::getTimeToolIcon()),
      isolateLeadButton_(LOC(kIsolateLead), ToolbarIcons::getAutoTuneIcon()),
      leadModelPath_(readLeadModelPath())
{
    referenceTrackButton_.onClick = [this] {
        auto menu = createPitchReferenceMenu();
        if (menu.getNumItems() <= 1 && pitchReferenceTrack_ == nullptr) {
            menu.clear();
            menu.addItem(LOC_RAW("No other track with audio clips in this ARA document."), false, false, [] {});
        }
        auto options = juce::PopupMenu::Options().withTargetComponent(&referenceTrackButton_)
                           .withParentComponent(&contentRoot_);
        if (const int firstId = a11y::firstSelectableItemId(menu); firstId != 0)
            options = options.withInitiallySelectedItem(firstId);
        menu.showMenuAsync(options);
    };
    tuneToReferenceButton_.onClick = [this] { tuneToPitchReference(); };
    moveTuneToReferenceButton_.onClick = [this] { moveTuneToPitchReference(); };
    alignTimingButton_.onClick = [this] { alignTimingToPitchReference(); };
    isolateLeadButton_.onClick = [this] { toggleLeadIsolation(); };
    for (auto* button : { &referenceTrackButton_, &tuneToReferenceButton_, &moveTuneToReferenceButton_,
                          &alignTimingButton_, &isolateLeadButton_ })
        topBar_.addToolAction(*button);
    refreshControls();
}

ReferenceEditor::~ReferenceEditor()
{
    masterReference.clear();
    timingAlignmentPreview_.reset();
    timingAlignmentWorker_.reset();
    setPitchReferenceTrack(nullptr);
    cancelLeadAnalysis();
    leadWorker_.reset();
}

void ReferenceEditor::extendTransportMenu(int menuIndex, juce::PopupMenu& menu)
{
    const juce::WeakReference<ReferenceEditor> safeEditor(this);
    if (menuIndex == 2) {
        auto references = createPitchReferenceMenu();
        if (references.getNumItems() > 1 || pitchReferenceTrack_ != nullptr)
            menu.addSubMenu(LOC(kReferenceTrack), references);
    }
    else if (menuIndex == 1 && processorRef_.getDocumentController() != nullptr) {
        menu.addSeparator();
        menu.addItem(LOC(kTuneToPitchReference), pitchReferenceTrack_ != nullptr, false, [safeEditor] {
            if (safeEditor != nullptr)
                safeEditor->tuneToPitchReference();
        });
        menu.addItem(LOC(kMoveTuneToPitchReference), pitchReferenceTrack_ != nullptr, false, [safeEditor] {
            if (safeEditor != nullptr)
                safeEditor->moveTuneToPitchReference();
        });
        menu.addItem(LOC(kAlignTimingToReference), canAlignTimingToReference(), false, [safeEditor] {
            if (safeEditor != nullptr)
                safeEditor->alignTimingToPitchReference();
        });
        if (!harmonyInputs_.empty() || focusedOnReferenceTrack()) {
            menu.addItem(isolateLeadButton_.getTitle(), isolateLeadButton_.isEnabled(),
                         isolateLeadButton_.getToggleState(), [safeEditor] {
                if (safeEditor != nullptr)
                    safeEditor->toggleLeadIsolation();
            });
        }
        menu.addItem(LOC_RAW("Restore Original Clip Timing"), true, false, [safeEditor] {
            if (safeEditor != nullptr)
                safeEditor->restoreOriginalClipTiming();
        });
    }
}

namespace {
juce::String referenceTrackName(const juce::ARARegionSequence& track)
{
    const auto name = juce::String::fromUTF8(track.getName());
    return name.isEmpty() ? LOC(kUnnamedReferenceTrack) : name;
}

std::vector<TimingOutputRange> protectedTimingRanges(
    const juce::ARAPlaybackRegion& placement, double sourceOrigin)
{
    std::vector<TimingOutputRange> ranges;
    for (const auto* sibling : placement.getAudioModification()->getPlaybackRegions()) {
        if (sibling != &placement)
            ranges.push_back({sibling->getStartInAudioModificationTime() - sourceOrigin,
                              sibling->getEndInAudioModificationTime() - sourceOrigin});
    }
    return ranges;
}

} // namespace

juce::PopupMenu ReferenceEditor::createPitchReferenceMenu()
{
    juce::PopupMenu references;
    auto* dc = processorRef_.getDocumentController();
    auto* document = dc != nullptr ? dc->getDocument() : nullptr;
    if (document == nullptr)
        return references;

    const auto focused = focusedTrack_();
    const juce::WeakReference<ReferenceEditor> safeThis(this);
    references.addItem(LOC(kOff), true, pitchReferenceTrack_ == nullptr, [safeThis] {
        if (safeThis != nullptr)
            safeThis->setPitchReferenceTrack(nullptr);
    });
    // 排除規則：sequence 內任何 region 屬於當前編輯 scope（piano roll 已經在顯示
    // 它們）就整條排除。scope 可跨 sequence（多 item 編輯）；focused 只是 scope
    // 的第一個 region 所在 sequence，單靠 track == focused 會漏排其他已在顯示的軌。
    std::vector<const juce::ARARegionSequence*> scopeSequences;
    for (auto* region : resolveScope_()) {
        if (auto* sequence = region != nullptr ? region->getRegionSequence() : nullptr)
            if (std::find(scopeSequences.begin(), scopeSequences.end(), sequence) == scopeSequences.end())
                scopeSequences.push_back(sequence);
    }
    const auto intersectsScope = [&scopeSequences](const juce::ARARegionSequence* track) {
        return std::find(scopeSequences.begin(), scopeSequences.end(), track) != scopeSequences.end();
    };
    int index = 0;
    for (auto* track : document->getRegionSequences()) {
        ++index;
        if (intersectsScope(track) || track->getPlaybackRegions().empty())
            continue;

        references.addItem(juce::String(index) + ". " + referenceTrackName(*track), true, track == pitchReferenceTrack_,
            [safeThis, track] {
                if (safeThis == nullptr)
                    return;
                auto* current = safeThis->processorRef_.getDocumentController();
                if (auto* document = current != nullptr ? current->getDocument() : nullptr) {
                    const auto& tracks = document->getRegionSequences();
                    if (std::find(tracks.begin(), tracks.end(), track) != tracks.end())
                        safeThis->setPitchReferenceTrack(track);
                }
            });
    }
    return references;
}

bool ReferenceEditor::canAlignTimingToReference() const
{
    return pitchReferenceTrack_ != nullptr && !timingAlignmentRunning_ && timingAlignmentPreview_ == nullptr;
}

void ReferenceEditor::refreshControls()
{
    const bool visible = processorRef_.getDocumentController() != nullptr;
    topBar_.setToolActionsVisible(visible);
    // On the reference track the button runs the isolation; on other tracks it switches the
    // reference curve between the isolated lead and the original pitch.
    const bool onReference = focusedOnReferenceTrack();
    const bool showIsolate = visible && (!harmonyInputs_.empty() || onReference);
    if (isolateLeadButton_.isVisible() != showIsolate)
    {
        isolateLeadButton_.setVisible(showIsolate);
        topBar_.resized();
    }
    const bool hasIsolated = hasUsableIsolatedLead();
    const auto isolateTitle = isolatingLead_ ? LOC(kCancelLeadIsolation)
        : onReference ? LOC(kIsolateLead)
        : useIsolatedLead_ ? LOC(kUseOriginalReferencePitch) : LOC(kUseIsolatedLead);
    const bool canIsolateOnReference = onReference && leadAvailability_ == LeadAvailability::ready;
    const bool isolateEnabled = isolatingLead_
        || (leadRun_ == nullptr && (canIsolateOnReference || hasIsolated || useIsolatedLead_));
    const auto unavailableReason = !onReference ? LOC(kIsolateLeadOnReferenceFirst)
        : leadAvailability_ == LeadAvailability::analyzing ? LOC(kLeadIsolationAnalyzingReference)
        : leadAvailability_ == LeadAvailability::noHarmony ? LOC(kLeadIsolationNoHarmonyDetected)
        : LOC(kIsolateLeadOnReferenceFirst);
    isolateLeadButton_.setTitle(isolateTitle);
    isolateLeadButton_.setTooltip(isolateEnabled ? isolateTitle : unavailableReason);
    isolateLeadButton_.setToolbarLabel(LOC(kIsolateLeadToolbarLabel));
    isolateLeadButton_.setToggleState(onReference ? hasIsolated : useIsolatedLead_, juce::dontSendNotification);
    isolateLeadButton_.setEnabled(isolateEnabled);
    isolateLeadButton_.setAlpha(isolateEnabled ? 1.0f : 0.55f);
    if (isolatingLead_ || useIsolatedLead_) {
        if (!isTimerRunning())
            startTimerHz(5);
        if (isolatingLead_)
            timerCallback();
    } else {
        stopTimer();
    }
    if (visible) {
        const bool hasReference = pitchReferenceTrack_ != nullptr;
        const bool canAlign = canAlignTimingToReference();
        const auto referenceTitle = LOC(kReferenceTrack) + ": "
            + (hasReference ? referenceTrackName(*pitchReferenceTrack_) : LOC(kOff));
        const auto tuneTitle = LOC(kTuneToPitchReference);
        const auto alignTitle = LOC(kAlignTimingToReference);
        const auto moveTuneTitle = LOC(kMoveTuneToPitchReference);
        referenceTrackButton_.setToolbarLabel(LOC(kReferenceToolbarLabel));
        tuneToReferenceButton_.setToolbarLabel(LOC(kTuneReferenceToolbarLabel));
        moveTuneToReferenceButton_.setToolbarLabel(LOC(kMoveTuneReferenceToolbarLabel));
        alignTimingButton_.setToolbarLabel(LOC(kAlignReferenceToolbarLabel));
        referenceTrackButton_.setTitle(referenceTitle);
        tuneToReferenceButton_.setTitle(tuneTitle);
        moveTuneToReferenceButton_.setTitle(moveTuneTitle);
        alignTimingButton_.setTitle(alignTitle);

        const auto chooseReference = LOC_RAW("Choose a reference track first.");
        referenceTrackButton_.setTooltip(referenceTitle);
        referenceTrackButton_.setToggleState(hasReference, juce::dontSendNotification);
        tuneToReferenceButton_.setEnabled(hasReference);
        tuneToReferenceButton_.setAlpha(hasReference ? 1.0f : 0.55f);
        tuneToReferenceButton_.setTooltip(hasReference ? tuneTitle : chooseReference);
        moveTuneToReferenceButton_.setEnabled(hasReference);
        moveTuneToReferenceButton_.setAlpha(hasReference ? 1.0f : 0.55f);
        moveTuneToReferenceButton_.setTooltip(hasReference ? moveTuneTitle : chooseReference);
        alignTimingButton_.setEnabled(canAlign);
        alignTimingButton_.setAlpha(canAlign ? 1.0f : 0.55f);
        alignTimingButton_.setTooltip(!hasReference ? chooseReference
            : timingAlignmentRunning_ ? LOC_RAW("Analyzing timing") : alignTitle);
    }
}

void ReferenceEditor::setPitchReferenceTrack(juce::ARARegionSequence* track)
{
    if (pitchReferenceTrack_ == track)
        return;
    if (pitchReferenceTrack_ != nullptr)
        pitchReferenceTrack_->removeListener(this);
    cancelLeadAnalysis();
    harmonyInputs_.clear();
    useIsolatedLead_ = false;
    leadAvailability_ = track != nullptr ? LeadAvailability::analyzing : LeadAvailability::noReference;
    pitchReferenceTrack_ = track;
    if (pitchReferenceTrack_ != nullptr)
        pitchReferenceTrack_->addListener(this);
    referenceNoteCache_.clear();
    pianoRoll_.setPitchReferences({});
    // 使用者選了參考軌就是希望看到它的音高參考線：若軌上 clip 尚未分析
    // （從未 Read、或文件 rebind 丟失分析後只被物化），此處主動觸發分析。
    // 已分析/分析中的 clip 會在 requestReadAudioForPlaybackRegion 內提前返回。
    if (auto* dc = processorRef_.getDocumentController()) {
        if (pitchReferenceTrack_ != nullptr)
            for (auto* region : pitchReferenceTrack_->getPlaybackRegions())
                dc->requestReadAudioForPlaybackRegion(region);
    }
    refreshControls();
    if (auto* dc = processorRef_.getDocumentController())
        dc->presentationChanges().sendChangeMessage();
}

void ReferenceEditor::tuneToPitchReference()
{
    parameterPanel_.commitPendingEdits();
    const auto sync = syncPlacement_();
    const auto title = LOC(kTuneToPitchReference);
    if (pitchReferenceTrack_ != nullptr && pitchReferenceTrack_ == sync.focusedAraTrack) {
        OpenTune::ConfirmDialogContent::showMessage(&contentRoot_, title,
            LOC_RAW("Select the clip you want to tune in the DAW, not the reference track."));
        return;
    }
    const auto result = pianoRoll_.tuneToPitchReference();
    if (result.applied())
        a11y::announce(pianoRoll_, title);
    else if (result.status == PianoRollComponent::AutoTuneApplyStatus::NoChange)
        OpenTune::ConfirmDialogContent::showMessage(&contentRoot_, title,
            LOC_RAW("The selected pitch already matches the reference."));
    else {
        auto detail = result.message();
        if (sync.focusedAraTrack != nullptr && sync.activePlacementIdentity) {
            detail += "\n\n" + Loc::format(LOC_RAW("Active clip: {0} @ {1} s"),
                referenceTrackName(*sync.focusedAraTrack),
                juce::String(sync.activePlacementIdentity->projection.timelineStartSeconds, 2));
        }
        OpenTune::ConfirmDialogContent::showMessage(&contentRoot_, title, detail);
    }
}

void ReferenceEditor::moveTuneToPitchReference()
{
    parameterPanel_.commitPendingEdits();
    const auto sync = syncPlacement_();
    const auto title = LOC(kMoveTuneToPitchReference);
    if (pitchReferenceTrack_ != nullptr && pitchReferenceTrack_ == sync.focusedAraTrack) {
        OpenTune::ConfirmDialogContent::showMessage(&contentRoot_, title,
            LOC_RAW("Select the clip you want to tune in the DAW, not the reference track."));
        return;
    }
    const auto result = pianoRoll_.moveTuneToPitchReference();
    if (result.applied())
        a11y::announce(pianoRoll_, title);
    else if (result.status == PianoRollComponent::AutoTuneApplyStatus::NoChange)
        OpenTune::ConfirmDialogContent::showMessage(&contentRoot_, title,
            LOC_RAW("The selected pitch already matches the reference."));
    else {
        auto detail = result.message();
        if (sync.focusedAraTrack != nullptr && sync.activePlacementIdentity) {
            detail += "\n\n" + Loc::format(LOC_RAW("Active clip: {0} @ {1} s"),
                referenceTrackName(*sync.focusedAraTrack),
                juce::String(sync.activePlacementIdentity->projection.timelineStartSeconds, 2));
        }
        OpenTune::ConfirmDialogContent::showMessage(&contentRoot_, title, detail);
    }
}

void ReferenceEditor::restoreOriginalClipTiming()
{
    const auto* dc = processorRef_.getDocumentController();
    if (dc == nullptr)
        return;
    parameterPanel_.commitPendingEdits();
    const auto regions = dc->getPlaybackRegionProjectionsFor(resolveScope_());
    const auto focused = std::find_if(regions.begin(), regions.end(), [](const auto& region) {
        return region.contentKey.isValid() && region.contentProjection.isValid();
    });
    const auto title = LOC_RAW("Restore Original Clip Timing");
    const auto current = focused != regions.end() && focused->isPlaybackRenderable()
        ? dc->readContentSnapshot(focused->contentKey) : nullptr;
    if (!current || !current->timeGrid) {
        ConfirmDialogContent::showMessage(&contentRoot_, title, LOC_RAW("Select a clip with loaded audio."));
        return;
    }

    const auto& projection = focused->contentProjection;
    const TimingOutputRange range{projection.contentStartSeconds,
                                  projection.contentStartSeconds + projection.contentDurationSeconds};
    if (current->timeGrid->isIdentityInOutputRange(range.begin, range.end)) {
        ConfirmDialogContent::showMessage(&contentRoot_, title, LOC_RAW("This clip is already at its original timing."));
        return;
    }
    const auto restored = restoreOriginalTimingInRange(*current->timeGrid, range,
        protectedTimingRanges(*focused->playbackRegion, current->sourceWindow.sourceStartSeconds));
    if (!restored || !processorRef_.applyTimeGridEdit(focused->contentKey, current->timeGrid, restored, title)) {
        ConfirmDialogContent::showMessage(&contentRoot_, title,
            LOC_RAW("This clip's timing cannot be restored without changing audio outside it or in another clip."));
        return;
    }

    pianoRoll_.onTimeGridRevisionChanged();
    a11y::announce(pianoRoll_, title);
}

void ReferenceEditor::alignTimingToPitchReference()
{
    auto* dc = processorRef_.getDocumentController();
    if (dc == nullptr || !canAlignTimingToReference())
        return;

    using Region = OpenTuneDocumentController::PlaybackRegionProjection;
    struct Input
    {
        Region region;
        std::shared_ptr<const EditableContentSnapshot> snapshot;
    };
    struct Target
    {
        Input input;
        size_t guideIndex;
        juce::String label;
        std::vector<TimingOutputRange> protectedRanges;
        TimingCorrespondences analysis;
        std::array<TimingAlignment, 10> probes;
    };

    const auto protectedRangesFor = [](const Input& input) {
        return protectedTimingRanges(*input.region.playbackRegion, input.snapshot->sourceWindow.sourceStartSeconds);
    };
    const auto makePlan = [](const Target& target, const TimeGridSnapshot& grid,
                             double strength, const std::vector<TimingOutputRange>& protectedRanges) {
        return planVocalAlignment(target.analysis, grid, target.input.region.contentProjection,
                                  strength, protectedRanges);
    };

    parameterPanel_.commitPendingEdits();
    const auto load = [dc](const Region& region, juce::String& rejection) -> Input {
        if (!region.contentProjection.isValid()) {
            rejection = "no content projection (audio not loaded or invalid placement)";
            return {};
        }
        if (!region.isPlaybackRenderable()) {
            rejection = "unsupported playback placement (timeline " + juce::String(region.durationInPlaybackTime, 3)
                + " s, source " + juce::String(region.durationInModificationTime, 3) + " s)";
            return {};
        }
        auto snapshot = dc->readContentSnapshot(region.contentKey);
        if (!snapshot || !snapshot->audioBuffer || !snapshot->timeGrid || snapshot->timeGrid->empty()) {
            rejection = "audio or timing grid not loaded";
            return {};
        }
        return {region, std::move(snapshot)};
    };
    const auto guideRegions = dc->getPlaybackRegionProjectionsFor(pitchReferenceTrack_->getPlaybackRegions());
    std::vector<juce::ARAPlaybackRegion*> selected;
    if (const auto* view = getEditorView_())
        selected = view->getViewSelection().getPlaybackRegions<juce::ARAPlaybackRegion>();
    if (selected.empty()) {
        const auto scoped = resolveScope_();
        if (!scoped.empty())
            selected.push_back(scoped.front());
    }
    selected.erase(std::remove_if(selected.begin(), selected.end(), [this](auto* region) {
        return region == nullptr || region->getRegionSequence() == pitchReferenceTrack_;
    }), selected.end());

    const auto title = LOC(kAlignTimingToReference);
    if (selected.empty() || selected.size() > 6) {
        const auto reason = "Selection: " + juce::String(static_cast<int>(selected.size())) + " target clips (need 1–6)";
        ConfirmDialogContent::showDiagnostic(&contentRoot_, title,
            LOC_RAW("Select one to six target clips in the DAW, and choose a separate reference track.") + "\n" + reason,
            reason);
        return;
    }

    juce::StringArray diagnostics;
    std::vector<Input> guides;
    std::vector<Target> targets;
    const auto targetRegions = dc->getPlaybackRegionProjectionsFor(selected);
    if (targetRegions.size() != selected.size())
        diagnostics.add("Placement: " + juce::String(static_cast<int>(targetRegions.size())) + "/"
            + juce::String(static_cast<int>(selected.size())) + " selected targets have a valid DAW placement");
    for (const auto& region : targetRegions) {
        const auto position = "Target @ " + juce::String(region.startInPlaybackTime, 2) + " s: ";
        juce::String rejection;
        const auto input = load(region, rejection);
        if (!input.snapshot) {
            diagnostics.add(position + rejection);
            continue;
        }
        Input bestGuide;
        double bestOverlap = 0.0;
        double maxOverlap = 0.0;
        juce::String referenceRejection;
        for (const auto& guide : guideRegions) {
            const double overlap = std::min(region.endInPlaybackTime, guide.endInPlaybackTime)
                - std::max(region.startInPlaybackTime, guide.startInPlaybackTime);
            if (guide.contentKey == region.contentKey)
                continue;
            const auto previousMax = maxOverlap;
            maxOverlap = std::max(maxOverlap, overlap);
            if (overlap < minimumTimingOverlapSeconds || overlap <= bestOverlap)
                continue;
            if (auto candidate = load(guide, rejection); candidate.snapshot) {
                bestGuide = std::move(candidate);
                bestOverlap = overlap;
            } else if (overlap >= previousMax) {
                referenceRejection = rejection;
            }
        }
        if (!bestGuide.snapshot) {
            const auto reason = referenceRejection.isNotEmpty() ? referenceRejection
                : juce::String("no eligible reference clip with enough overlap");
            diagnostics.add(position + "reference: " + reason + " (max overlap "
                + juce::String(maxOverlap, 3) + " s; need "
                + juce::String(minimumTimingOverlapSeconds, 1) + " s; "
                + juce::String(static_cast<int>(guideRegions.size())) + " reference clips)");
            continue;
        }
        const auto existing = std::find_if(guides.begin(), guides.end(), [&](const auto& guide) {
            return guide.region.playbackRegion == bestGuide.region.playbackRegion;
        });
        const auto guideIndex = static_cast<size_t>(existing - guides.begin());
        if (existing == guides.end())
            guides.push_back(std::move(bestGuide));
        const auto* track = region.playbackRegion->getRegionSequence();
        auto name = juce::String::fromUTF8(track != nullptr ? static_cast<const char*>(track->getName()) : nullptr);
        if (name.isEmpty())
            name = LOC(kUnnamedReferenceTrack);
        name += " @ " + juce::String(region.startInPlaybackTime, 2) + " s";
        targets.push_back({input, guideIndex, std::move(name), protectedRangesFor(input), {}, {}});
    }
    const auto sharedTargetHelp = juce::PluginHostType{}.isReaper()
        ? Loc::format(LOC_RAW("Some targets share ARA edits. Select those items in REAPER, run this action, then retry: {0}"),
                      juce::String("Item: Remove active takes from ARA edit pool (unpool)"))
        : LOC_RAW("Some targets share ARA edits. Make those clips independent in the DAW, then retry.");
    const auto noAlignment = LOC_RAW("No reliable timing changes.");
    const auto showFailure = [title, noAlignment, sharedTargetHelp](juce::Component& parent,
                                                                 const juce::StringArray& details, bool sharedConflict) {
        auto summary = details.isEmpty() ? noAlignment : noAlignment + "\n" + details[0];
        auto copied = details.joinIntoString("\n");
        if (sharedConflict) {
            summary += "\n\n" + sharedTargetHelp;
            copied += "\n" + sharedTargetHelp;
        }
        ConfirmDialogContent::showDiagnostic(&parent, title, summary, copied);
    };
    if (targets.empty()) {
        showFailure(contentRoot_, diagnostics, false);
        return;
    }

    if (!timingAlignmentWorker_)
        timingAlignmentWorker_ = std::make_unique<juce::ThreadPool>(1);
    timingAlignmentRunning_ = true;
    refreshControls();
    a11y::announce(pianoRoll_, LOC_RAW("Analyzing timing"));
    const juce::WeakReference<ReferenceEditor> safe(this);
    timingAlignmentWorker_->addJob([safe, guideTrack = pitchReferenceTrack_, count = selected.size(),
        guides = std::move(guides), targets = std::move(targets), title, showFailure, sharedTargetHelp,
        protectedRangesFor, makePlan,
        diagnostics = std::move(diagnostics)]() mutable {
        const auto features = [](const Input& input) {
            return VocalAlignmentInput{*input.snapshot->audioBuffer, input.snapshot->audioSampleRate,
                *input.snapshot->timeGrid, input.region.contentProjection};
        };
        bool sharedConflict = false;
        try {
            for (auto& target : targets) {
                const auto& guide = guides[target.guideIndex];
                target.analysis = analyzeVocalAlignment(features(target.input), features(guide));
                const auto plan = [&](double strength) {
                    return makePlan(target, *target.input.snapshot->timeGrid, strength, target.protectedRanges);
                };
                for (size_t i = 0; i < target.probes.size(); ++i)
                    target.probes[i] = plan(static_cast<double>(i + 1) / target.probes.size());
                const bool hasSafeProbe = std::any_of(target.probes.begin(), target.probes.end(),
                    [](const auto& result) { return result.grid != nullptr; });
                if (!hasSafeProbe) {
                    const auto& a = target.probes[9];
                    sharedConflict = sharedConflict || std::any_of(target.probes.begin(), target.probes.end(),
                        [](const auto& result) { return result.affectsProtectedTiming; });
                    const auto& targetRegion = target.input.region;
                    const double overlap = std::min(targetRegion.endInPlaybackTime, guide.region.endInPlaybackTime)
                        - std::max(targetRegion.startInPlaybackTime, guide.region.startInPlaybackTime);
                    const auto stage = [](const TimingAlignment& result) {
                        return juce::String(result.alreadyAligned ? "already aligned" : result.rejection);
                    };
                    const auto tight = stage(a);
                    const auto gentle = stage(target.probes[4]);
                    const auto reason = tight == gentle ? tight : tight + " (tight), " + gentle + " (gentle)";
                    diagnostics.add("Target @ " + juce::String(targetRegion.startInPlaybackTime, 2)
                        + " s: " + reason + "; overlap "
                        + juce::String(overlap, 3) + " s, matched landmarks "
                        + juce::String(static_cast<int>(target.analysis.landmarks.size())));
                }
            }
        } catch (const std::exception& error) {
            AppLogger::warn("Timing alignment: " + juce::String(error.what()));
            diagnostics.add("Analysis could not finish; see the OpenTune log.");
            targets.clear();
        }
        const bool alreadyAligned = targets.size() == count
            && std::all_of(targets.begin(), targets.end(), [](const auto& target) {
                return target.probes[9].alreadyAligned;
        });
        targets.erase(std::remove_if(targets.begin(), targets.end(), [](const auto& target) {
            return std::none_of(target.probes.begin(), target.probes.end(),
                [](const auto& result) { return result.grid != nullptr; });
        }), targets.end());
        juce::MessageManager::callAsync([safe, guideTrack, count, guides = std::move(guides),
                targets = std::move(targets), title, showFailure, sharedTargetHelp,
                protectedRangesFor, makePlan, diagnostics = std::move(diagnostics), alreadyAligned, sharedConflict]() mutable {
            if (safe == nullptr)
                return;
            safe->timingAlignmentRunning_ = false;
            if (safe->pitchReferenceTrack_ != guideTrack) {
                safe->refreshControls();
                return;
            }
            if (targets.empty()) {
                safe->refreshControls();
                if (alreadyAligned)
                    ConfirmDialogContent::showMessage(&safe->contentRoot_, title,
                        LOC(kTimingAlreadyAligned));
                else
                    showFailure(safe->contentRoot_, diagnostics, sharedConflict);
                return;
            }

            auto detail = LOC(kTimingStrengthInstructions);
            if (count != targets.size())
                detail += "\n" + Loc::format(LOC_RAW("{0} selected clips have no safe alignment and will be skipped."),
                                             juce::String(static_cast<int>(count - targets.size())));
            if (sharedConflict)
                detail += "\n" + sharedTargetHelp;
            auto sharedTargets = std::make_shared<std::vector<Target>>(std::move(targets));
            auto sharedGuides = std::make_shared<std::vector<Input>>(std::move(guides));
            std::vector<TimingPreviewRow> rows;
            for (size_t i = 0; i < sharedTargets->size(); ++i) {
                const auto& target = (*sharedTargets)[i];
                rows.push_back({target.label, target.probes, [sharedTargets, makePlan, i](double strength) {
                    const auto& current = (*sharedTargets)[i];
                    return makePlan(current, *current.input.snapshot->timeGrid, strength, current.protectedRanges);
                }});
            }
            safe->timingAlignmentPreview_ = std::make_unique<TimingAlignmentPreview>(
                safe->contentRoot_, title, detail, std::move(rows), safe->lastTimingAlignmentStrength_);
            safe->refreshControls();
            safe->timingAlignmentPreview_->show(
                [safe, guideTrack, sharedGuides = std::move(sharedGuides), sharedTargets = std::move(sharedTargets),
                 title, showFailure, protectedRangesFor, makePlan](std::vector<TimingPreviewChoice> choices) {
                    if (safe == nullptr)
                        return;
                    safe->timingAlignmentPreview_.reset();
                    safe->refreshControls();
                    if (choices.empty())
                        return;
                    auto* dc = safe->processorRef_.getDocumentController();
                    const auto unchanged = [dc](const Input& input) {
                        if (dc == nullptr)
                            return false;
                        const auto current = dc->getPlaybackRegionProjectionsFor({input.region.playbackRegion});
                        const PianoRollPlacementIdentity identity{input.region.contentKey, input.region.contentProjection};
                        if (current.size() != 1
                            || !(identity == PianoRollPlacementIdentity{current[0].contentKey, current[0].contentProjection}))
                            return false;
                        const auto snapshot = dc->readContentSnapshot(input.region.contentKey);
                        return snapshot && snapshot->audioBuffer == input.snapshot->audioBuffer
                            && snapshot->audioRevision == input.snapshot->audioRevision
                            && snapshot->timeGridRevision == input.snapshot->timeGridRevision;
                    };
                    const auto stale = [&] {
                        ConfirmDialogContent::showMessage(&safe->contentRoot_, title,
                            LOC_RAW("A clip or the reference changed. Run timing alignment again."));
                    };
                    std::vector<TimeGridChange> changes;
                    int lastAppliedStrength = 0;
                    for (size_t i = 0; i < sharedTargets->size(); ++i) {
                        const auto& target = (*sharedTargets)[i];
                        const auto strengthPercent = choices[i].strengthPercent;
                        const auto strength = strengthPercent / 100.0;
                        const auto previewGrid = choices[i].grid;
                        if (strengthPercent == 0 || !previewGrid)
                            continue;
                        const auto& input = target.input;
                        if (safe->pitchReferenceTrack_ != guideTrack || !unchanged(input)
                            || !unchanged((*sharedGuides)[target.guideIndex])) {
                            stale();
                            return;
                        }
                        const auto ranges = protectedRangesFor(input);
                        const auto previous = std::find_if(changes.begin(), changes.end(), [&](const auto& change) {
                            return change.key == input.region.contentKey;
                        });
                        if (previous == changes.end()) {
                            if (std::any_of(ranges.begin(), ranges.end(), [&](const auto& range) {
                                    return !preservesTimingAudioInRange(*input.snapshot->timeGrid, *previewGrid, range);
                                })) {
                                showFailure(safe->contentRoot_, {}, true);
                                return;
                            }
                            changes.push_back({input.region.contentKey, input.snapshot->timeGrid, previewGrid});
                            lastAppliedStrength = strengthPercent;
                            continue;
                        }
                        // Build one undoable grid per modification, with each split limited to its own audio.
                        auto combined = makePlan(target, *previous->after,
                                                 strength, ranges);
                        const auto& projection = input.region.contentProjection;
                        if (!combined.grid || !preservesTimingAudioInRange(*previewGrid, *combined.grid,
                                {projection.contentStartSeconds, projection.contentStartSeconds + projection.contentDurationSeconds})) {
                            ConfirmDialogContent::showMessage(&safe->contentRoot_, title,
                                LOC_RAW("These clip edits could not be combined safely. Try aligning fewer clips at once."));
                            return;
                        }
                        previous->after = std::move(combined.grid);
                        lastAppliedStrength = strengthPercent;
                    }
                    if (changes.empty())
                        return;

                    if (safe->processorRef_.commitTimeGridEdits(changes, title)) {
                        safe->lastTimingAlignmentStrength_ = lastAppliedStrength;
                        a11y::announce(safe->pianoRoll_, title);
                    } else
                        stale();
                });
        });
    });
}

void ReferenceEditor::didUpdateRegionSequenceProperties(juce::ARARegionSequence* track)
{
    if (pitchReferenceTrack_ == track)
        refreshControls();
}

void ReferenceEditor::willDestroyRegionSequence(juce::ARARegionSequence* track)
{
    if (pitchReferenceTrack_ == track)
        setPitchReferenceTrack(nullptr);
}

std::shared_ptr<const PitchCurveSnapshot> ReferenceEditor::readMcpReferenceCurve(
    ContentKey key, const EditableContentSnapshot& content, const ContentTimelineProjection& projection) const
{
    if (!projection.isValid() || !content.hasUsableOriginalF0())
        return {};
    if (useIsolatedLead_) {
        const auto input = ReferenceLeadIsolation::makeInput(key, content, projection);
        if (input.buffer && content.originalF0State == OriginalF0State::Ready) {
            const auto entry = leadCache_.find(input.cacheKey());
            if (entry == leadCache_.end() || !entry->second.matches(input))
                return {};
            if (entry->second.harmony.value_or(true))
                return PitchReferenceSnapshot::hasUsableLeadPitch(entry->second.isolatedPitch)
                    ? entry->second.isolatedPitch : nullptr;
        }
    }
    return content.pitchCurve;
}

void ReferenceEditor::syncOverlay(const juce::ARARegionSequence* focusedTrack, ContentKey activeContent)
{
    lastFocusedTrack_ = focusedTrack;
    lastActiveContent_ = activeContent;
    refreshLeadModelVersion();
    auto* dc = processorRef_.getDocumentController();
    std::vector<PitchReferenceSnapshot> references;
    ReferenceNoteCache nextNoteCache;
    std::vector<ReferenceLeadIsolation::Input> unknown;
    std::set<ContentKey> currentContents;
    std::set<ReferenceLeadIsolation::CacheKey> seen;
    bool waitingForOriginalPitch = false;
    harmonyInputs_.clear();
    if (dc != nullptr && pitchReferenceTrack_ != nullptr)
    {
        const bool showReferences = activeContent.isValid() && pitchReferenceTrack_ != focusedTrack;
        const auto scope = showReferences ? resolveScope_() : std::vector<juce::ARAPlaybackRegion*>{};
        for (const auto& region : dc->getPlaybackRegionProjectionsFor(pitchReferenceTrack_->getPlaybackRegions()))
        {
            if (!region.contentProjection.isValid())
                continue;
            const auto content = dc->readContentSnapshot(region.contentKey);
            currentContents.insert(region.contentKey);
            if (content != nullptr && content->originalF0State == OriginalF0State::NotRequested)
                dc->requestReadAudioForPlaybackRegion(region.playbackRegion);
            if (content != nullptr && (content->originalF0State == OriginalF0State::NotRequested
                                       || content->originalF0State == OriginalF0State::Extracting))
                waitingForOriginalPitch = true;
            if (content == nullptr || content->timeGrid == nullptr
                || content->pitchCurve == nullptr || content->pitchCurve->isEmpty())
                continue;

            PitchReferenceSnapshot reference{region.contentProjection, content->timeGrid, content->pitchCurve,
                static_cast<float>(content->pitchShiftSettings.getPitchRatio()), {}};
            const auto input = ReferenceLeadIsolation::makeInput(region.contentKey, *content, region.contentProjection);
            if (input.buffer != nullptr && content->originalF0State == OriginalF0State::Ready)
            {
                const auto key = input.cacheKey();
                auto& entry = leadCache_[key];
                if (!entry.matches(input))
                    entry = {input.buffer, input.audioRevision, input.sampleRate, input.range.pitchOriginSeconds, {}, {}};
                if (input.range.coversOriginalAnalysis)
                    if (const auto known = dc->readReferenceHarmony(input.key); known.has_value())
                        entry.harmony = known;
                if (seen.insert(key).second)
                {
                    if (entry.harmony.value_or(false))
                    {
                        harmonyInputs_.push_back(input);
                    }
                    else if (!entry.harmony.has_value())
                        unknown.push_back(input);
                }
                if (useIsolatedLead_ && entry.harmony.value_or(true))
                    reference.useIsolatedLeadPitch(entry.isolatedPitch);
            }
            if (showReferences && region.contentKey != activeContent
                && std::find(scope.begin(), scope.end(), region.playbackRegion) == scope.end())
            {
                if (reference.curve == content->pitchCurve
                    && (content->noteTopologyInitialized || !content->notes.empty()))
                    reference.notes = projectStoredPitchReferenceNotes(reference, content->notes);
                else if (reference.curve != nullptr)
                {
                    const auto key = std::make_pair(reference.curve, reference.originalPitchRatio);
                    auto [it, inserted] = nextNoteCache.try_emplace(key);
                    if (inserted)
                    {
                        const auto cached = referenceNoteCache_.find(key);
                        it->second = cached != referenceNoteCache_.end() ? std::move(cached->second)
                            : segmentPitchReferenceNotes(*reference.curve, reference.originalPitchRatio);
                    }
                    reference.notes = it->second;
                }
                references.push_back(std::move(reference));
            }
        }
    }
    for (auto it = leadCache_.begin(); it != leadCache_.end();)
        if (it->second.buffer.expired()
            || (currentContents.count(std::get<0>(it->first)) != 0 && seen.count(it->first) == 0))
            it = leadCache_.erase(it);
        else
            ++it;
    referenceNoteCache_ = std::move(nextNoteCache);
    pianoRoll_.setPitchReferences(std::move(references));
    leadAvailability_ = pitchReferenceTrack_ == nullptr ? LeadAvailability::noReference
        : (waitingForOriginalPitch || !unknown.empty() || (leadRun_ != nullptr && !isolatingLead_))
            ? LeadAvailability::analyzing
        : !harmonyInputs_.empty() ? LeadAvailability::ready
        : LeadAvailability::noHarmony;
    if (harmonyInputs_.empty() && !waitingForOriginalPitch && isolatingLead_)
        cancelLeadAnalysis();
    if (!unknown.empty() && leadRun_ == nullptr)
        startLeadAnalysis(std::move(unknown), false);
    else if (leadRun_ == nullptr && !waitingForOriginalPitch && harmonyInputs_.empty())
        useIsolatedLead_ = false;
    refreshControls();
}

bool ReferenceEditor::LeadCacheEntry::matches(const ReferenceLeadIsolation::Input& input) const
{
    return buffer.lock() == input.buffer && revision == input.audioRevision
        && rate == input.sampleRate && pitchOriginSeconds == input.range.pitchOriginSeconds;
}

bool ReferenceEditor::hasUsableIsolatedLead() const
{
    return !harmonyInputs_.empty()
        && std::all_of(harmonyInputs_.begin(), harmonyInputs_.end(), [this](const auto& input) {
            return PitchReferenceSnapshot::hasUsableLeadPitch(leadCache_.at(input.cacheKey()).isolatedPitch);
        });
}

bool ReferenceEditor::focusedOnReferenceTrack() const
{
    return pitchReferenceTrack_ != nullptr && lastFocusedTrack_ == pitchReferenceTrack_;
}

bool ReferenceEditor::refreshLeadModelVersion()
{
    const auto current = ReferenceLeadIsolation::readModelVersion(leadModelPath_);
    if (current == leadModelVersion_)
        return false;
    leadModelVersion_ = current;
    if (isolatingLead_)
        cancelLeadAnalysis();
    useIsolatedLead_ = false;
    for (auto& entry : leadCache_)
        entry.second.isolatedPitch.reset();
    return true;
}

void ReferenceEditor::promptForLeadModel(const juce::String& message)
{
    if (harmonyInputs_.empty() || leadRun_ != nullptr || leadModelChooser_ != nullptr)
        return;
    const juce::WeakReference<ReferenceEditor> safe(this);
    auto* dialog = new ConfirmDialogContent(LOC(kIsolateLead), message, {
        { LOC(kDownloadLeadModel), [safe] {
            juce::URL(ReferenceLeadIsolation::modelDownloadUrl).launchInDefaultBrowser();
            if (safe != nullptr)
                safe->chooseLeadModel();
        } },
        { LOC(kCancel), nullptr },
        { LOC(kChooseLeadModel), [safe] {
            if (safe != nullptr)
                safe->chooseLeadModel();
        }, true }
    });
    ConfirmDialogContent::launch(dialog, &contentRoot_);
}

void ReferenceEditor::chooseLeadModel()
{
    if (leadModelChooser_ != nullptr || harmonyInputs_.empty())
        return;
    const auto modelsFolder = LeadModelLocation::modelsFolderFile().getParentDirectory();
    const auto initial = leadModelPath_.existsAsFile() ? leadModelPath_
        : modelsFolder.isDirectory() ? modelsFolder
        : juce::File::getSpecialLocation(juce::File::userHomeDirectory);
    leadModelChooser_ = std::make_unique<juce::FileChooser>(LOC(kChooseLeadModel),
        initial, "*.onnx", true, false, &contentRoot_);
    const juce::WeakReference<ReferenceEditor> safe(this);
    leadModelChooser_->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
        [safe](const juce::FileChooser& chooser) {
            if (safe == nullptr)
                return;
            const auto selected = chooser.getResult();
            safe->leadModelChooser_.reset();
            if (selected == juce::File{} || safe->harmonyInputs_.empty())
                return;
            if (!rememberLeadModelPath(selected))
                AppLogger::warn("[ReferenceLead] Could not save model path");
            if (selected != safe->leadModelPath_)
            {
                safe->leadModelPath_ = selected;
                safe->syncOverlay(safe->lastFocusedTrack_, safe->lastActiveContent_);
            }
            if (safe->focusedOnReferenceTrack())
                safe->toggleLeadIsolation();
        });
}

void ReferenceEditor::toggleLeadIsolation()
{
    if (harmonyInputs_.empty())
        return;
    if (isolatingLead_)
    {
        cancelLeadAnalysis();
        syncOverlay(lastFocusedTrack_, lastActiveContent_);
        return;
    }
    if (leadRun_ != nullptr)
        return;
    // A model changed in Preferences drops the old isolation results before either branch uses them.
    if (const auto resolved = readLeadModelPath(); resolved != leadModelPath_)
        leadModelPath_ = resolved;
    if (refreshLeadModelVersion())
        syncOverlay(lastFocusedTrack_, lastActiveContent_);
    if (harmonyInputs_.empty() || leadRun_ != nullptr)
        return;
    if (!focusedOnReferenceTrack())
    {
        // Switch only: the isolation itself runs on the reference track.
        if (!useIsolatedLead_ && !hasUsableIsolatedLead())
            return;
        useIsolatedLead_ = !useIsolatedLead_;
        syncOverlay(lastFocusedTrack_, lastActiveContent_);
        return;
    }
    if (leadModelVersion_.bytes <= 0)
    {
        promptForLeadModel(leadModelPath_ == juce::File{} ? LOC(kLeadIsolationModelInstructions)
                                                       : LOC(kLeadIsolationModelMissing));
        return;
    }
    std::vector<ReferenceLeadIsolation::Input> pending;
    for (const auto& input : harmonyInputs_)
        if (!PitchReferenceSnapshot::hasUsableLeadPitch(leadCache_.at(input.cacheKey()).isolatedPitch))
            pending.push_back(input);
    if (pending.empty())
    {
        ConfirmDialogContent::showMessage(&contentRoot_, LOC(kIsolateLead), LOC(kLeadAlreadyIsolated));
        return;
    }
    startLeadAnalysis(std::move(pending), true);
}

void ReferenceEditor::startLeadAnalysis(std::vector<ReferenceLeadIsolation::Input> inputs, bool isolate)
{
    const auto model = leadModelVersion_;
    if (leadWorker_ == nullptr)
        leadWorker_ = std::make_unique<juce::ThreadPool>(1);
    auto run = leadRun_ = std::make_shared<ReferenceLeadIsolation::Run>();
    isolatingLead_ = isolate;
    if (isolate)
        startTimerHz(5);
    refreshControls();
    const juce::WeakReference<ReferenceEditor> safe(this);
    leadWorker_->addJob([safe, run, inputs = std::move(inputs), isolate, model]() mutable {
        std::vector<std::optional<bool>> detections(inputs.size());
        std::vector<std::shared_ptr<const PitchCurveSnapshot>> isolated(inputs.size());
        bool failed = false;
        bool modelLoadFailed = false;
        try
        {
            auto& runtime = ProcessF0Runtime::getInstance();
            std::string error;
            if (run->cancelled.load())
                return;
            if (!runtime.isReady() && !runtime.initialize(ModelPathResolver::getModelsDirectory(), &error))
                throw std::runtime_error(error);
            const auto f0 = runtime.getF0Service();
            const auto env = runtime.getOrtEnv();
            run->attachInference(f0);
            Ort::Session session{nullptr};
            if (isolate && !run->cancelled.load()) {
                modelLoadFailed = true;
                session = ReferenceLeadIsolation::openModel(model.file, *env);
                modelLoadFailed = false;
            }
            for (size_t i = 0; i < inputs.size() && !run->cancelled.load(); ++i)
            {
                if (isolate)
                    isolated[i] = ReferenceLeadIsolation::analyzeLead(inputs[i], session, *f0, *run, [&](float p) {
                        run->progress.store(juce::roundToInt(100.0 * (i + p) / inputs.size()));
                    });
                else
                    detections[i] = ReferenceLeadIsolation::hasHarmony(inputs[i], *f0, *run);
            }
        }
        catch (const std::exception& e)
        {
            failed = true;
            if (!run->cancelled.load())
                AppLogger::warn("[ReferenceLead] " + juce::String(e.what()));
        }
        juce::MessageManager::callAsync([safe, run, inputs = std::move(inputs), isolate, failed, model, modelLoadFailed,
                                         detections = std::move(detections), isolated = std::move(isolated)]() mutable {
            if (safe == nullptr || safe->leadRun_ != run)
                return;
            safe->leadRun_.reset();
            safe->isolatingLead_ = false;
            safe->stopTimer();
            if (isolate && !(model == ReferenceLeadIsolation::readModelVersion(safe->leadModelPath_)))
            {
                safe->syncOverlay(safe->lastFocusedTrack_, safe->lastActiveContent_);
                return;
            }
            for (size_t i = 0; i < inputs.size(); ++i)
            {
                const auto it = safe->leadCache_.find(inputs[i].cacheKey());
                if (it == safe->leadCache_.end() || !it->second.matches(inputs[i]))
                    continue;
                if (isolate && isolated[i] != nullptr)
                    it->second.isolatedPitch = std::move(isolated[i]);
                if (!isolate) {
                    it->second.harmony = detections[i].value_or(false);
                    // 覆蓋整個原始分析範圍的偵測結果寫回文件層並隨封存持久化；
                    // applyReferenceHarmony 會拒收與當前分析不同輸入的過期判決。
                    if (detections[i].has_value() && inputs[i].range.coversOriginalAnalysis)
                        if (auto* dc = safe->processorRef_.getDocumentController())
                            dc->applyReferenceHarmony(inputs[i].key, *detections[i]);
                }
            }
            safe->syncOverlay(safe->lastFocusedTrack_, safe->lastActiveContent_);
            if (isolate && modelLoadFailed)
                safe->promptForLeadModel(LOC(kLeadIsolationModelInvalid));
            else if (isolate && (failed || !safe->hasUsableIsolatedLead()))
                ConfirmDialogContent::showMessage(&safe->contentRoot_, LOC(kIsolateLead), LOC(kLeadIsolationFailed));
        });
    });
}

void ReferenceEditor::cancelLeadAnalysis()
{
    stopTimer();
    if (leadRun_ != nullptr)
    {
        leadRun_->cancel();
        leadRun_.reset();
    }
    isolatingLead_ = false;
}

void ReferenceEditor::timerCallback()
{
    if (refreshLeadModelVersion())
    {
        syncOverlay(lastFocusedTrack_, lastActiveContent_);
        return;
    }
    if (!isolatingLead_ || leadRun_ == nullptr)
        return;
    const auto percent = juce::String(leadRun_->progress.load()) + "%";
    isolateLeadButton_.setToolbarLabel(percent);
    isolateLeadButton_.setTooltip(LOC(kCancelLeadIsolation) + " (" + percent + ")");
}

} // namespace OpenTune::PluginUI
