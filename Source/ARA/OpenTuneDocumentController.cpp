#include "OpenTuneDocumentController.h"

#include "AraContentArchive.h"
#include "OpenTuneEditorRenderer.h"
#include "OpenTunePlaybackRenderer.h"
#include "../ProjectBackup/AraEditBackup.h"

#include "../Utils/NoteAudition.h"

#include "../Runtime/ProcessF0Runtime.h"
#include "../Runtime/ProcessRenderRuntime.h"
#include "../DSP/F0KeyDetector.h"
#include "../DSP/ResamplingManager.h"
#include "../Utils/TimeCoordinate.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include "../Utils/SilentGapDetector.h"
#include "../Utils/PitchCurve.h"
#include "../Inference/RenderCache.h"
#include "../Render/Stage2TimeStretchRebuilder.h"
#include "../Utils/SourceWindow.h"
#include "../Utils/AppLogger.h"
#include "../Utils/UndoManager.h"
#include "../Content/ContentEditCommands.h"
#include "../Content/ContentSnapshotProjection.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <utility>

#if JUCE_MAC
 #include <CoreFoundation/CoreFoundation.h>
#endif

namespace OpenTune {

namespace {

constexpr int kContentPayloadArchiveMagic = 0x4F544143;
constexpr int kContentPayloadArchiveVersionMin = 3;
constexpr int kMaxContentPayloadRecords = 4096;

juce::String araDiagnostic(const OpenTuneDocumentController* controller)
{
    return "ARA-DIAG: dc=" + juce::String::toHexString(reinterpret_cast<uintptr_t>(controller)) + " ";
}

void requireMessageThread(const OpenTuneDocumentController* controller, const char* context) noexcept
{
    if (juce::MessageManager::existsAndIsCurrentThread())
        return;

    AppLogger::logNoThrow(araDiagnostic(controller) + context + " off message thread; ownership contract violated");
    std::terminate();
}

juce::String f0Diagnostic(const OpenTuneDocumentController* controller,
                         const juce::String& modificationId, uint64_t birthRevision)
{
    return araDiagnostic(controller) + "modification=" + modificationId.quoted()
        + " birth=" + juce::String(static_cast<juce::int64>(birthRevision)) + " ";
}

// clone hook 深拷贝项目 content：经 snapshot 投影复制值字段和可编辑真相，
// 可变 PitchCurve 由 contentStateFromSnapshot 重建独立实例（不共享），
// TimeGridSnapshot/分析标量按现有 const 快照语义共享。
// 产物是新 ContentState：contentRevision 从默认 1 开始，不继承源运行时 revision。
ContentState cloneModificationContent(const ContentState& source)
{
    ContentState copy = contentStateFromSnapshot(makeContentSnapshot(source));
    const bool hasCompletedOriginalF0 =
        source.analysis.originalF0State == OriginalF0State::Ready
        && source.analysis.pitchCurve != nullptr
        && source.analysis.pitchCurve->hasOriginalF0Data();

    if (!hasCompletedOriginalF0)
        copy.analysis.clearOriginalAnalysis();

    return copy;
}

} // namespace

struct OpenTuneDocumentController::HostTransportRelayState
{
    explicit HostTransportRelayState(OpenTuneDocumentController& document) : owner(document) {}

    void revoke() noexcept
    {
        alive = false;
#if JUCE_MAC
        if (auto timer = std::exchange(pendingFlush, nullptr))
        {
            CFRunLoopTimerInvalidate(timer);
            CFRelease(timer);
        }
#endif
    }

    OpenTuneDocumentController& owner;
    bool alive = true;
    bool flushScheduled = false;
    double pendingSeekSeconds = 0.0;
    bool pendingRestartIfPlaying = false;
#if JUCE_MAC
    CFRunLoopTimerRef pendingFlush = nullptr;
#endif
};

namespace {

bool isWindowsCubase12Host()
{
#if JUCE_WINDOWS
    if (!juce::PluginHostType{}.isCubase())
        return false;

    const auto hostPath = juce::PluginHostType::getHostPath();
    return hostPath.isNotEmpty() && isCubase12MajorVersion(juce::File(hostPath).getVersion());
#else
    return false;
#endif
}

#if JUCE_MAC
void transportFlushTimerFired(CFRunLoopTimerRef, void* info)
{
    auto flush = std::move(*static_cast<std::function<void()>*>(info));
    flush();
}

bool deferTransportFlush(CFRunLoopTimerRef& pendingFlush, std::function<void()> fn)
{
    // Mouse tracking runs in kCFRunLoopCommonModes. Logic drops playback-controller
    // calls made from that mode, so the flush waits for the default mode.
    auto* holder = new std::function<void()>(std::move(fn));
    CFRunLoopTimerContext context {};
    context.info = holder;
    context.release = [](const void* info) { delete static_cast<const std::function<void()>*>(info); };
    pendingFlush = CFRunLoopTimerCreate(
        kCFAllocatorDefault,
        CFAbsoluteTimeGetCurrent(),
        0,
        0,
        0,
        transportFlushTimerFired,
        &context);
    if (pendingFlush == nullptr)
    {
        // No timer, no flush: emitting from the mouse-tracking run-loop mode is
        // exactly what Logic drops, so the caller reports the rejection instead.
        delete holder;
        return false;
    }

    CFRunLoopAddTimer(CFRunLoopGetMain(), pendingFlush, kCFRunLoopDefaultMode);
    return true;
}
#endif

template <typename Member>
bool playbackMemberCallable(const ARA::ARAPlaybackControllerInterface* iface,
                            bool fieldPresent,
                            Member member) noexcept
{
    if (!fieldPresent)
        return false;
    return iface->*member != nullptr;
}

bool editorRendererOwnsRegion(juce::ARAEditorRenderer* renderer,
                              juce::ARAPlaybackRegion* region) noexcept
{
    if (renderer == nullptr || region == nullptr)
        return false;

    const auto& direct = renderer->getPlaybackRegions<juce::ARAPlaybackRegion>();
    if (std::find(direct.begin(), direct.end(), region) != direct.end())
        return true;

    for (auto* sequence : renderer->getRegionSequences<juce::ARARegionSequence>())
    {
        if (sequence == nullptr)
            continue;
        const auto& inSequence = sequence->getPlaybackRegions<juce::ARAPlaybackRegion>();
        if (std::find(inSequence.begin(), inSequence.end(), region) != inSequence.end())
            return true;
    }
    return false;
}

} // namespace

OpenTuneDocumentController::OpenTuneDocumentController(const ARA::PlugIn::PlugInEntry* entry,
                                                        const ARA::ARADocumentControllerHostInstance* instance)
    : ARADocumentControllerSpecialisation(entry, instance)
    , appPreferences_({}, [this](auto scheme) { audioEditingSchemeChanged(scheme); })
    , contentRenderService_(std::make_shared<ContentRenderService>())
    , resamplingManager_(std::make_shared<ResamplingManager>())
    , transportRelay_(std::make_shared<HostTransportRelayState>(*this))
    , renderTerminalRelay_(std::make_shared<RenderTerminalRelay>())
{
    sharedPlayHeadState_.allowStartupPreRollHold = isWindowsCubase12Host();
    ProcessRenderRuntime::getInstance().retainOwner();
    installDocumentRenderExecution();
    f0Flights_.sink = std::make_shared<AraF0DocumentFlights::CompletionSink>(
        [this](const std::vector<F0TaskId>& ids, const AraF0Result& result) {
            AraF0DocumentFlights::Receivers receivers;
            for (auto id : ids)
                receivers.merge(f0Flights_.take(id));
            for (const auto& receiver : receivers)
                commitF0Completion(receiver.second, result);
        });
    AppLogger::logNoThrow(araDiagnostic(this) + "DocumentController created");
}

OpenTuneDocumentController::~OpenTuneDocumentController()
{
    cancelPendingUpdate();
    // DC/ARA model ownership、F0 completion 和 DC destruction 均在消息线程串行执行。
    requireMessageThread(this, "~OpenTuneDocumentController");
    notePitchAudition_.shutdown();
    documentReception_->controller.store(nullptr, std::memory_order_release);
    AppLogger::logNoThrow(araDiagnostic(this) + "DocumentController destructor begin");
    revokeDocumentF0();
    transportRelay_->revoke();
    renderTerminalRelay_->clear();
    auditionRoute_.keyboardAudition.store(nullptr, std::memory_order_release);
    auditionRoute_.keyboardMixer.store(nullptr, std::memory_order_release);

    // 停止渲染服务：detach execution lease（清 lease、失败收敛排队 job，
    // 等待同步回调和异步 completion 全部归还）。
    if (contentRenderService_)
        contentRenderService_->detachExecutionLease(contentRenderService_.get());

    if (contentRenderService_)
        contentRenderService_->clearAll();

    ProcessRenderRuntime::getInstance().releaseOwner();
    AppLogger::logNoThrow(araDiagnostic(this) + "DocumentController destructor end");
}

void OpenTuneDocumentController::willDestroyDocument(juce::ARADocument*)
{
    requireMessageThread(this, "willDestroyDocument");
    notePitchAudition_.close();
    // Revoke the document reception once: render callbacks the runtime still
    // holds resolve it on the message thread and drop late deliveries.
    documentReception_->controller.store(nullptr, std::memory_order_release);
    // Same instant, same fence for the fan-out: subscribers stop receiving
    // signals even when the roles outlive the document.
    renderTerminalRelay_->clear();
    revokeDocumentF0();
    transportRelay_->revoke();
    AppLogger::logNoThrow(araDiagnostic(this) + "willDestroyDocument");
}

std::optional<SourceWindow> OpenTuneDocumentController::readSourceWindowFromArchive(
    const juce::XmlElement& element,
    const juce::ARAAudioSource& parentSource,
    const ARA::ARARestoreObjectsFilter* hostFilter,
    int archiveVersion)
{
    auto archived = AraContentArchive::readArchivedSourceWindow(element, archiveVersion);
    if (!archived.has_value())
        return std::nullopt;

    auto parentId = juce::String(parentSource.getPersistentID());
    if (hostFilter != nullptr)
    {
        for (ARA::ARASize i = 0; i < hostFilter->audioSourceIDsCount; ++i)
        {
            if (archived->sourcePersistentId != hostFilter->audioSourceArchiveIDs[i])
                continue;

            const auto currentId = juce::String::fromUTF8(hostFilter->audioSourceCurrentIDs != nullptr
                ? hostFilter->audioSourceCurrentIDs[i] : hostFilter->audioSourceArchiveIDs[i]);
            if (currentId != parentId)
                return std::nullopt;
            parentId = currentId;
            break;
        }
    }

    return SourceWindow{0, std::move(parentId), archived->startSeconds, archived->endSeconds};
}

const ContentRenderService* OpenTuneDocumentController::getContentRenderService() const noexcept
{
    return contentRenderService_.get();
}

std::shared_ptr<ContentRenderService> OpenTuneDocumentController::getContentRenderServiceShared() const noexcept
{
    return contentRenderService_;
}

uint64_t OpenTuneDocumentController::requestNotePitchAudition(
    juce::ARAPlaybackRegion* region, PlaybackReadSource source,
    double startSeconds, double endSeconds, float targetHz)
{
    JUCE_ASSERT_MESSAGE_THREAD
    const auto* placement = region != nullptr ? findPlaybackRegion(region) : nullptr;
    if (placement == nullptr)
        return 0;

    const auto& renderers = getDocumentController()->getEditorRenderers<OpenTuneEditorRenderer>();
    for (auto* renderer : renderers)
    {
        const double rate = renderer->preparedSampleRate_.load(std::memory_order_acquire);
        if (rate <= 0.0 || !editorRendererOwnsRegion(renderer, region))
            continue;

        // A concurrent release can reject this owner after the rate check.
        const auto token = notePitchAudition_.requestForRoute(
            renderer->auditionGrant_, placement->regionId,
            renderer == renderers.back() ? std::move(source) : source,
            startSeconds, endSeconds, targetHz, renderer->preparedSampleRate_);
        if (token != 0)
            return token;
    }

    // Only the requesting window can cancel its previous session on failure.
    return 0;
}

void OpenTuneDocumentController::stopNotePitchAudition(uint64_t sessionId)
{
    JUCE_ASSERT_MESSAGE_THREAD
    notePitchAudition_.stopSession(sessionId);
}

void OpenTuneDocumentController::verifyActiveAuditionOwnership()
{
    JUCE_ASSERT_MESSAGE_THREAD
    const auto view = notePitchAudition_.suppressionView();
    const auto activeGen = view.phase.load(std::memory_order_acquire) >> 1;
    if (activeGen == 0)
        return;

    const auto activeRegionId = view.target.load(std::memory_order_acquire);
    juce::ARAPlaybackRegion* activeRegion = nullptr;
    for (const auto& entry : playbackRegions_)
    {
        if (entry.regionId == activeRegionId)
        {
            activeRegion = entry.playbackRegion;
            break;
        }
    }

    OpenTuneEditorRenderer* owner = nullptr;
    for (auto* renderer : getDocumentController()->getEditorRenderers<OpenTuneEditorRenderer>())
    {
        if (renderer->auditionGrant_.load(std::memory_order_acquire) == activeGen)
        {
            owner = renderer;
            break;
        }
    }

    if (owner != nullptr && activeRegion != nullptr && editorRendererOwnsRegion(owner, activeRegion))
        return;

    notePitchAudition_.revokeAll();
}

void OpenTuneDocumentController::setKeyboardAuditionSource(std::shared_ptr<NoteAudition> source)
{
    JUCE_ASSERT_MESSAGE_THREAD
    if (source != nullptr)
        keyboardAuditionSources_.push_back(std::move(source));

    // Retained by keyboardAuditionSources_ for the document lifetime: an audio
    // callback that already loaded the pointer can finish without a lock.
    // Ownership of keyboardMixer is never reset here: the first editor renderer
    // to observe a published source keeps mixing every later source, so two
    // renderers can never mix the same NoteAudition concurrently. Ownership is
    // released only by the owning renderer's destructor.
    auditionRoute_.keyboardAudition.store(
        keyboardAuditionSources_.empty() ? nullptr : keyboardAuditionSources_.back().get(),
        std::memory_order_release);
}

OpenTuneDocumentController::RenderTerminalSubscription
OpenTuneDocumentController::subscribeRenderTerminalCallback(RenderTerminalCallback callback)
{
    JUCE_ASSERT_MESSAGE_THREAD
    return renderTerminalRelay_->subscribe(std::move(callback));
}

void OpenTuneDocumentController::unsubscribeRenderTerminalCallback(RenderTerminalSubscription subscription)
{
    JUCE_ASSERT_MESSAGE_THREAD
    renderTerminalRelay_->unsubscribe(subscription);
}

OpenTuneDocumentController::RenderTerminalRelay::Subscription
OpenTuneDocumentController::RenderTerminalRelay::subscribe(RenderTerminalCallback next)
{
    JUCE_ASSERT_MESSAGE_THREAD
    const auto subscription = nextSubscription++;
    callbacks.emplace(subscription, std::move(next));
    return subscription;
}

void OpenTuneDocumentController::RenderTerminalRelay::unsubscribe(Subscription subscription)
{
    JUCE_ASSERT_MESSAGE_THREAD
    callbacks.erase(subscription);
}

void OpenTuneDocumentController::RenderTerminalRelay::clear()
{
    JUCE_ASSERT_MESSAGE_THREAD
    callbacks.clear();
    lastCompletedRenderGeneration.clear();
}

void OpenTuneDocumentController::RenderTerminalRelay::forgetContent(ContentKey key)
{
    JUCE_ASSERT_MESSAGE_THREAD
    lastCompletedRenderGeneration.erase(key);
}

void OpenTuneDocumentController::RenderTerminalRelay::invoke(
    ContentKey key, RenderSignal signal, uint64_t renderGeneration)
{
    JUCE_ASSERT_MESSAGE_THREAD
    if (callbacks.empty())
        return;
    // A multi-chunk render queues one settled signal per chunk; every queued
    // signal observes a fully settled cache by the time it runs. Claim the
    // success once per key+render generation so only one Completed reaches the
    // editor for the same render generation.
    if (signal == RenderSignal::Completed)
    {
        const auto it = lastCompletedRenderGeneration.find(key);
        if (it != lastCompletedRenderGeneration.end() && it->second == renderGeneration)
            return;
        lastCompletedRenderGeneration[key] = renderGeneration;
    }

    std::vector<Subscription> pending;
    pending.reserve(callbacks.size());
    for (const auto& subscription : callbacks)
        pending.push_back(subscription.first);

    // Snapshot the ids, then copy each callback right before its call: a
    // callback that unsubscribes itself (or another id) is honored for the rest
    // of this round, and a callback that clears the relay leaves nothing to call.
    for (const auto subscription : pending)
    {
        const auto it = callbacks.find(subscription);
        if (it == callbacks.end())
            continue;
        if (auto callback = it->second)
            callback(key, signal);
    }
}

bool OpenTuneDocumentController::PlaybackRegionProjection::isPlaybackRenderable() const noexcept
{
    return contentKey.isValid()
        && endInPlaybackTime > startInPlaybackTime
        && endInModificationTime > startInModificationTime
        && durationInPlaybackTime == durationInModificationTime;
}

std::vector<OpenTuneDocumentController::PlaybackRegionProjection>
OpenTuneDocumentController::getPlaybackRegionProjectionsFor(
    const std::vector<juce::ARAPlaybackRegion*>& playbackRegions) const
{
    std::vector<PlaybackRegionProjection> projections;
    projections.reserve(playbackRegions.size());

    for (auto* playbackRegion : playbackRegions)
    {
        const auto* region = findPlaybackRegion(playbackRegion);
        if (region != nullptr && region->hasValidPlacement())
            projections.push_back(makeProjection(*region));
    }

    return projections;
}

int OpenTuneDocumentController::requestReadAudioForPlaybackRegion(
    juce::ARAPlaybackRegion* playbackRegion)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (playbackRegion == nullptr)
        return -1;

    if (findPlaybackRegion(playbackRegion) == nullptr)
        return -1;

    auto* modification = findAudioModification(playbackRegion->getAudioModification());
    return modification != nullptr ? requestReadAudioForModification(*modification, false, true) : -1;
}

int OpenTuneDocumentController::requestReanalyzeOriginalF0(ContentKey key)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* modification = findAudioModificationByContentKey(key);
    return modification != nullptr ? requestReadAudioForModification(*modification, true, true) : -1;
}

int OpenTuneDocumentController::requestReadAudioForModification(AudioModification& target, bool forceAnalysis, bool userInitiated)
{
    auto* modification = &target;
    if (!modification->hasContentState())
        return -1;

    auto* source = findAudioSource(modification->audioModification->getAudioSource());
    if (forceAnalysis && (source == nullptr || !source->getShape().isValid() || !source->canReadSamples()))
        return -1;

    if (source == nullptr || !source->getShape().isValid())
    {
        const auto reason = source == nullptr
            ? std::string("ARA Read could not resolve its audio source")
            : "ARA Read audio source shape is invalid (channels="
                + std::to_string(source->getShape().numChannels) + ", samples="
                + std::to_string(source->getShape().numSamples) + ", sampleRate="
                + std::to_string(source->getShape().sourceSampleRate) + ")";
        modification->birthState = AudioModificationBirthState::Failed;
        modification->applyOriginalF0State(OriginalF0State::Failed);
        applyOriginalF0FailureReasonToModification(modification->contentKey(), reason);
        return -1;
    }
    if (source->getAraAudioSource()->isDeactivatedForUndoHistory()
        || modification->audioModification->isDeactivatedForUndoHistory())
        return -1;

    if (!source->canReadSamples() && modification->analysisContinuationPending)
        return 0;

    const auto currentStamp = makeF0InputStamp(*source, *modification);

    const bool hasValidF0 = modification->hasReadyOriginalF0();
    const bool sameStamp = modification->originalF0InputStamp == currentStamp;
    const auto task = f0Flights_.taskForReceiver(modification->wrapperGeneration);
    const bool hasLiveReceiver = task.value != 0
        && ProcessF0Runtime::getInstance().araAnalysisQueue()->isActive(task);
    if ((hasLiveReceiver && (sameStamp || forceAnalysis))
        || (!forceAnalysis && sameStamp && hasValidF0
            && modification->birthState == AudioModificationBirthState::Ready))
    {
        AppLogger::log(f0Diagnostic(this, modification->persistentId, modification->birthRevision)
            + "read_audio_same_input");
        return 0;
    }

    // 使用者明確 Read 永遠帶分析意圖。PCM-only 物化的 clip 沒有 Ready F0，
    // 上面的 sameStamp 提前返回不會攔截它，此處重新 birth 並排程 F0 提取。
    if (userInitiated)
        modification->analysisUserInitiated = true;
    const bool materialized = birthContentForModification(*modification, *source, currentStamp, true, forceAnalysis);
    publishDocumentChanges();
    return materialized ? 1 : -1;
}

void OpenTuneDocumentController::collectPlaybackSnapshots()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (contentRenderService_ != nullptr && contentRenderService_->collectPlaybackSnapshots())
        triggerAsyncUpdate();
}

void OpenTuneDocumentController::handleAsyncUpdate()
{
    // Retry once; any remaining readers defer reclamation to the next change.
    if (contentRenderService_ != nullptr)
        contentRenderService_->collectPlaybackSnapshots();
}

void OpenTuneDocumentController::didUpdateRegionSequenceProperties(juce::ARARegionSequence* regionSequence)
{
    // RegionSequence 属性（颜色）变化：projection 每次从 SDK 对象实时读取
    // getEffectiveColor，无需 wrapper 缓存同步；这里只刷新 renderer plan。
    juce::ignoreUnused(regionSequence);
    publishDocumentChanges();
}

void OpenTuneDocumentController::willBeginEditing(juce::ARADocument* document)
{
    juce::ignoreUnused(document);
    // Editing transactions never nest (ARAPlug.cpp:1031 rejects a second
    // begin), so one flag marks the whole transaction.
    editingTransaction_ = true;
}

void OpenTuneDocumentController::didEndEditing(juce::ARADocument* document)
{
    juce::ignoreUnused(document);
    initializePendingNoteTopologies();
    readRestoredAudio(nullptr);
    editingTransaction_ = false;
    publishDocumentChanges();
}

void OpenTuneDocumentController::didUpdateAudioModificationProperties(juce::ARAAudioModification* audioModification)
{
    // 唯一 identity binding 点：doCreateAudioModification hook 只按 host pointer
    // 注册 DTO，persistentID 在其返回后由 SDK updateProperties 写入。
    auto& modification = *findAudioModification(audioModification);
    const bool created = modification.persistentId.isEmpty();
    const auto previousPersistentId = modification.persistentId;
    modification.updateIdentity(audioModification);
    bindAudioModificationIdentity(modification, previousPersistentId);
    auto* parent = audioModification->getAudioSource();
    if (created)
        AppLogger::log(araDiagnostic(this) + "createAudioModification persistentID="
            + modification.persistentId.quoted() + " source=" + juce::String(parent->getPersistentID()).quoted());
    else if (previousPersistentId != modification.persistentId)
        AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
            + "rebind_audio_modification previous=" + previousPersistentId.quoted()
            + " contentId=" + juce::String(static_cast<juce::int64>(modification.contentIdentity.objectId)));
    if (auto* source = findAudioSource(parent))
        modification.attachSource(*source);
    if (created)
        modification.registerNoteTopologyInitialization(
            AudioEditingScheme::usesNotesPrimaryScheme(appPreferences_.getAudioEditingScheme()));
    // Note: birthContentForModification() called lazily on read request, not here

    publishDocumentChanges();
}

void OpenTuneDocumentController::willDeactivateAudioModificationForUndoHistory(
    juce::ARAAudioModification* audioModification, bool deactivate)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& modification = *findAudioModification(audioModification);
    AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
        + "deactivateAudioModificationForUndoHistory edge="
        + (deactivate ? "active->inactive reason=ModificationUndo" : "inactive->active"));
    if (deactivate)
        revokeF0Reception(modification);
}

void OpenTuneDocumentController::willDestroyAudioModification(juce::ARAAudioModification* audioModification)
{
    auto& modification = *findAudioModification(audioModification);
    AppLogger::log(araDiagnostic(this) + "destroyAudioModification persistentID="
        + modification.persistentId.quoted() + " reason=Orphaned");
    revokeF0Reception(modification);
    removeCRSArtifactsForModification(modification);
    renderTerminalRelay_->forgetContent(modification.contentKey());

    // The host has already destroyed the associated playback regions.
    // Keep the persistent ID to ContentKey mapping for a future wrapper.
    audioModifications_.remove_if([audioModification](const AudioModification& m)
                                  {
                                      return m.audioModification == audioModification;
                                  });

    publishDocumentChanges();
}

void OpenTuneDocumentController::didUpdatePlaybackRegionProperties(juce::ARAPlaybackRegion* playbackRegion)
{
    verifyActiveAuditionOwnership();
    ensurePlaybackRegion(playbackRegion);
    publishDocumentChanges();
}

void OpenTuneDocumentController::willDestroyPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion)
{
    removePlaybackRegion(playbackRegion);
    publishDocumentChanges();
}

void OpenTuneDocumentController::didAddPlaybackRegionToAudioModification(
    juce::ARAAudioModification* /*audioModification*/,
    juce::ARAPlaybackRegion* playbackRegion)
{
    // 归属 relationship 由 SDK object 持有，不再写 wrapper 缓存字段；
    // 只保留 host pointer 生命周期索引。
    ensurePlaybackRegion(playbackRegion);
    publishDocumentChanges();
}

void OpenTuneDocumentController::didAddAudioSourceToDocument(juce::ARADocument* /*document*/, juce::ARAAudioSource* audioSource)
{
    const auto& source = ensureAudioSource(audioSource);
    AppLogger::log(araDiagnostic(this) + "createAudioSource persistentID="
        + source.getIdentity().persistentId.quoted());
}

void OpenTuneDocumentController::didUpdateAudioSourceProperties(juce::ARAAudioSource* audioSource)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& source = ensureAudioSource(audioSource);
    const auto previousPersistentId = source.getIdentity().persistentId;
    source.updateFrom(audioSource);
    if (previousPersistentId != source.getIdentity().persistentId)
        AppLogger::log(araDiagnostic(this) + "rebind_audio_source previous="
            + previousPersistentId.quoted() + " current=" + source.getIdentity().persistentId.quoted());
    for (auto& modification : audioModifications_)
        if (modification.audioModification != nullptr && modification.audioModification->getAudioSource() == audioSource)
            modification.attachSource(source);

    publishDocumentChanges();
}

void OpenTuneDocumentController::doUpdateAudioSourceContent(juce::ARAAudioSource* audioSource,
                                                            juce::ARAContentUpdateScopes scopeFlags)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (scopeFlags.affectSamples())
    {
        auto& source = *findAudioSource(audioSource);
        AppLogger::log(araDiagnostic(this) + "audio_source_samples_changed source="
            + source.getIdentity().persistentId.quoted() + " reason=SamplesChanged");
        abortSourceF0(source, AraF0Abort::SamplesChanged);
        source.incrementSampleContentGeneration();
        for (auto& modification : audioModifications_)
        {
            if (modification.hasContentState()
                && modification.audioModification->getAudioSource() == audioSource)
            {
                removeCRSArtifactsForModification(modification);
                modification.clearOriginalAnalysis();
            }
        }
    }

    publishDocumentChanges();
}

void OpenTuneDocumentController::willEnableAudioSourceSamplesAccess(juce::ARAAudioSource* audioSource,
                                                                    bool enable)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& source = *findAudioSource(audioSource);
    // ARA dispatches this hook only when the requested value differs from the current one.
    AppLogger::log(araDiagnostic(this) + "enableAudioSourceSamplesAccess source="
        + source.getIdentity().persistentId.quoted()
        + (enable ? " edge=false->true" : " edge=true->false reason=SamplesDisabled"));
    if (enable)
        return;

    // Birth reads on this thread before submitting F0 with owned PCM.
    // Revoking the reader does not invalidate samples already copied.
    source.clearReaderLease();
}

void OpenTuneDocumentController::didEnableAudioSourceSamplesAccess(juce::ARAAudioSource* audioSource,
                                                                     bool enable)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (enable && !audioSource->isDeactivatedForUndoHistory())
    {
        auto& source = *findAudioSource(audioSource);
        source.createReaderLease();
        // Inside an edit, didEndEditing reads the completed graph.
        if (!getDocumentController()->isHostEditingDocument())
            readRestoredAudio(&source);
    }

    publishDocumentChanges();
}

void OpenTuneDocumentController::willDeactivateAudioSourceForUndoHistory(juce::ARAAudioSource* audioSource,
                                                                        bool deactivate)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& source = *findAudioSource(audioSource);
    AppLogger::log(araDiagnostic(this) + "deactivateAudioSourceForUndoHistory source="
        + source.getIdentity().persistentId.quoted()
        + (deactivate ? " edge=active->inactive reason=SourceUndo" : " edge=inactive->active"));
    if (!deactivate)
        return;

    abortSourceF0(source, AraF0Abort::SourceUndo);
    source.incrementSampleContentGeneration();
    source.clearReaderLease();
}

void OpenTuneDocumentController::didDeactivateAudioSourceForUndoHistory(juce::ARAAudioSource* audioSource,
                                                                       bool deactivate)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    // The host can retain its sample grant across undo/redo. Restore only the reader here.
    if (!deactivate && audioSource->isSampleAccessEnabled())
        findAudioSource(audioSource)->createReaderLease();
}

void OpenTuneDocumentController::willRemovePlaybackRegionFromAudioModification(
    juce::ARAAudioModification* audioModification,
    juce::ARAPlaybackRegion* playbackRegion)
{
    juce::ignoreUnused(audioModification);
    removePlaybackRegion(playbackRegion);
    publishDocumentChanges();
}

void OpenTuneDocumentController::willDestroyAudioSource(juce::ARAAudioSource* audioSource)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto& destroyedSource = *findAudioSource(audioSource);
    AppLogger::log(araDiagnostic(this) + "destroyAudioSource persistentID="
        + destroyedSource.getIdentity().persistentId.quoted() + " reason=Orphaned");
    abortSourceF0(destroyedSource, AraF0Abort::Orphaned);
    // All modifications have already been destroyed. Erasing the source destroys its reader.
    audioSources_.erase(std::remove_if(audioSources_.begin(), audioSources_.end(),
                                       [audioSource](const AudioSource& source)
                                       {
                                           return source.matches(audioSource);
                                       }),
                        audioSources_.end());

    publishDocumentChanges();
}

bool OpenTuneDocumentController::doRestoreObjectsFromStream(juce::ARAInputStream& input,
                                                             const juce::ARARestoreObjectsFilter* filter)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto logPrefix = araDiagnostic(this) + "doRestoreObjectsFromStream";
    const auto* hostFilter = filter->getHostFilter();
    AppLogger::log(logPrefix + " begin documentData="
        + (filter->shouldRestoreDocumentData() ? "true" : "false")
        + " filter=" + (hostFilter != nullptr ? "explicit" : "full"));
    const auto logMapping = [&](const char* object, const juce::String& archiveId, const juce::String& currentId) {
        AppLogger::log(logPrefix + " filter_object=" + object
            + " archive=" + archiveId.quoted() + " current=" + currentId.quoted());
    };
    if (hostFilter != nullptr)
    {
        const auto logMappings = [&](const char* object, ARA::ARASize count,
                                     const ARA::ARAPersistentID* archiveIds,
                                     const ARA::ARAPersistentID* currentIds) {
            AppLogger::log(logPrefix + " filter_object=" + object
                + " count=" + juce::String(static_cast<juce::uint64>(count)));
            for (ARA::ARASize i = 0; i < count; ++i)
                logMapping(object, juce::String::fromUTF8(archiveIds[i]),
                    juce::String::fromUTF8(currentIds != nullptr ? currentIds[i] : archiveIds[i]));
        };
        logMappings("source", hostFilter->audioSourceIDsCount,
                    hostFilter->audioSourceArchiveIDs, hostFilter->audioSourceCurrentIDs);
        logMappings("modification", hostFilter->audioModificationIDsCount,
                    hostFilter->audioModificationArchiveIDs, hostFilter->audioModificationCurrentIDs);
    }
    else
    {
        for (const auto* source : getDocument()->getAudioSources())
        {
            const auto sourceId = juce::String(source->getPersistentID());
            logMapping("source", sourceId, sourceId);
            for (const auto* modification : source->getAudioModifications())
            {
                const auto id = juce::String(modification->getPersistentID());
                logMapping("modification", id, id);
            }
        }
    }

    int total = 0, applied = 0;
    return restoreArchive(input, filter, hostFilter, logPrefix, total, applied);
}

void OpenTuneDocumentController::registerUndoHistory(UndoManager& history)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    undoHistories_.push_back(&history);
}

void OpenTuneDocumentController::unregisterUndoHistory(UndoManager& history) noexcept
{
    undoHistories_.erase(std::remove(undoHistories_.begin(), undoHistories_.end(), &history), undoHistories_.end());
}

bool OpenTuneDocumentController::restoreArchive(juce::InputStream& input,
    const juce::ARARestoreObjectsFilter* filter, const ARA::ARARestoreObjectsFilter* hostFilter,
    const juce::String& logPrefix, int& total, int& applied)
{
    const auto failed = [&] {
        const auto* araInput = dynamic_cast<const juce::ARAInputStream*>(&input);
        return araInput != nullptr && araInput->failed();
    };
    const auto finish = [&](bool ok, size_t appliedCount, const juce::String& detail) {
        AppLogger::log(logPrefix + " end result=" + (ok ? "true" : "false")
            + " applied=" + juce::String(static_cast<juce::uint64>(appliedCount)) + detail);
        if (ok && appliedCount == 0)
            AppLogger::log(logPrefix + " restore_true_zero_applied");
        return ok;
    };

    const int magic = input.readInt();
    const int version = input.readInt();
    const int bindingCount = input.readInt();
    if (failed() || input.getPosition() != 3 * sizeof(int32_t))
        return finish(false, 0, " reason=archive_header_read");
    if (magic != kContentPayloadArchiveMagic)
        return finish(false, 0, " reason=archive_magic");
    if (version < kContentPayloadArchiveVersionMin || version > AraContentArchive::kVersion)
        return finish(false, 0, " reason=archive_version version=" + juce::String(version));
    if (bindingCount < 0 || bindingCount > kMaxContentPayloadRecords)
        return finish(false, 0, " reason=archive_record_count records=" + juce::String(bindingCount));
    total = bindingCount;
    AppLogger::log(logPrefix + " version=" + juce::String(version) + " records=" + juce::String(bindingCount));

    struct PendingRestore
    {
        AudioModification& target;
        const AudioSource& source;
        AraContentArchive::RestoredModificationContent restored;
    };
    std::vector<PendingRestore> pending;
    pending.reserve(bindingCount);
    for (int i = 0; i < bindingCount; ++i)
    {
        const auto start = input.getPosition();
        const auto archivedId = input.readString();
        const auto xmlString = input.readString();
        auto record = " record=" + juce::String(i) + " archive=" + archivedId.quoted();
        const auto reject = [&](const char* reason) {
            return finish(false, 0, record + " decode=failed reason=" + reason);
        };
        if (failed()
            || input.getPosition() - start != static_cast<juce::int64>(archivedId.getNumBytesAsUTF8() + xmlString.getNumBytesAsUTF8() + 2))
            return reject("archive_record_read");

        auto* araTarget = filter != nullptr
            ? filter->getAudioModificationToRestoreStateWithID<juce::ARAAudioModification>(archivedId.toRawUTF8())
            : nullptr;
        auto* target = filter != nullptr
            ? (araTarget != nullptr ? findAudioModification(araTarget) : nullptr)
            : findAudioModification(archivedId);
        if (target == nullptr || (filter == nullptr && target->audioModification->isDeactivatedForUndoHistory()))
        {
            AppLogger::log(logPrefix + record + " decode=skipped_no_target");
            continue;
        }

        auto* parent = target->audioModification->getAudioSource();
        record += " current=" + target->persistentId.quoted()
            + " parent=" + juce::String(parent->getPersistentID()).quoted();
        const auto* source = findAudioSource(parent);
        if (source == nullptr)
            return reject("missing_live_parent");
        const auto xml = juce::XmlDocument::parse(xmlString);
        if (xml == nullptr || !xml->hasTagName("AudioModificationContent"))
            return reject("modification_xml");
        auto sourceWindow = readSourceWindowFromArchive(*xml, *parent, hostFilter, version);
        if (!sourceWindow.has_value())
            return reject("source_window_or_parent_mapping");
        if (filter == nullptr
            && xml->getChildByName("SourceWindow")->getStringAttribute("sourcePersistentId")
                   != sourceWindow->sourcePersistentId)
        {
            AppLogger::log(logPrefix + record + " decode=skipped_source_mismatch");
            continue;
        }

        const auto& shape = source->getShape();
        const auto sourceDuration = shape.durationSeconds();
        if (!std::isfinite(sourceDuration) || sourceWindow->sourceStartSeconds < 0.0
            || sourceWindow->sourceEndSeconds > sourceDuration + 1.0e-6)
            return reject("source_window_outside_parent");

        // The archived seconds stay authoritative. These addresses only validate the readable span.
        const auto windowStartSample = TimeCoordinate::secondsToSamplesNearest(
            sourceWindow->sourceStartSeconds, shape.sourceSampleRate);
        const auto windowEndSample = TimeCoordinate::secondsToSamplesNearest(
            sourceWindow->sourceEndSeconds, shape.sourceSampleRate);
        if (windowStartSample < 0 || windowStartSample >= windowEndSample || windowEndSample > shape.numSamples)
            return reject("source_window_unreadable");

        auto restored = AraContentArchive::restoreAudioModificationContent(
            *xml, std::move(*sourceWindow), version);
        if (!restored.has_value())
            return reject("modification_content");
        const auto& content = restored->content;
        const auto& curve = content.analysis.pitchCurve;
        const auto correctionCount = curve ? curve->getSnapshot()->getCorrectionSegments().size() : 0;
        AppLogger::log(logPrefix + record + " decode=ok analysis_state="
            + juce::String(static_cast<int>(content.analysis.originalF0State))
            + " continuation=" + (restored->analysisContinuationPending ? "true" : "false")
            + " notes=" + juce::String(static_cast<juce::uint64>(content.notes.size()))
            + " correction_segments=" + juce::String(static_cast<juce::uint64>(correctionCount)));
        pending.push_back({*target, *source, std::move(*restored)});
    }

    if (filter == nullptr && !input.isExhausted())
        return finish(false, 0, " reason=archive_trailing_data");

    std::vector<ContentKey> replacedKeys;
    if (filter == nullptr && !undoHistories_.empty())
    {
        replacedKeys.reserve(pending.size());
        for (const auto& entry : pending)
            replacedKeys.push_back(entry.target.contentKey());
    }

    const bool notesPrimary = AudioEditingScheme::usesNotesPrimaryScheme(appPreferences_.getAudioEditingScheme());
    for (auto& entry : pending)
    {
        auto& target = entry.target;
        AppLogger::log(f0Diagnostic(this, target.persistentId, target.birthRevision)
            + "revoke_reception reason=RestoreReplacement");
        revokeF0Reception(target);
        removeCRSArtifactsForModification(target);
        if (filter == nullptr && target.content)
        {
            auto& restored = entry.restored.content;
            restored.notesRevision = target.content->notesRevision + 1;
            restored.pitchRevision = target.content->pitchRevision + 1;
            restored.timeGridRevision = target.content->timeGridRevision + 1;
            restored.contentRevision = target.content->contentRevision + 1;
        }
        target.content = std::move(entry.restored.content);
        target.birthState = AudioModificationBirthState::WaitingForSource;
        target.analysisContinuationPending = entry.restored.analysisContinuationPending;
        target.registerNoteTopologyInitialization(notesPrimary);
        target.originalF0InputStamp.reset();
        target.referenceHarmony.reset();
        target.attachSource(entry.source);
        // Archived F0 is adopted only when its recorded input stamp still
        // matches the live parent source. This is the single decision that reads
        // the archived alias; everything after it runs on the object-based
        // runtime stamp. A mismatch (or a stamp-less older archive) keeps the
        // user's edits, clears the stale analysis and re-enters analysis once
        // through the pending continuation.
        const auto inputStamp = makeF0InputStamp(entry.source, target);
        if (target.hasReadyOriginalF0())
        {
            if (entry.restored.originalF0InputStamp
                && *entry.restored.originalF0InputStamp
                    == makeArchiveComparableStamp(inputStamp, entry.source))
            {
                AppLogger::log(f0Diagnostic(this, target.persistentId, target.birthRevision)
                    + "restore_adopted_archive_f0 stamp="
                    + entry.source.getIdentity().persistentId.quoted());
                target.originalF0InputStamp = inputStamp;
                // harmony 判決與被採用的封存分析同生滅；無屬性的舊版封存保持未知，
                // 由 ReferenceEditor 重新偵測一次後寫回。
                if (entry.restored.referenceHarmony.has_value())
                    target.referenceHarmony = entry.restored.referenceHarmony;
            }
            else
            {
                AppLogger::log(f0Diagnostic(this, target.persistentId, target.birthRevision)
                    + "restore_stamp_mismatch clear_original_analysis reason=RestoreStampMismatch");
                target.clearOriginalAnalysis();
                target.analysisContinuationPending = true;
            }
        }
        else if (!target.analysisContinuationPending)
        {
            // 還原的編輯內容若包含音符或音高校正，這些資料只能由先前的 F0
            // 分析產生：即使 archive 沒有保留 F0（如提取失敗後儲存、舊版本
            // 格式邊界），也推論分析意圖曾存在，以 continuation 重進分析。
            // 品牌新、從未分析的 clip 不會有這些資料，不受影響。
            const auto& restoredContent = target.content;
            const auto& restoredCurve = restoredContent->analysis.pitchCurve;
            const bool hasAnalysisDerivedEdits = !restoredContent->notes.empty()
                || (restoredCurve != nullptr
                    && !restoredCurve->getSnapshot()->getCorrectionSegments().empty());
            if (hasAnalysisDerivedEdits)
            {
                AppLogger::log(f0Diagnostic(this, target.persistentId, target.birthRevision)
                    + "restore_infer_continuation reason=analysis_derived_edits notes="
                    + juce::String(static_cast<juce::uint64>(restoredContent->notes.size())));
                target.analysisContinuationPending = true;
            }
        }
        target.backupAnalysisEvidenceChecked = false;
    }

    applied = static_cast<int>(pending.size());
    if (filter == nullptr && applied != 0)
    {
        if (!undoHistories_.empty())
        {
            std::vector<ContentKey> remaining;
            for (const auto& modification : audioModifications_)
                if (std::find(replacedKeys.begin(), replacedKeys.end(), modification.contentKey()) == replacedKeys.end())
                    remaining.push_back(modification.contentKey());

            // A discarded batch leaves its other clips without a replay step.
            // Histories are per processor, with no shared ordering.
            size_t previousSize;
            do
            {
                previousSize = replacedKeys.size();
                for (const auto* history : undoHistories_)
                    history->expandDependentContents(replacedKeys, remaining);
            } while (!remaining.empty() && replacedKeys.size() != previousSize);
        }
        for (auto* history : undoHistories_)
            history->pruneActionsDependingOnContents(replacedKeys);
        readRestoredAudio(nullptr);
        for (const auto& entry : pending)
            entry.target.audioModification->notifyContentChanged(
                juce::ARAContentUpdateScopes::samplesAreAffected()
                    + juce::ARAContentUpdateScopes::notesAreAffected()
                    + juce::ARAContentUpdateScopes::tuningIsAffected(), true);
        getDocumentController()->notifyDocumentDataChanged();
    }
    if (!pending.empty())
        publishDocumentChanges();
    return finish(true, pending.size(), {});
}

bool OpenTuneDocumentController::doStoreObjectsToStream(juce::ARAOutputStream& output,
                                                          const juce::ARAStoreObjectsFilter* filter)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto logPrefix = araDiagnostic(this) + "doStoreObjectsToStream";
    const auto& sources = filter->getAudioSourcesToStore();
    const auto& modifications = filter->getAudioModificationsToStore();
    juce::StringArray sourceIds, modificationIds;
    for (const auto* source : sources)
        sourceIds.add(juce::String(source->getPersistentID()).quoted());

    std::vector<const AudioModification*> bindings;
    bindings.reserve(modifications.size());
    for (auto* araMod : modifications)
    {
        const auto id = juce::String(araMod->getPersistentID());
        modificationIds.add(id.quoted());
        const auto* modification = findAudioModification(id);
        if (modification != nullptr && modification->hasContentState())
            bindings.push_back(modification);
    }
    AppLogger::log(logPrefix + " documentData=" + (filter->shouldStoreDocumentData() ? "true" : "false")
        + " source_count=" + juce::String(sourceIds.size()) + " sources=[" + sourceIds.joinIntoString(", ") + "]"
        + " modification_count=" + juce::String(modificationIds.size()) + " modifications=["
        + modificationIds.joinIntoString(", ") + "] records="
        + juce::String(static_cast<juce::uint64>(bindings.size())));

    if (!ProjectBackup::ArchiveCapture::coversDocument(*this, *filter))
        return writeArchive(output, bindings, logPrefix);
    ProjectBackup::ArchiveCapture capture(output);
    if (!writeArchive(capture, bindings, logPrefix))
        return false;
    capture.queueBackup(*this);
    return true;
}

bool OpenTuneDocumentController::writeArchive(juce::OutputStream& output,
    const std::vector<const AudioModification*>& bindings, const juce::String& logPrefix) const
{
    if (bindings.size() > static_cast<size_t>(kMaxContentPayloadRecords))
        return false;

    bool ok = output.writeInt(kContentPayloadArchiveMagic);
    ok = output.writeInt(AraContentArchive::kVersion) && ok;
    ok = output.writeInt(static_cast<int>(bindings.size())) && ok;

    for (const auto* modification : bindings)
    {
        AppLogger::log(logPrefix + " modification=" + modification->persistentId.quoted()
            + " notes=" + juce::String(static_cast<juce::uint64>(modification->content->notes.size())));
        ok = output.writeString(modification->persistentId) && ok;

        // The archived stamp names the source the archived analysis belongs to:
        // the live alias at save time plus the runtime input identity.
        std::optional<AraContentArchive::ArchivedF0InputStamp> archivedStamp;
        if (const auto* source = findAudioSource(modification->audioModification->getAudioSource());
            source != nullptr && modification->originalF0InputStamp.has_value())
            archivedStamp = makeArchiveComparableStamp(*modification->originalF0InputStamp, *source);

        juce::XmlElement el("AudioModificationContent");
        AraContentArchive::serializeAudioModificationContent(*modification->content,
                                                              modification->analysisContinuationPending,
                                                              archivedStamp,
                                                              modification->referenceHarmony,
                                                              el);
        ok = output.writeString(el.toString()) && ok;
    }

    return ok;
}

juce::ARAAudioModification* OpenTuneDocumentController::doCreateAudioModification(
    juce::ARAAudioSource* audioSource,
    ARA::ARAAudioModificationHostRef hostRef,
    const juce::ARAAudioModification* optionalModificationToClone)
{
    auto* modification = new juce::ARAAudioModification(audioSource, hostRef, optionalModificationToClone);

    // SDK 在本 hook 返回后才 updateProperties（写入新 persistentID）并调用
    // didUpdateAudioModificationProperties。此处只按 host pointer 注册 DTO：
    // identity binding 由 didUpdate 唯一负责，clone 内容不得依赖 persistent ID。
    AudioModification dto;
    dto.audioModification = modification;
    dto.wrapperGeneration = nextWrapperGeneration_++;

    if (optionalModificationToClone != nullptr)
    {
        auto* sourceDto = findAudioModification(
            const_cast<juce::ARAAudioModification*>(optionalModificationToClone));
        if (sourceDto != nullptr && sourceDto->hasContentState())
        {
            // 深拷贝项目 content，不读 PCM、不启动 F0、不通知 host。
            dto.content = cloneModificationContent(*sourceDto->content);
            dto.birthState = AudioModificationBirthState::WaitingForSource;
            dto.originalF0InputStamp = sourceDto->originalF0InputStamp;
            // harmony 判決跟隨被複製的分析：同一 stamp 表示同一輸入，clone 免重跑偵測。
            dto.referenceHarmony = sourceDto->referenceHarmony;
        }
    }

    audioModifications_.push_back(std::move(dto));
    return modification;
}

juce::ARAPlaybackRenderer* OpenTuneDocumentController::doCreatePlaybackRenderer()
{
    auto* renderer = new OpenTunePlaybackRenderer(getDocumentController(), this,
                                                   notePitchAudition_.suppressionView());
    renderer->refreshRenderPlanFromDocument();
    return renderer;
}

juce::ARAEditorRenderer* OpenTuneDocumentController::doCreateEditorRenderer()
{
    return new OpenTuneEditorRenderer(getDocumentController(), *this, notePitchAudition_);
}

juce::ARAEditorView* OpenTuneDocumentController::doCreateEditorView()
{
    return new juce::ARAEditorView(getDocumentController());
}

AudioSource* OpenTuneDocumentController::findAudioSource(juce::ARAAudioSource* audioSource)
{
    const auto it = std::find_if(audioSources_.begin(), audioSources_.end(),
                                 [audioSource](const AudioSource& source)
                                 {
                                     return source.matches(audioSource);
                                 });
    return it != audioSources_.end() ? &*it : nullptr;
}

const AudioSource* OpenTuneDocumentController::findAudioSource(juce::ARAAudioSource* audioSource) const
{
    const auto it = std::find_if(audioSources_.begin(), audioSources_.end(),
                                 [audioSource](const AudioSource& source)
                                 {
                                     return source.matches(audioSource);
                                 });
    return it != audioSources_.end() ? &*it : nullptr;
}

AudioSource& OpenTuneDocumentController::ensureAudioSource(juce::ARAAudioSource* audioSource)
{
    if (auto* existing = findAudioSource(audioSource))
        return *existing;

    AudioSource source;
    source.updateFrom(audioSource);
    audioSources_.push_back(std::move(source));
    return audioSources_.back();
}

AudioModification* OpenTuneDocumentController::findAudioModification(const juce::String& persistentId)
{
    const auto it = std::find_if(audioModifications_.begin(), audioModifications_.end(),
                                 [&persistentId](const AudioModification& modification)
                                 {
                                     return modification.persistentId == persistentId;
                                 });
    return it != audioModifications_.end() ? &*it : nullptr;
}

ContentKey OpenTuneDocumentController::makeAudioModificationContentKey(const juce::String& persistentId)
{
    if (persistentId.isEmpty())
        return {};

    const auto existingId = araObjectIdsByPersistentId_.find(persistentId);
    if (existingId != araObjectIdsByPersistentId_.end())
        return {DomainKind::ARAAudioModification, existingId->second, 0};

    uint64_t objectId = static_cast<uint64_t>(persistentId.hashCode64());
    if (objectId == 0)
        objectId = 1469598103934665603ULL;

    while (true)
    {
        const auto existingPersistentId = araPersistentIdsByObjectId_.find(objectId);
        if (existingPersistentId == araPersistentIdsByObjectId_.end()
            || existingPersistentId->second == persistentId)
            break;

        objectId = objectId * 1099511628211ULL + 1469598103934665603ULL;
        if (objectId == 0)
            objectId = 1;
    }

    araPersistentIdsByObjectId_[objectId] = persistentId;
    araObjectIdsByPersistentId_[persistentId] = objectId;
    return {DomainKind::ARAAudioModification, objectId, 0};
}

void OpenTuneDocumentController::bindAudioModificationIdentity(AudioModification& modification,
                                                               const juce::String& previousPersistentId)
{
    if (!modification.contentIdentity.isValid())
    {
        modification.contentIdentity = makeAudioModificationContentKey(modification.persistentId);
        return;
    }

    // Mint once. The host may rewrite a live object's persistentId inside the
    // document (ARAInterface.h updateAudioSourceProperties / …Modification…), so
    // the identity stays with the object and only the alias tables move.
    if (previousPersistentId == modification.persistentId)
        return;

    if (previousPersistentId.isNotEmpty())
        araObjectIdsByPersistentId_.erase(previousPersistentId);
    if (modification.persistentId.isNotEmpty())
    {
        // A destroyed wrapper keeps its alias → objectId record so a later wrapper
        // can inherit the identity. Once a live wrapper takes that alias over, the
        // dead record stops claiming it, keeping both tables consistent.
        const auto claimed = araObjectIdsByPersistentId_.find(modification.persistentId);
        if (claimed != araObjectIdsByPersistentId_.end()
            && claimed->second != modification.contentIdentity.objectId)
            araPersistentIdsByObjectId_.erase(claimed->second);
        araObjectIdsByPersistentId_[modification.persistentId] = modification.contentIdentity.objectId;
    }
    araPersistentIdsByObjectId_[modification.contentIdentity.objectId] = modification.persistentId;
}

const AudioModification* OpenTuneDocumentController::findAudioModification(juce::ARAAudioModification* audioModification) const
{
    const auto it = std::find_if(audioModifications_.begin(), audioModifications_.end(),
                                 [audioModification](const AudioModification& modification)
                                 {
                                     return modification.audioModification == audioModification;
                                 });
    return it != audioModifications_.end() ? &*it : nullptr;
}

AudioModification* OpenTuneDocumentController::findAudioModification(juce::ARAAudioModification* audioModification)
{
    return const_cast<AudioModification*>(
        std::as_const(*this).findAudioModification(audioModification));
}

AudioModification* OpenTuneDocumentController::findAudioModificationByContentKey(const ContentKey& key)
{
    const auto it = std::find_if(audioModifications_.begin(), audioModifications_.end(),
                                 [&key](const AudioModification& modification)
                                 {
                                     return modification.contentKey() == key;
                                 });
    return it != audioModifications_.end() ? &*it : nullptr;
}

const AudioModification* OpenTuneDocumentController::findAudioModificationByContentKey(const ContentKey& key) const
{
    const auto it = std::find_if(audioModifications_.begin(), audioModifications_.end(),
                                 [&key](const AudioModification& modification)
                                 {
                                     return modification.contentKey() == key;
                                 });
    return it != audioModifications_.end() ? &*it : nullptr;
}

PlaybackRegion* OpenTuneDocumentController::findPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion)
{
    const auto it = std::find_if(playbackRegions_.begin(), playbackRegions_.end(),
                                 [playbackRegion](const PlaybackRegion& region)
                                 {
                                     return region.playbackRegion == playbackRegion;
                                 });
    return it != playbackRegions_.end() ? &*it : nullptr;
}

const PlaybackRegion* OpenTuneDocumentController::findPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion) const
{
    const auto it = std::find_if(playbackRegions_.begin(), playbackRegions_.end(),
                                 [playbackRegion](const PlaybackRegion& region)
                                 {
                                     return region.playbackRegion == playbackRegion;
                                 });
    return it != playbackRegions_.end() ? &*it : nullptr;
}

PlaybackRegion& OpenTuneDocumentController::ensurePlaybackRegion(juce::ARAPlaybackRegion* playbackRegion)
{
    if (auto* existing = findPlaybackRegion(playbackRegion))
        return *existing;

    PlaybackRegion region;
    region.playbackRegion = playbackRegion;
    region.regionId = nextPlaybackRegionId_++;
    playbackRegions_.push_back(std::move(region));
    return playbackRegions_.back();
}

OpenTuneDocumentController::PlaybackRegionProjection
OpenTuneDocumentController::makeProjection(const PlaybackRegion& placement) const
{
    PlaybackRegionProjection projection;

    auto* playbackRegion = placement.playbackRegion;
    if (playbackRegion == nullptr)
        return projection;

    projection.playbackRegion = playbackRegion;
    projection.regionId = placement.regionId;

    // 唯一读取点：DC 消息线程 projection/render plan 构建路径。
    // 音频线程/RenderWorker 只消费 projection 快照，不访问 SDK object。
    projection.startInPlaybackTime = playbackRegion->getStartInPlaybackTime();
    projection.endInPlaybackTime = playbackRegion->getEndInPlaybackTime();
    projection.startInModificationTime = playbackRegion->getStartInAudioModificationTime();
    projection.endInModificationTime = playbackRegion->getEndInAudioModificationTime();
    projection.durationInPlaybackTime = playbackRegion->getDurationInPlaybackTime();
    projection.durationInModificationTime = playbackRegion->getDurationInAudioModificationTime();

    // ARA 标准有效颜色：getEffectiveColor 回退链仅为 region 自身 color →
    // RegionSequence color（ARA_Library/PlugIn/ARAPlug.cpp:588-594），无 musical
    // context 一级。空值表示无颜色。ARAColor 为 0.0f~1.0f 的 RGB float，不透明
    // 投影为 alpha=1.0f 的 juce::Colour。
    if (const ARA::ARAColor* color = playbackRegion->getEffectiveColor())
        projection.displayColour = juce::Colour::fromFloatRGBA(color->r, color->g, color->b, 1.0f);
    else
        projection.displayColour = std::nullopt;

    // 归属走 region 持有的 modification 对象，不走别名：宿主改写 persistentId
    // 与属性回调到达之间没有窗口期。
    const auto* modification = findAudioModification(playbackRegion->getAudioModification());
    if (modification == nullptr)
        return projection;

    projection.contentKey = modification->contentKey();
    if (modification->hasContentState()) {
        projection.contentProjection = {
            projection.startInPlaybackTime,
            projection.durationInPlaybackTime,
            projection.startInModificationTime - modification->content->sourceWindow.sourceStartSeconds,
            projection.durationInModificationTime};
    }
    return projection;
}

void OpenTuneDocumentController::publishDocumentChanges(bool refreshRenderPlans)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    // Inside an editing transaction the changes stay unpublished: the
    // transaction end publishes the final state once.
    if (editingTransaction_)
        return;

    presentationChanges_.sendChangeMessage();
    if (refreshRenderPlans)
    {
        if (auto* araDocumentController = getDocumentController())
            for (auto* renderer : araDocumentController->getPlaybackRenderers<juce::ARAPlaybackRenderer>())
                static_cast<OpenTunePlaybackRenderer*>(renderer)->refreshRenderPlanFromDocument();
    }
    collectPlaybackSnapshots();
}

bool OpenTuneDocumentController::publishPlaybackReadSourceForModification(
    AudioModification& modification,
    NativePcmSource nativeSource,
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer,
    int64_t firstCanonicalSample)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (contentRenderService_ == nullptr)
        return false;

    if (nativeSource.buffer == nullptr || canonicalBuffer == nullptr)
        return false;

    if (!modification.hasContentState())
        return false;

    const auto key = modification.contentKey();

    auto readSource = makePlaybackReadSource(
        key,
        modification.snapshotContent(),
        std::move(nativeSource),
        std::move(canonicalBuffer),
        TimeCoordinate::kRenderSampleRate,
        firstCanonicalSample,
        contentRenderService_->getOrCreateRenderCache(key),
        contentRenderService_->getTimeStretchCache());

    contentRenderService_->publishPlaybackSource(key, std::move(readSource));
    contentRenderService_->enqueueStage2Rebuild(key);

    // The plan freezes the published source view; a new publication is the
    // event that refreshes it.
    publishDocumentChanges();
    return true;
}

void OpenTuneDocumentController::audioEditingSchemeChanged(AudioEditingScheme::Scheme scheme)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const bool notesPrimary = AudioEditingScheme::usesNotesPrimaryScheme(scheme);
    for (auto& modification : audioModifications_)
        modification.registerNoteTopologyInitialization(notesPrimary);

    if (notesPrimary && !getDocumentController()->isHostEditingDocument())
        initializePendingNoteTopologies();
    // Scheme switch re-registers (and may initialize) each modification's note
    // topology, so this is a model change: it publishes through the single
    // entry and refreshes the frozen render plans.
    publishDocumentChanges();
}

void OpenTuneDocumentController::initializePendingNoteTopologies()
{
    for (auto& modification : audioModifications_)
        initializePendingNoteTopology(modification);
}

bool OpenTuneDocumentController::initializePendingNoteTopology(AudioModification& modification)
{
    if (!modification.noteTopologyInitPending
        || !modification.hasReadyOriginalF0()
        || modification.content->noteTopologyInitialized
        || modification.audioModification->isDeactivatedForUndoHistory()
        || modification.audioModification->getAudioSource()->isDeactivatedForUndoHistory())
        return false;

    return generateNotesOnly(modification, {});
}

bool OpenTuneDocumentController::generateNotesOnly(ContentKey key, const NoteGeneratorParams& params)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    auto* modification = findAudioModificationByContentKey(key);
    return modification != nullptr && modification->hasContentState() && generateNotesOnly(*modification, params);
}

bool OpenTuneDocumentController::generateNotesOnly(AudioModification& modification, const NoteGeneratorParams& params)
{
    const auto snapshot = modification.snapshotContent();
    const auto patch = ContentEditCommands::planGenerateNotesOnly(*snapshot, params);
    if (!patch)
        return false;

    applyContentToModification(modification.contentKey(),
                               mergeNotesRange(snapshot->notes, patch->affectedRange, patch->afterNotesInRange),
                               nullptr);
    requestFullModificationRender(modification.contentKey());
    return true;
}

void OpenTuneDocumentController::ensureBackupAnalysisEvidenceLoaded()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (backupAnalysisEvidence_.has_value())
        return;
    backupAnalysisEvidence_ = ProjectBackup::loadNewestBackupAnalysisEvidence(
        ProjectBackup::directoryFor(*this));
    AppLogger::log(araDiagnostic(this) + "backup_analysis_evidence records="
        + juce::String(static_cast<juce::uint64>(backupAnalysisEvidence_->size())));
}

void OpenTuneDocumentController::applyBackupAnalysisEvidenceIfPresent(AudioModification& modification,
                                                                      const AudioSource& source)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (modification.backupAnalysisEvidenceChecked)
        return;
    modification.backupAnalysisEvidenceChecked = true;

    // 已帶分析意圖（archive continuation / Ready F0）的 modification 不需要
    // 備份證據；品牌新、從未分析的 clip 在備份中也不會有分析證據，因而不受影響。
    if (modification.analysisContinuationPending || modification.hasReadyOriginalF0()
        || modification.persistentId.isEmpty() || !modification.hasContentState())
        return;

    ensureBackupAnalysisEvidenceLoaded();
    const auto it = backupAnalysisEvidence_->find(modification.persistentId);
    if (it == backupAnalysisEvidence_->end())
        return;
    const auto& evidence = it->second;

    // 證據必須指向同一個 audio source，且 clip 視窗一致；帶 F0 stamp 的記錄
    // 還要比對來源形狀，避免把不同錄音素材的舊分析意圖套用到現行內容上。
    // sourceSampleGeneration 是每次執行重新計數的執行期值，不比對。
    const auto& shape = source.getShape();
    const auto& window = modification.content->sourceWindow;
    constexpr double windowTolerance = 1.0e-6;
    const bool sameWindow = std::abs(evidence.windowStartSeconds - window.sourceStartSeconds) <= windowTolerance
        && std::abs(evidence.windowEndSeconds - window.sourceEndSeconds) <= windowTolerance;
    const bool shapeMatches = evidence.numSamples == 0
        || (evidence.numSamples == shape.numSamples
            && evidence.numChannels == shape.numChannels
            && std::abs(evidence.sourceSampleRate - shape.sourceSampleRate) <= 1.0e-6);
    if (evidence.parentSourcePersistentId != source.getIdentity().persistentId
        || !sameWindow || !shapeMatches)
        return;

    modification.analysisContinuationPending = true;
    AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
        + "backup_analysis_evidence_applied source=" + evidence.parentSourcePersistentId.quoted());
}

void OpenTuneDocumentController::readRestoredAudio(const AudioSource* enabledSource)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    // Permission never creates F0 intent. But playback is not analysis: any
    // unmaterialized modification with at least one valid playback region gets
    // its PCM materialized here so clips never render as silence. F0 extraction
    // still requires archived continuation/Ready F0 or an explicit user Read.
    for (auto& mod : audioModifications_)
    {
        if (mod.birthState != AudioModificationBirthState::WaitingForSource)
            continue;

        auto* parent = mod.audioModification->getAudioSource();
        const auto* source = findAudioSource(parent);
        if (source == nullptr
            || (enabledSource != nullptr && source != enabledSource)
            || !source->canReadSamples()
            || parent->isDeactivatedForUndoHistory()
            || mod.audioModification->isDeactivatedForUndoHistory())
            continue;

        const auto currentStamp = makeF0InputStamp(*source, mod);
        const bool hasReadyF0 = mod.hasReadyOriginalF0();
        bool analysisIntent = mod.analysisContinuationPending;

        // document controller 重新綁定後，host 可能完全不送 archive restore：
        // 這時備份中的分析證據是唯一訊號，證明此 clip 曾經分析過。
        // 僅對沒有任何分析意圖的 modification 檢查一次。
        if (!analysisIntent && !hasReadyF0)
        {
            applyBackupAnalysisEvidenceIfPresent(mod, *source);
            analysisIntent = mod.analysisContinuationPending;
        }

        const bool hasValidRegion = std::any_of(playbackRegions_.begin(), playbackRegions_.end(),
            [&](const PlaybackRegion& region) {
                return region.hasValidPlacement()
                    && region.playbackRegion->getAudioModification() == mod.audioModification;
            });

        if (!analysisIntent)
        {
            // 無分析意圖時只物化 PCM 供播放 passthrough：需要 valid playback
            // region；已物化且 stamp 相符的 Ready 內容不重複物化。
            if (!hasValidRegion)
                continue;
            if (hasReadyF0 && mod.originalF0InputStamp == currentStamp)
                analysisIntent = true;
            // 已物化 Ready F0 但 stamp 不符（理論邊界）：內容仍可 passthrough
            // 物化，F0 則由 birth 的 stamp 邏輯清除，不帶分析意圖。
        }

        const auto playbackBirth = !analysisIntent;
        if (playbackBirth)
            AppLogger::log(f0Diagnostic(this, mod.persistentId, mod.birthRevision)
                + "materialize_playback reason=no_analysis_intent");
        birthContentForModification(mod, *source, currentStamp, analysisIntent);
    }
}

OriginalF0InputStamp OpenTuneDocumentController::makeF0InputStamp(const AudioSource& source, const AudioModification& modification)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    OriginalF0InputStamp stamp;
    stamp.sourceObject = source.getAraAudioSource();
    stamp.sourceSampleGeneration = source.getSampleContentGeneration();
    stamp.sourceSampleRate = source.getShape().sourceSampleRate;
    stamp.numSamples = source.getShape().numSamples;
    stamp.numChannels = source.getShape().numChannels;
    if (modification.hasContentState())
    {
        stamp.sourceStartSeconds = modification.content->sourceWindow.sourceStartSeconds;
        stamp.sourceEndSeconds = modification.content->sourceWindow.sourceEndSeconds;
    }
    return stamp;
}

AraContentArchive::ArchivedF0InputStamp OpenTuneDocumentController::makeArchiveComparableStamp(
    const OriginalF0InputStamp& input, const AudioSource& source)
{
    AraContentArchive::ArchivedF0InputStamp stamp;
    stamp.sourcePersistentId = source.getIdentity().persistentId;
    stamp.sourceSampleGeneration = input.sourceSampleGeneration;
    stamp.sourceStartSeconds = input.sourceStartSeconds;
    stamp.sourceEndSeconds = input.sourceEndSeconds;
    stamp.sourceSampleRate = input.sourceSampleRate;
    stamp.numSamples = input.numSamples;
    stamp.numChannels = input.numChannels;
    return stamp;
}

bool OpenTuneDocumentController::birthContentForModification(AudioModification& modification,
                                                            const AudioSource& source,
                                                            const OriginalF0InputStamp& currentStamp,
                                                            bool analysisIntent, bool forceAnalysis)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& content = *modification.content;
    const bool alreadyHasF0 = !forceAnalysis && modification.originalF0InputStamp == currentStamp
        && modification.hasReadyOriginalF0();
    const bool wasPending = modification.analysisContinuationPending;
    // extract 為 true 的 birth 才建立 F0 分析：使用者明確 Read、保存的
    // continuation 或 recovery 恢復的 continuation。passthrough 物化
    // （analysisIntent=false）只讀 PCM、發布播放視圖，不排程分析。
    const bool extract = analysisIntent && !alreadyHasF0;
    modification.registerNoteTopologyInitialization(
        AudioEditingScheme::usesNotesPrimaryScheme(appPreferences_.getAudioEditingScheme()));
    AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
        + "revoke_reception reason=Birth");
    revokeF0Reception(modification);
    AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
        + (extract ? "birth_analyze" : "birth_materialize")
        + " analysis_intent=" + (analysisIntent ? "true" : "false")
        + " already_has_f0=" + (alreadyHasF0 ? "true" : "false"));
    if (!alreadyHasF0)
    {
        removeCRSArtifactsForModification(modification);
        if (modification.originalF0InputStamp.has_value() && modification.originalF0InputStamp != currentStamp)
            AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
                + "clear_original_analysis reason=stamp_mismatch");
        modification.clearOriginalAnalysis();
    }

    const auto failBirth = [this, &modification, extract](std::string reason) {
        modification.birthState = AudioModificationBirthState::Failed;
        if (extract)
        {
            modification.applyOriginalF0State(OriginalF0State::Failed);
            applyOriginalF0FailureReasonToModification(
                modification.contentKey(), std::move(reason));
        }
        return false;
    };

    // The window carries the span this content was taken from; the source alias
    // inside it is an archive declaration, never a birth condition.
    if (content.sourceWindow.durationSeconds() <= 0.0)
        return failBirth("ARA source window has no span (persistentId="
            + content.sourceWindow.sourcePersistentId.toStdString()
            + ", startSeconds=" + std::to_string(content.sourceWindow.sourceStartSeconds)
            + ", endSeconds=" + std::to_string(content.sourceWindow.sourceEndSeconds) + ")");

    const auto& sourceShape = source.getShape();
    if (!sourceShape.isValid())
        return failBirth("ARA audio source shape is invalid (channels="
            + std::to_string(sourceShape.numChannels) + ", samples="
            + std::to_string(sourceShape.numSamples) + ", sampleRate="
            + std::to_string(sourceShape.sourceSampleRate) + ")");

    if (!source.canReadSamples())
    {
        modification.birthState = AudioModificationBirthState::WaitingForSource;
        // 只有分析意圖值得跨 sample-access 空窗保留；passthrough 物化不需
        // continuation，下個合法 grant 會由 readRestoredAudio 重新嘗試物化。
        modification.analysisContinuationPending = extract;
        if (modification.analysisContinuationPending && !wasPending)
            modification.audioModification->notifyContentChanged(juce::ARAContentUpdateScopes::tuningIsAffected(), true);
        return false;
    }

    if (!alreadyHasF0)
        modification.referenceHarmony.reset();
    modification.originalF0InputStamp = currentStamp;

    // 1. Authoritative source window. Seconds stay untouched; sample addresses
    //    below are derived operation coordinates.
    const auto sourceWindow = content.sourceWindow;

    const double sourceSampleRate = sourceShape.sourceSampleRate;
    const int numChannels = sourceShape.numChannels;
    const uint64_t audioRevision = source.getSampleContentGeneration();

    // 2. Retain the actual native PCM. A full-source read is reused by every
    //    modification of the same source object and sample content generation
    //    through the already-published CRS views.
    NativePcmSource nativeSource;
    nativeSource.buffer = findReusableNativePcm(modification, source);
    if (nativeSource.buffer == nullptr)
    {
        if (sourceShape.numSamples > static_cast<int64_t>(std::numeric_limits<int>::max()))
            return failBirth("ARA source is too large for a native PCM buffer (samples="
                + std::to_string(sourceShape.numSamples) + ")");

        juce::AudioBuffer<float> nativePcm(numChannels, static_cast<int>(sourceShape.numSamples));

        constexpr int64_t kChunkSamples = 32768;
        int64_t readOffset = 0;
        while (readOffset < sourceShape.numSamples)
        {
            const int64_t chunkSamples = std::min(kChunkSamples, sourceShape.numSamples - readOffset);
            const int chunkOffset = static_cast<int>(readOffset);

            std::vector<void*> channelPointers(static_cast<size_t>(numChannels));
            for (int ch = 0; ch < numChannels; ++ch)
                channelPointers[static_cast<size_t>(ch)] = nativePcm.getWritePointer(ch, chunkOffset);

            if (!source.readAudioSamples(readOffset, static_cast<int>(chunkSamples), channelPointers.data()))
            {
                return failBirth("ARA host audio reader failed (startSample="
                    + std::to_string(readOffset) + ", samples="
                    + std::to_string(chunkSamples) + ", channels="
                    + std::to_string(numChannels) + ")");
            }

            readOffset += chunkSamples;
        }

        nativeSource.buffer = std::make_shared<const juce::AudioBuffer<float>>(std::move(nativePcm));
    }

    nativeSource.sampleRate = sourceSampleRate;
    nativeSource.firstSourceSample = 0;
    nativeSource.audioRevision = audioRevision;
    content.nativeSource = nativeSource;

    // 3. Canonical editing input derived directly from the native PCM. Its first
    //    element is the Q projection of the authoritative window start.
    const double canonicalRate = TimeCoordinate::kRenderSampleRate;
    const int64_t firstCanonicalSample =
        TimeCoordinate::secondsToSamplesNearest(sourceWindow.sourceStartSeconds, canonicalRate);
    const int64_t canonicalEndSample = std::max(firstCanonicalSample + 1,
        TimeCoordinate::secondsToSamplesNearest(sourceWindow.sourceEndSeconds, canonicalRate));
    const int64_t canonicalLength = canonicalEndSample - firstCanonicalSample;

    if (canonicalLength > static_cast<int64_t>(std::numeric_limits<int>::max()))
    {
        return failBirth("ARA source window exceeds canonical buffer capacity (firstCanonical="
            + std::to_string(firstCanonicalSample) + ", endCanonical="
            + std::to_string(canonicalEndSample) + ")");
    }

    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer;
    if (sourceSampleRate == canonicalRate)
    {
        const int64_t localStart = firstCanonicalSample - nativeSource.firstSourceSample;
        const int64_t available = nativeSource.buffer->getNumSamples() - localStart;
        const int64_t copyLength = std::min(canonicalLength, available);
        if (copyLength <= 0)
        {
            return failBirth("ARA source window lies outside the native PCM (localStart="
                + std::to_string(localStart) + ", nativeSamples="
                + std::to_string(nativeSource.buffer->getNumSamples()) + ")");
        }

        if (localStart == 0 && copyLength == nativeSource.buffer->getNumSamples())
        {
            canonicalBuffer = nativeSource.buffer;
        }
        else
        {
            juce::AudioBuffer<float> sliced(numChannels, static_cast<int>(copyLength));
            for (int ch = 0; ch < numChannels; ++ch)
                sliced.copyFrom(ch, 0, *nativeSource.buffer,
                                ch % nativeSource.buffer->getNumChannels(),
                                static_cast<int>(localStart),
                                static_cast<int>(copyLength));
            canonicalBuffer = std::make_shared<const juce::AudioBuffer<float>>(std::move(sliced));
        }
    }
    else
    {
        juce::AudioBuffer<float> converted(numChannels, static_cast<int>(canonicalLength));
        for (int ch = 0; ch < numChannels; ++ch)
        {
            auto resampledData = resamplingManager_->resampleRange(
                nativeSource.buffer->getReadPointer(ch),
                static_cast<size_t>(nativeSource.buffer->getNumSamples()),
                sourceSampleRate,
                canonicalRate,
                nativeSource.firstSourceSample,
                firstCanonicalSample,
                static_cast<int>(canonicalLength));
            const int toCopy = juce::jmin(static_cast<int>(canonicalLength),
                                          static_cast<int>(resampledData.size()));
            converted.copyFrom(ch, 0, resampledData.data(), toCopy);
        }
        canonicalBuffer = std::make_shared<const juce::AudioBuffer<float>>(std::move(converted));
    }

    content.audioBuffer = canonicalBuffer;
    content.sampleRate = canonicalRate;
    content.firstCanonicalSample = firstCanonicalSample;
    content.audioRevision = audioRevision;

    // 4. Channel 0 for async F0 uses the window-local original native span.
    //    passthrough 物化（extract=false）不複製 F0 PCM、不進入分析。
    AraF0Pcm pcm{{}, sourceSampleRate, numChannels};
    if (extract)
    {
        const int64_t f0Start = TimeCoordinate::secondsToSamplesNearest(
            sourceWindow.sourceStartSeconds, sourceSampleRate) - nativeSource.firstSourceSample;
        const int64_t f0End = TimeCoordinate::secondsToSamplesNearest(
            sourceWindow.sourceEndSeconds, sourceSampleRate) - nativeSource.firstSourceSample;
        const int64_t available = nativeSource.buffer->getNumSamples() - f0Start;
        const int64_t f0Samples = std::min(f0End - f0Start, available);
        if (f0Start < 0 || f0Samples <= 0)
        {
            return failBirth("ARA native window has no readable samples (startSample="
                + std::to_string(f0Start) + ", samples="
                + std::to_string(f0Samples) + ")");
        }

        const float* ch0Read = nativeSource.buffer->getReadPointer(0) + static_cast<int>(f0Start);
        pcm.channel0.assign(ch0Read, ch0Read + f0Samples);
    }

    // 5. Silent gaps are detected on the canonical editing input. Only an
    //    analysis-intent birth enters the Extracting state; playback-only
    //    materialization leaves F0 state untouched.
    if (extract)
    {
        modification.submitSilentGaps(SilentGapDetector::detectAllGapsAdaptive(*canonicalBuffer));
        modification.applyOriginalF0State(OriginalF0State::Extracting);
    }

    // 6. Publish the complete source view: native PCM, canonical input and the
    //    immutable editable snapshot in one CRS publication.
    if (!publishPlaybackReadSourceForModification(modification,
                                                  nativeSource,
                                                  canonicalBuffer,
                                                  firstCanonicalSample))
    {
        return failBirth("ARA playback read source publication failed for contentKey="
            + std::to_string(modification.contentKey().objectId));
    }

    // 8. Set modification state and notify ARA host
    modification.birthState = AudioModificationBirthState::Ready;
    // 有效 F0 表示 archive/runtime 恢复，不产生新模型变更；无有效 F0 表示用户 Read，保持通知
    if (modification.audioModification != nullptr)
        modification.audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::samplesAreAffected()
                + juce::ARAContentUpdateScopes::tuningIsAffected(),
            !alreadyHasF0);

    // 有效 F0（archive 恢复）自动触发完整 Stage1 渲染，无需用户手动编辑即可出声；
    // 用户手动 Read（无有效 F0）不提前 Stage1，F0 提取完成后由既有链继续。
    if (alreadyHasF0)
        requestFullModificationRender(modification.contentKey());

    if (extract)
    {
        AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
            + "materialize_playback skipped=f0_scheduled");
        scheduleAsyncF0Extraction(modification, std::move(pcm), currentStamp);
    }
    else if (!alreadyHasF0)
    {
        AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
            + "materialize_playback skipped=no_analysis_intent");
    }

    return true;
}

std::shared_ptr<const juce::AudioBuffer<float>> OpenTuneDocumentController::findReusableNativePcm(
    const AudioModification& modification,
    const AudioSource& source) const
{
    if (contentRenderService_ == nullptr)
        return nullptr;

    const auto& shape = source.getShape();
    for (const auto& candidate : audioModifications_)
    {
        if (&candidate == &modification
            || !candidate.hasContentState()
            || candidate.audioModification->getAudioSource() != source.getAraAudioSource())
            continue;

        PlaybackReadSource published;
        if (!contentRenderService_->getPlaybackReadSource(candidate.contentKey(), published))
            continue;

        const auto& native = published.nativeSource;
        if (native.buffer == nullptr
            || native.buffer->getNumChannels() != shape.numChannels
            || native.sampleRate != shape.sourceSampleRate
            || native.audioRevision != source.getSampleContentGeneration()
            || native.firstSourceSample != 0
            || native.buffer->getNumSamples() != shape.numSamples)
            continue;

        return native.buffer;
    }

    return nullptr;
}

void OpenTuneDocumentController::abortSourceF0(const AudioSource& source, AraF0Abort reason)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    for (auto& modification : audioModifications_)
        if (modification.audioModification->getAudioSource() == source.getAraAudioSource())
            modification.revokeAnalysisReception();

    // Look up tasks by source object identity; the host may have rebound the
    // source's persistentId while its flights were in flight.
    const auto sourceTasks = f0Flights_.revokeBySource.find(source.getAraAudioSource());
    if (sourceTasks == f0Flights_.revokeBySource.end())
        return;

    const std::set<F0TaskId> tasks = sourceTasks->second;
    for (auto id : tasks)
        f0Flights_.take(id);
    ProcessF0Runtime::getInstance().araAnalysisQueue()->abortTasks(tasks, reason);
}

void OpenTuneDocumentController::revokeDocumentF0()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    f0Flights_.sink.reset();
    if (f0Flights_.flights.empty())
        return;

    std::set<F0TaskId> tasks;
    for (const auto& entry : f0Flights_.flights)
        tasks.insert(entry.first);
    f0Flights_.flights.clear();
    f0Flights_.revokeBySource.clear();
    ProcessF0Runtime::getInstance().araAnalysisQueue()->abortTasks(tasks, AraF0Abort::Orphaned);
}

void OpenTuneDocumentController::revokeF0Reception(AudioModification& modification)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    modification.revokeAnalysisReception();
    if (!f0Flights_.flights.empty())
        ProcessF0Runtime::getInstance().araAnalysisQueue()->revokeReceiver(f0Flights_, modification.wrapperGeneration);
}

void OpenTuneDocumentController::removeCRSArtifactsForModification(const AudioModification& modification)
{
    if (contentRenderService_ == nullptr)
        return;

    const auto key = modification.contentKey();
    if (!key.isValid())
        return;

    contentRenderService_->removePlaybackSource(key);
    contentRenderService_->removeRenderCache(key);
}

void OpenTuneDocumentController::scheduleAsyncF0Extraction(
    AudioModification& modification, AraF0Pcm pcm, const OriginalF0InputStamp& stamp)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (!f0Flights_.sink)
        return;

    const auto logPrefix = f0Diagnostic(this, modification.persistentId, modification.birthRevision);
    AppLogger::log(logPrefix + "submit source="
        + juce::String(modification.audioModification->getAudioSource()->getPersistentID()).quoted());
    AraF0Submission submission{AraF0Admission::Closing, {}};
    if (auto* queue = ProcessF0Runtime::getInstance().araAnalysisQueue())
    {
        const AraF0LocalKey key{stamp, F0ExtractionService::snapshotAraConfig(pcm.sourceSampleRate)};
        submission = queue->submit(f0Flights_, key, std::move(pcm),
            {modification.contentKey(), modification.wrapperGeneration,
             modification.birthRevision, stamp});
        switch (submission.admission)
        {
            case AraF0Admission::Accepted:
            case AraF0Admission::Attached:
                f0Flights_.revokeBySource[modification.audioModification->getAudioSource()]
                    .insert(submission.taskId);
                break;
            case AraF0Admission::QueueFull:
            case AraF0Admission::InvalidInput:
            case AraF0Admission::Closing:
                break;
        }
    }
    AppLogger::log(logPrefix + "submit_result=" + juce::String(static_cast<int>(submission.admission))
        + " task=" + juce::String(static_cast<juce::uint64>(submission.taskId.value)));

    const char* reason;
    switch (submission.admission)
    {
        case AraF0Admission::Accepted:
        case AraF0Admission::Attached:
            return;
        case AraF0Admission::QueueFull:
            reason = "F0 extraction queue is full";
            break;
        case AraF0Admission::InvalidInput:
            reason = "F0 extraction submission was rejected: invalid input";
            break;
        case AraF0Admission::Closing:
            reason = "F0 extraction queue is closing";
            break;
    }
    modification.applyOriginalF0State(OriginalF0State::Failed);
    applyOriginalF0FailureReasonToModification(modification.contentKey(), reason);
}

void OpenTuneDocumentController::commitF0Completion(const AraF0Target& target, const AraF0Result& result)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (!f0Flights_.sink)
        return;

    auto* mod = findAudioModificationByContentKey(target.key);
    if (mod == nullptr)
    {
        AppLogger::log(araDiagnostic(this) + "commit_discarded reason=reception_revoked contentId="
            + juce::String(static_cast<juce::int64>(target.key.objectId)));
        return;
    }

    const auto logPrefix = f0Diagnostic(this, mod->persistentId, target.birthRevision);
    if (mod->wrapperGeneration != target.wrapperGeneration
        || mod->birthRevision != target.birthRevision
        || !mod->hasContentState()
        || mod->originalF0InputStamp != target.stamp)
    {
        AppLogger::log(logPrefix + "commit_discarded reason=reception_revoked");
        return;
    }

    auto* hostModification = mod->audioModification;
    auto* parent = hostModification->getAudioSource();
    const auto* source = findAudioSource(parent);
    if (source == nullptr
        || parent->isDeactivatedForUndoHistory() || hostModification->isDeactivatedForUndoHistory()
        || makeF0InputStamp(*source, *mod) != target.stamp)
    {
        AppLogger::log(logPrefix + "commit_discarded reason=input_unavailable_or_changed");
        return;
    }

    AppLogger::log(logPrefix + "commit success=" + (result.errorMessage.empty() ? "true" : "false")
        + " frames=" + juce::String(static_cast<juce::uint64>(result.f0.size())));
    collectPlaybackSnapshots();
    if (!result.errorMessage.empty())
    {
        mod->analysisUserInitiated = false;
        mod->applyOriginalF0State(OriginalF0State::Failed);
        applyOriginalF0FailureReasonToModification(target.key, result.errorMessage);
        AppLogger::error("ARA-F0: extraction failed reason=" + juce::String(result.errorMessage));
        return;
    }

    if (mod->content->analysis.detectedKey.origin != Origin::Manual)
    {
        F0KeyDetector detector;
        const auto detectedKey = detector.detect(result.f0, result.energy);
        if (detectedKey.origin != Origin::Unset)
            mod->applyDetectedKey(detectedKey);
    }

    std::shared_ptr<PitchCurve> pitchCurve;
    if (mod->content->analysis.pitchCurve != nullptr)
        pitchCurve = mod->content->analysis.pitchCurve->deriveCopy();
    else
        pitchCurve = std::make_shared<PitchCurve>();
    pitchCurve->replaceOriginalAnalysis(result.f0, result.energy, result.hopSize, result.f0SampleRate);
    mod->referenceHarmony = result.referenceHarmony;
    mod->analysisUserInitiated = false;
    applyOriginalF0ToModification(target.key, std::move(pitchCurve));
    AppLogger::log(logPrefix + "commit_applied");
}

// Per architecture: DC owns CRS and installs render execution lease.
// The lease is detached in destructor to prevent dangling callback.

void OpenTuneDocumentController::installDocumentRenderExecution()
{
    ContentRenderService::ExecutionLease lease;
    lease.owner = contentRenderService_.get();
    const std::weak_ptr<ContentRenderService> weakContentRenderService = contentRenderService_;
    const std::weak_ptr<DocumentReception> reception = documentReception_;
    const std::weak_ptr<RenderTerminalRelay> renderTerminalRelay = renderTerminalRelay_;
    lease.renderJobCallback = [this, weakContentRenderService, reception, renderTerminalRelay](RenderJob& job)
    {
        if (auto contentRenderService = weakContentRenderService.lock())
        {
            if (job.kind == RenderJob::Kind::Stage2Rebuild)
            {
                if (Stage2TimeStretchRebuilder::rebuild(*contentRenderService,
                    {job.contentKey, job.contentSnapshot, job.audioBuffer, job.audioSampleRate}))
                {
                    ProcessRenderRuntime::postAsyncCallback(
                        [reception, key = job.contentKey, rendered = job.contentSnapshot] {
                            const auto gate = reception.lock();
                            auto* owner = gate ? gate->controller.load(std::memory_order_acquire) : nullptr;
                            if (owner == nullptr)
                                return;
                            auto* mod = owner->findAudioModificationByContentKey(key);
                            if (mod != nullptr && mod->content && mod->audioModification != nullptr
                                && mod->content->contentRevision == rendered->contentRevision
                                && mod->content->timeGridRevision == rendered->timeGridRevision
                                && mod->content->audioRevision == rendered->audioRevision)
                                mod->audioModification->notifyContentChanged(
                                    juce::ARAContentUpdateScopes::samplesAreAffected(), true);
                        });
                }
                return;
            }
            OpenTuneDocumentController::processDocumentRenderJob(
                std::move(contentRenderService), job, reception, renderTerminalRelay);
        }
    };
    lease.renderFailureCallback = [weakContentRenderService, reception, renderTerminalRelay](
        const RenderJob& job, const juce::String& reason) {
        if (auto service = weakContentRenderService.lock())
            service->enqueueStage2Rebuild(job.contentKey);
        OpenTuneDocumentController::postApplicationRenderFailure(
            reception, job.contentKey, job.contentRevision,
            reason, job.renderCache);
        dispatchRenderSignal(reception, renderTerminalRelay, job.contentKey, RenderSignal::Failed);
    };
    lease.backendChangedCallback = [reception]() {
        const auto token = reception.lock();
        if (auto* controller = token ? token->controller.load(std::memory_order_acquire) : nullptr)
            controller->invalidateAllModificationCaches();
    };

    // ARA editors learn about render work only through RenderSignal; Stage2 rebuilds
    // (timing edits) relay their queued and finished states the same way for the badge.
    contentRenderService_->setStage2StateCallback([reception, renderTerminalRelay](ContentKey key) {
        dispatchRenderSignal(reception, renderTerminalRelay, key, RenderSignal::WorkChanged);
    });
    contentRenderService_->attachExecutionLease(std::move(lease));
}

void OpenTuneDocumentController::dispatchRenderSignal(
    const std::weak_ptr<DocumentReception>& reception,
    const std::weak_ptr<RenderTerminalRelay>& renderTerminalRelay,
    ContentKey key,
    RenderSignal signal,
    uint64_t renderGeneration)
{
    // ARA only guarantees that a host stays on one model thread; that thread is
    // not necessarily JUCE's message thread (didEndEditing reaches the entry
    // publish synchronously). Every off-thread entry takes exactly one
    // cross-thread delivery; anything already on the message thread fans out
    // inline with no extra hop.
    if (!juce::MessageManager::getInstance()->isThisTheMessageThread())
    {
        ProcessRenderRuntime::postAsyncCallback(
            [reception, renderTerminalRelay, key, signal, renderGeneration] {
                dispatchRenderSignal(reception, renderTerminalRelay, key, signal, renderGeneration);
            });
        return;
    }

    if (auto alive = reception.lock(); alive == nullptr
        || alive->controller.load(std::memory_order_acquire) == nullptr)
        return;
    if (auto terminalRelay = renderTerminalRelay.lock())
        terminalRelay->invoke(key, signal, renderGeneration);
}

void OpenTuneDocumentController::postApplicationRenderFailure(
    const std::weak_ptr<DocumentReception>& reception,
    ContentKey key,
    uint64_t contentRevision,
    const juce::String& reason,
    std::shared_ptr<RenderCache> renderCache)
{
    ProcessRenderRuntime::postAsyncCallback(
        [reception, key, contentRevision, reason,
         renderCache = std::move(renderCache)]() mutable
    {
        if (auto alive = reception.lock(); alive == nullptr
            || alive->controller.load(std::memory_order_acquire) == nullptr)
            return;
        ProcessRenderRuntime::displayApplicationRenderFailure(
            key, contentRevision, reason, std::move(renderCache));
    });
}

void OpenTuneDocumentController::processDocumentRenderJob(
    std::shared_ptr<ContentRenderService> contentRenderService,
    RenderJob& job,
    std::weak_ptr<DocumentReception> reception,
    std::weak_ptr<RenderTerminalRelay> renderTerminalRelay)
{
    if (job.renderCache == nullptr)
    {
        AppLogger::error("ARA-DIAG: render job dropped without cache");
        postApplicationRenderFailure(reception, job.contentKey, job.contentRevision,
                                     "ARA render job has no RenderCache", {});
        dispatchRenderSignal(reception, renderTerminalRelay, job.contentKey, RenderSignal::Failed);
        return;
    }

    if (!job.contentSnapshot)
    {
        AppLogger::error("ARA-DIAG: render job failed without content snapshot");
        if (job.renderCache->completeChunkRenderFailure(job.startSample, job.targetRevision))
            postApplicationRenderFailure(reception, job.contentKey, job.contentRevision,
                                         "Render job has no content snapshot", job.renderCache);
        dispatchRenderSignal(reception, renderTerminalRelay, job.contentKey, RenderSignal::Failed);
        return;
    }

    ProcessRenderRuntime::CompletionContext completion;
    completion.applicationFailure = [reception](
        ContentKey key, uint64_t contentRevision,
        const juce::String& reason, std::shared_ptr<RenderCache> renderCache) {
        postApplicationRenderFailure(reception, key, contentRevision,
                                     reason, std::move(renderCache));
    };
    const auto renderCache = job.renderCache;
    const auto contentKey = job.contentKey;
    const std::weak_ptr<ContentRenderService> weakService = contentRenderService;
    completion.chunkSettled = [weakService, reception, renderTerminalRelay, renderCache, contentKey](
        ContentKey, std::shared_ptr<const EditableContentSnapshot>,
        std::shared_ptr<const juce::AudioBuffer<float>>, double) {
        const auto token = reception.lock();
        auto* controller = token ? token->controller.load(std::memory_order_acquire) : nullptr;
        if (controller == nullptr)
            return;
        controller->collectPlaybackSnapshots();

        // Take the settled state before fanning out: a subscriber may advance the
        // cache generation synchronously from its callback (the next edit), and
        // the Completed claim must name the generation this settlement finished.
        const auto state = renderCache->getStateSnapshot();
        if (!state.chunkStats.hasActiveWork())
            if (auto service = weakService.lock())
                service->enqueueStage2Rebuild(contentKey);
        dispatchRenderSignal(reception, renderTerminalRelay, contentKey, RenderSignal::WorkChanged);
        if (state.canonicalSettled)
            dispatchRenderSignal(reception, renderTerminalRelay, contentKey,
                                 RenderSignal::Completed, state.renderGeneration);
    };
    completion.chunkFailed = [weakService, reception, renderTerminalRelay](ContentKey key, const juce::String&) {
        if (auto service = weakService.lock())
            service->enqueueStage2Rebuild(key);
        dispatchRenderSignal(reception, renderTerminalRelay, key, RenderSignal::Failed);
    };
    ProcessRenderRuntime::getInstance().processChunkRenderJob(
        std::move(contentRenderService), job, std::move(completion));
}

std::shared_ptr<const EditableContentSnapshot> OpenTuneDocumentController::snapshotAudioModification(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState())
        return nullptr;

    // AudioModification adds the cached AudioSource shape to the common projection.
    return mod->snapshotContent();
}

void OpenTuneDocumentController::submitModificationRenderRanges(
    ContentKey key,
    const PlaybackReadSource& readSource,
    std::vector<PlaybackSampleGeometry::SampleSpan> requestRanges,
    std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    // 唯一的区间钳制点：canonical 样本域。
    const int64_t totalSamples = readSource.canonicalBuffer->getNumSamples();
    for (auto& range : requestRanges)
    {
        range.begin = juce::jlimit<int64_t>(0, totalSamples, range.begin);
        range.end = juce::jlimit<int64_t>(0, totalSamples, range.end);
    }
    requestRanges.erase(
        std::remove_if(requestRanges.begin(), requestRanges.end(),
                       [](const PlaybackSampleGeometry::SampleSpan& range) { return range.empty(); }),
        requestRanges.end());
    if (requestRanges.empty())
        return;

    if (!snapshot || !contentRenderService_->republishPlaybackSource(key, snapshot))
        return;

    if (!snapshot->hasUsableOriginalF0())
    {
        contentRenderService_->enqueueStage2Rebuild(key);
        return;
    }

    // Dispatch WorkChanged only when reconciliation changes the work state.
    if (contentRenderService_->submitRenderRequest(
            key, readSource, std::move(snapshot), requestRanges,
            appPreferences_.getState().shared.lightPitchCorrectionEnabled))
        dispatchRenderSignal(documentReception_, renderTerminalRelay_, key, RenderSignal::WorkChanged);
    contentRenderService_->enqueueStage2Rebuild(key);
}

void OpenTuneDocumentController::requestModificationRenderRanges(
    ContentKey key,
    const std::vector<NoteRangeSeconds>& affectedRanges,
    std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    if (contentRenderService_ != nullptr)
    {
        PlaybackReadSource readSource;
        if (contentRenderService_->resolveRenderSource(key, readSource))
        {
            std::vector<PlaybackSampleGeometry::SampleSpan> requestRanges;
            requestRanges.reserve(affectedRanges.size());
            for (const auto& range : affectedRanges)
            {
                const int64_t startSample =
                    TimeCoordinate::secondsToSamplesFloor(range.startSeconds, readSource.canonicalSampleRate);
                const int64_t endSample =
                    TimeCoordinate::secondsToSamplesCeil(range.endSeconds, readSource.canonicalSampleRate);
                if (endSample > startSample)
                    requestRanges.push_back({startSample, endSample});
            }
            submitModificationRenderRanges(
                key, readSource, std::move(requestRanges), std::move(snapshot));
        }
    }
    // 事务末尾唯一发布：republish 成功与否都不跳过文档发布会话。
    publishDocumentChanges();
}

void OpenTuneDocumentController::requestFullModificationRender(
    ContentKey key,
    std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    if (contentRenderService_ != nullptr)
    {
        if (!snapshot)
            snapshot = snapshotAudioModification(key);
        if (snapshot)
        {
            PlaybackReadSource readSource;
            if (contentRenderService_->resolveRenderSource(key, readSource))
            {
                submitModificationRenderRanges(
                    key, readSource,
                    std::vector<PlaybackSampleGeometry::SampleSpan>{
                        {0, readSource.canonicalBuffer->getNumSamples()}},
                    std::move(snapshot));
            }
        }
    }
    publishDocumentChanges();
}

// 失效 + 立即排队整段重算：重算完成前播放退回干声。两段各走一遍 modification 列表，
// 中间不交错，避免重算请求先于失效落地。
void OpenTuneDocumentController::invalidateAllModificationCaches()
{
    if (contentRenderService_ == nullptr)
        return;

    for (const auto& mod : audioModifications_)
    {
        if (!mod.isRenderable())
            continue;
        const auto key = mod.contentKey();
        if (!key.isValid())
            continue;
        if (auto cache = contentRenderService_->getRenderCache(key))
        {
            cache->clear();
            // clear() 本身不产生工作态事件；ARA 的渲染工作态只走 RenderSignal 中继
            // （editor 侧据此把 RenderWork 打脏），不补这一条徽章会停在旧进度。
            dispatchRenderSignal(documentReception_, renderTerminalRelay_, key,
                                 RenderSignal::WorkChanged);
        }
    }
    for (const auto& mod : audioModifications_)
    {
        if (!mod.isRenderable())
            continue;
        requestFullModificationRender(mod.contentKey());
    }
}

void OpenTuneDocumentController::removePlaybackRegion(juce::ARAPlaybackRegion* playbackRegion)
{
    const auto* found = findPlaybackRegion(playbackRegion);
    if (found == nullptr)
        return;

    notePitchAudition_.revokeRegion(found->regionId);
    playbackRegions_.erase(playbackRegions_.begin() + (found - playbackRegions_.data()));
}

auto OpenTuneDocumentController::resolveSeekablePlaybackController()
{
    auto* dc = getDocumentController();
    auto* controller = dc != nullptr ? dc->getHostPlaybackController() : nullptr;
    struct SeekablePlaybackController
    {
        decltype(controller) playbackController;
        const ARA::ARAPlaybackControllerInterface* iface;
        const char* reason;
    };

    if (controller == nullptr)
        return SeekablePlaybackController{nullptr, nullptr, "no_controller"};

    const ARA::ARAPlaybackControllerInterface* iface = controller->getInterface();
    if (iface == nullptr)
        return SeekablePlaybackController{nullptr, nullptr, "no_interface"};

    if (!playbackMemberCallable(iface,
            ARA_IMPLEMENTS_FIELD(iface, ARAPlaybackControllerInterface, requestSetPlaybackPosition),
            &ARA::ARAPlaybackControllerInterface::requestSetPlaybackPosition))
        return SeekablePlaybackController{nullptr, nullptr, "missing_seek"};

    return SeekablePlaybackController{controller, iface, nullptr};
}

bool OpenTuneDocumentController::logicHostIsPlaying() const noexcept
{
    return juce::PluginHostType{}.isLogic()
        && sharedPlayHeadState_.isPlaying.load(std::memory_order_acquire);
}

bool OpenTuneDocumentController::requestCommitPlaybackPosition(double timeInSeconds)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto& relay = transportRelay_;
    if (!relay->alive || resolveSeekablePlaybackController().reason != nullptr)
        return false;

    relay->pendingSeekSeconds = timeInSeconds;
    relay->pendingRestartIfPlaying = logicHostIsPlaying();
    return scheduleHostTransportFlush(relay->flushScheduled, [this] { return postHostTransportFlush(); });
}

// 一次手势只记录一次请求，宿主调用放在消息循环下一拍发出，调用栈不嵌在鼠标事件里。
// 这是 REAPER / Cubase 播放中定位生效的前提：宿主在自己的事件循环里收到定位请求。
bool OpenTuneDocumentController::postHostTransportFlush()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
   #if JUCE_MAC
    // Logic 在 mouse tracking 模式（kCFRunLoopCommonModes）里丢弃播放控制调用，
    // flush 必须等到默认模式：CFRunLoopTimer 投递，仍走同一个 flushHostTransport()。
    return deferTransportFlush(transportRelay_->pendingFlush,
        [weak = std::weak_ptr<HostTransportRelayState>(transportRelay_)]
        {
            const auto relay = weak.lock();
            if (!relay)
                return;
            if (auto timer = std::exchange(relay->pendingFlush, nullptr))
            {
                CFRunLoopTimerInvalidate(timer);
                CFRelease(timer);
            }
            if (relay->alive)
                relay->owner.flushHostTransport();
        });
   #else
    const auto weak = std::weak_ptr<HostTransportRelayState>(transportRelay_);
    return juce::MessageManager::callAsync([weak]()
    {
        if (const auto relay = weak.lock(); relay && relay->alive)
            relay->owner.flushHostTransport();
    });
   #endif
}

bool OpenTuneDocumentController::flushHostTransport()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto& relay = transportRelay_;
    if (!relay->alive || !relay->flushScheduled)
        return false;

    const double seekSeconds = std::exchange(relay->pendingSeekSeconds, 0.0);
    const bool restartIfPlaying = std::exchange(relay->pendingRestartIfPlaying, false);
    relay->flushScheduled = false;

    const auto logResult = [seekSeconds, restartIfPlaying](bool emitted, const char* reason)
    {
        auto line = "ARA-TRANSPORT: host=" + juce::String(seekSeconds, 6)
            + " restart=" + juce::String(restartIfPlaying ? "true" : "false")
            + " emitted=" + juce::String(emitted ? "true" : "false");
        if (reason != nullptr)
            line += juce::String(" reason=") + reason;
        AppLogger::log(line);
        return emitted;
    };

    const auto [playbackController, iface, reason] = resolveSeekablePlaybackController();
    if (reason != nullptr)
        return logResult(false, reason);

    if (restartIfPlaying)
    {
        if (!playbackMemberCallable(iface,
                ARA_IMPLEMENTS_FIELD(iface, ARAPlaybackControllerInterface, requestStopPlayback),
                &ARA::ARAPlaybackControllerInterface::requestStopPlayback))
            return logResult(false, "missing_stop");
        if (!playbackMemberCallable(iface,
                ARA_IMPLEMENTS_FIELD(iface, ARAPlaybackControllerInterface, requestStartPlayback),
                &ARA::ARAPlaybackControllerInterface::requestStartPlayback))
            return logResult(false, "missing_start");

        playbackController->requestStopPlayback();
    }
    playbackController->requestSetPlaybackPosition(seekSeconds);
    if (restartIfPlaying)
        playbackController->requestStartPlayback();

    return logResult(true, nullptr);
}

// -----------------------------------------------------------------------
// 编辑器只读内容访问器实现
// -----------------------------------------------------------------------

std::shared_ptr<const juce::AudioBuffer<float>> OpenTuneDocumentController::readAudioBuffer(ContentKey key) const
{
    PlaybackReadSource crsSrc;
    if (contentRenderService_ != nullptr && contentRenderService_->getPlaybackReadSource(key, crsSrc) && crsSrc.canonicalBuffer != nullptr)
        return crsSrc.canonicalBuffer;
    return nullptr;
}

std::shared_ptr<const PitchCurveSnapshot> OpenTuneDocumentController::readPitchCurve(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return nullptr;
    return mod->content->analysis.pitchCurve != nullptr
        ? mod->content->analysis.pitchCurve->getSnapshot()
        : nullptr;
}

OriginalF0State OpenTuneDocumentController::readOriginalF0State(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return OriginalF0State::NotRequested;
    return mod->content->analysis.originalF0State;
}

void OpenTuneDocumentController::applyReferenceHarmony(ContentKey key, bool harmony)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasReadyOriginalF0())
        return;
    mod->referenceHarmony = harmony;
}

bool OpenTuneDocumentController::isAnalysisUserInitiated(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    return mod != nullptr && mod->analysisUserInitiated;
}

F0AnalysisProgressSnapshot OpenTuneDocumentController::readOriginalF0Progress(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr)
        return {};
    const auto task = f0Flights_.taskForReceiver(mod->wrapperGeneration);
    if (task.value == 0)
        return {};
    const auto* queue = ProcessF0Runtime::getInstance().araAnalysisQueue();
    return queue != nullptr ? queue->araProgress(task) : F0AnalysisProgressSnapshot{};
}


DetectedKey OpenTuneDocumentController::readDetectedKey(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return {};
    return mod->content->analysis.detectedKey;
}

PitchShiftSettings OpenTuneDocumentController::readPitchShift(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return {};
    return mod->content->pitchShiftSettings;
}

std::shared_ptr<const EditableContentSnapshot>
OpenTuneDocumentController::readContentSnapshot(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return nullptr;
    return mod->snapshotContent();
}

std::optional<bool> OpenTuneDocumentController::readReferenceHarmony(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    return mod != nullptr && mod->hasReadyOriginalF0() ? mod->referenceHarmony : std::nullopt;
}

// ARA mutation API implementations — Processor delegates ARA writes here

bool OpenTuneDocumentController::applyContentToModification(
    const ContentKey& key,
    std::optional<std::vector<Note>> notes,
    std::shared_ptr<PitchCurve> curve)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    if (!notes.has_value() && curve == nullptr) return false;

    const bool notesChanged = notes.has_value();
    const bool curveChanged = curve != nullptr;
    mod->applyContent(std::move(notes), std::move(curve));

    // 一次提交只发一次内容变更：scope 是本次实际改动域的并集。
    auto scopes = juce::ARAContentUpdateScopes::samplesAreAffected();
    if (notesChanged)
        scopes = scopes + juce::ARAContentUpdateScopes::notesAreAffected();
    if (curveChanged)
        scopes = scopes + juce::ARAContentUpdateScopes::tuningIsAffected();
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(scopes, true);

    return true;
}

bool OpenTuneDocumentController::applyVolumeEnvelopeToModification(const ContentKey& key,
                                                                   AutomationLane envelope)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyVolumeEnvelope(envelope);

    // Notify ARA host of content change for cache/save state invalidation
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::samplesAreAffected(), true);

    return true;
}

bool OpenTuneDocumentController::applyVocalCleanupToModification(ContentKey key, VocalCleanup::Regions regions)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState())
        return false;
    mod->content->vocalCleanup = std::move(regions);
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::samplesAreAffected(), true);
    publishDocumentChanges();
    return true;
}

void OpenTuneDocumentController::republishPlaybackSourceForModification(ContentKey key)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState())
        return;
    if (contentRenderService_ == nullptr)
        return;

    contentRenderService_->republishPlaybackSource(key, mod->snapshotContent());
    publishDocumentChanges();
}

std::string OpenTuneDocumentController::readOriginalF0FailureReason(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState())
        return {};
    return mod->content->analysis.originalF0FailureReason;
}

std::deque<OriginalF0FailureEvent>
OpenTuneDocumentController::takeOriginalF0FailureEvents()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    std::deque<OriginalF0FailureEvent> events;
    events.swap(pendingF0FailureEvents_);
    return events;
}

bool OpenTuneDocumentController::applyOriginalF0ToModification(const ContentKey& key, std::shared_ptr<PitchCurve> curve)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyOriginalF0(std::move(curve));

    const bool generatedNotes = !getDocumentController()->isHostEditingDocument()
        && initializePendingNoteTopology(*mod);
    auto updateScopes = juce::ARAContentUpdateScopes::tuningIsAffected();
    if (!generatedNotes)
    {
        requestFullModificationRender(key);
        updateScopes = updateScopes + juce::ARAContentUpdateScopes::samplesAreAffected();
    }
    mod->audioModification->notifyContentChanged(updateScopes, true);
    if (!generatedNotes)
        publishDocumentChanges(false);
    return true;
}

bool OpenTuneDocumentController::applyTimeGridToModification(const ContentKey& key, std::shared_ptr<const TimeGridSnapshot> grid)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    if (!mod->applyTimeGrid(std::move(grid)))
        return false;

    republishPlaybackSourceForModification(key);
    if (contentRenderService_ != nullptr)
        contentRenderService_->enqueueStage2Rebuild(key);

    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::timelineIsAffected()
                + juce::ARAContentUpdateScopes::samplesAreAffected(), true);

    return true;
}

bool OpenTuneDocumentController::applyPitchShiftStateToModification(const ContentKey& key,
                                                                     const PitchShiftEditState& state)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    if (!mod->applyPitchShiftState(state)) return false;
    
    // Notify ARA host of content change for cache/save state invalidation
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::samplesAreAffected()
                + juce::ARAContentUpdateScopes::notesAreAffected()
                + juce::ARAContentUpdateScopes::tuningIsAffected(),
            true);

    return true;
}

bool OpenTuneDocumentController::applyDetectedKeyToModification(const ContentKey& key, const DetectedKey& detectedKey)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyDetectedKey(detectedKey);
    
    // Notify ARA host of content change for cache/save state invalidation
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::harmoniesAreAffected(), true);
    
    publishDocumentChanges();
    return true;
}

bool OpenTuneDocumentController::applyOriginalF0StateToModification(const ContentKey& key, const OriginalF0State& state)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyOriginalF0State(state);
    
    // Notify ARA host of content change for cache/save state invalidation
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::tuningIsAffected(), true);
    
    publishDocumentChanges();
    return true;
}

bool OpenTuneDocumentController::applyOriginalF0FailureReasonToModification(
    const ContentKey& key, std::string reason)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyOriginalF0FailureReason(std::move(reason));
    pendingF0FailureEvents_.push_back({key,
        juce::String(mod->content->analysis.originalF0FailureReason)});
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::tuningIsAffected(), true);
    publishDocumentChanges();
    return true;
}

} // namespace OpenTune

const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory()
{
    return juce::ARADocumentControllerSpecialisation::createARAFactory<OpenTune::OpenTuneDocumentController>();
}
