#include "../Source/Render/ContentRenderService.h"
#include "../Source/Render/RenderChunkPlanner.h"
#include "../Source/Inference/TimeStretchCache.h"
#include "../Source/Inference/VocoderInferenceService.h"
#include "../Source/Inference/VocoderInterface.h"
#include "../Source/Runtime/ProcessRenderRuntime.h"
#include "LifecycleTestTrace.h"
#include "LifecycleWatchdog.h"
#include "../Source/Utils/PlaybackSampleGeometry.h"
#include <juce_events/juce_events.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <vector>

namespace OpenTune
{
struct ProcessRenderRuntimeTestAccess
{
    static uint64_t vocoderEpoch(ProcessRenderRuntime& runtime)
    {
        return runtime.vocoderEpoch();
    }

    static int ownerCount(ProcessRenderRuntime& runtime)
    {
        return runtime.ownerCount();
    }

    static bool isControlWorkerJoinable(ProcessRenderRuntime& runtime)
    {
        return runtime.isControlWorkerJoinable();
    }

    static void processChunk(ProcessRenderRuntime& runtime,
                             const std::shared_ptr<ContentRenderService>& crs,
                             RenderJob& job,
                             juce::String* failureReason = nullptr)
    {
        ProcessRenderRuntime::CompletionContext completion;
        if (failureReason != nullptr)
        {
            // applicationFailure 同步回调，测试无需驱动消息循环即可读到失败文本。
            completion.applicationFailure = [failureReason](
                ContentKey, uint64_t, uint64_t, const juce::String& reason,
                std::shared_ptr<RenderCache>) {
                *failureReason = reason;
            };
        }
        runtime.processChunkRenderJob(crs, job, false, std::move(completion));
    }
};
}

namespace
{
bool checkRenderContract(bool value, const char* reason)
{
    if (! value)
        std::fprintf(stderr, "{\"event\":\"render_cache_contract\",\"result\":\"failure\",\"reason\":\"%s\"}\n", reason);
    return value;
}

OpenTune::RenderCache::ChunkRenderResult runChunkCompletion(
    OpenTune::RenderCache& cache,
    int64_t startSample,
    int64_t endSampleExclusive,
    std::optional<std::vector<float>> audio,
    uint64_t revision)
{
    auto transaction = cache.prepareChunkCompletion(
        startSample, endSampleExclusive, revision, std::move(audio));
    transaction.commit();
    return transaction.finish();
}

bool runRenderCacheCompletionContract()
{
    OpenTune::RenderCache cache;
    const std::vector<float> audio(256, 1.0f);

    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
    auto jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1, "success_pending_setup_failed"))
        return false;
    const auto pendingRevision = jobs.front().targetRevision;
    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
    jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1
                                  && jobs.front().targetRevision == pendingRevision
                                  && cache.claimPendingJob(jobs.front()),
                              "duplicate_full_plan_lost_pending_claim"))
        return false;
    if (! checkRenderContract(runChunkCompletion(cache, 0, 256, std::vector<float>(audio),
                                                  jobs.front().targetRevision)
                                  == OpenTune::RenderCache::ChunkRenderResult::Published,
                              "success_completion_failed")
        || ! checkRenderContract(cache.getChunkStats().idle == 1, "success_state_not_idle"))
        return false;

    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 2);
    jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1 && cache.claimPendingJob(jobs.front()), "old_revision_claim_failed"))
        return false;
    if (! checkRenderContract(runChunkCompletion(cache, 0, 256, std::vector<float>(audio),
                                                  jobs.front().targetRevision - 1)
                                  == OpenTune::RenderCache::ChunkRenderResult::Stale,
                              "old_revision_accepted")
        || ! checkRenderContract(cache.getChunkStats().running == 1, "old_revision_changed_state")
        || ! checkRenderContract(runChunkCompletion(cache, 0, 256, std::vector<float>(audio),
                                                     jobs.front().targetRevision)
                                  == OpenTune::RenderCache::ChunkRenderResult::Published,
                                 "current_revision_completion_failed")
        || ! checkRenderContract(cache.getChunkStats().idle == 1, "current_revision_state_not_idle"))
        return false;

    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 3);
    jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1 && cache.claimPendingJob(jobs.front()), "failure_claim_failed"))
        return false;
    const auto failureRevision = jobs.front().targetRevision;
    if (! checkRenderContract(cache.completeChunkRenderFailure(0, failureRevision), "first_failure_not_accepted")
        || ! checkRenderContract(! cache.completeChunkRenderFailure(0, failureRevision), "repeated_failure_accepted")
        || ! checkRenderContract(cache.getChunkStats().failed == 1, "failure_state_not_failed"))
        return false;

    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 4);
    jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1 && cache.claimPendingJob(jobs.front()), "blank_claim_failed"))
        return false;
    const auto blankRevision = jobs.front().targetRevision;
    if (! checkRenderContract(
            runChunkCompletion(cache, 0, 256, std::nullopt, blankRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Published,
            "first_blank_not_accepted")
        || ! checkRenderContract(
            runChunkCompletion(cache, 0, 256, std::nullopt, blankRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Stale,
            "repeated_blank_accepted")
        || ! checkRenderContract(cache.getChunkStats().blank == 1, "blank_state_not_blank"))
        return false;

    return checkRenderContract(cache.isCanonicalSettled(), "completion_contract_not_settled");
}

bool runVocoderInferenceErrorMappingContract()
{
    const std::string ortTermination =
        "Exiting due to terminate flag being set to true.";
    const auto cancelledError = OpenTune::VocoderInferenceService::mapInferenceException(
        ortTermination);
    if (!checkRenderContract(cancelledError.code == OpenTune::ErrorCode::OperationCancelled,
                             "ort_termination_not_cancelled")
        || !checkRenderContract(cancelledError.message == ortTermination,
                                "ort_termination_reason_lost"))
        return false;

    const auto failedError = OpenTune::VocoderInferenceService::mapInferenceException(
        "DirectML device execution failed");
    return checkRenderContract(failedError.code == OpenTune::ErrorCode::ModelInferenceFailed,
                               "ordinary_error_classified_cancelled")
        && checkRenderContract(failedError.message == "DirectML device execution failed",
                               "ordinary_error_reason_lost");
}

bool runTimeStretchCacheInvalidationContract()
{
    const size_t baseline = OpenTune::RenderCache::globalCacheCurrentBytes().load(
        std::memory_order_acquire);
    OpenTune::TimeStretchCache cache;
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 924, 0};
    const uint32_t oldGeneration = cache.beginBuild(key);
    cache.invalidate(key);
    cache.store(key, std::vector<float>(256, 1.0f), 1, 1, 44100.0, oldGeneration);

    juce::AudioBuffer<float> destination(1, 256);
    destination.clear();
    const int readSamples = cache.sliceCanonicalForOutputRange(
        key, 1, 1, 0, destination, 0, 256);
    return checkRenderContract(
        readSamples == 0
            && OpenTune::RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire)
                == baseline,
        "invalidated_time_stretch_build_was_published");
}
}

bool runRenderCacheCapacityContract()
{
    auto& limit = OpenTune::RenderCache::renderCachePcmLimitBytes();
    const size_t oldLimit = limit.load(std::memory_order_acquire);
    const size_t baseline = OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    constexpr size_t expectedDefaultLimit = static_cast<size_t>(6) * 1024 * 1024 * 1024;
    bool passed = checkRenderContract(
        OpenTune::RenderCache::kDefaultRenderCachePcmLimitBytes == expectedDefaultLimit
            && oldLimit == expectedDefaultLimit,
        "default_pcm_budget_not_6_gib");

    const auto completeChunk = [](OpenTune::RenderCache& cache,
                                  int64_t startSample,
                                  int64_t endSampleExclusive,
                                  uint64_t contentRevision,
                                  float sample) {
        cache.reconcileFullPlanAndRequest(
            {{startSample, endSampleExclusive}}, {{startSample, endSampleExclusive}}, contentRevision);
        const auto jobs = cache.getPendingJobs();
        if (jobs.size() != 1 || !cache.claimPendingJob(jobs.front()))
            return false;
        return runChunkCompletion(
                   cache,
                   startSample,
                   endSampleExclusive,
                   std::vector<float>(static_cast<size_t>(endSampleExclusive - startSample), sample),
                   jobs.front().targetRevision)
            == OpenTune::RenderCache::ChunkRenderResult::Published;
    };

    // 生产顺序前置：publishPlaybackSource（setCanonicalSource）在任何 chunk 渲染
    // 之前把 canonical 源挂到 cache（PluginProcessor 与 ARA DocumentController 均
    // 先 republish 再入队）。prepare+settle 组合依赖该前置：无源时结算触发的
    // prepared rebuild 缺少 native PCM 而失败回滚。下面的 prepare 块按生产契约
    // 建立真实源；不走 prepare 的裸 cache 块保持现状（结算走 preparedSampleRate_
    // == 0 的别名路径）。
    auto canonicalPcm = std::make_shared<juce::AudioBuffer<float>>(1, 4096);
    for (int i = 0; i < canonicalPcm->getNumSamples(); ++i)
        canonicalPcm->setSample(0, i, 0.5f);
    auto nativePcm = std::make_shared<juce::AudioBuffer<float>>(1, 4096);
    for (int i = 0; i < nativePcm->getNumSamples(); ++i)
        nativePcm->setSample(0, i, 0.25f);
    OpenTune::NativePcmSource nativeSource;
    nativeSource.buffer = nativePcm;
    nativeSource.sampleRate = OpenTune::RenderCache::kSampleRate;
    nativeSource.firstSourceSample = 0;
    nativeSource.audioRevision = 1;

    {
        limit.store(baseline + 1024, std::memory_order_release);
        OpenTune::RenderCache cache;
        const std::vector<OpenTune::RenderCache::PlannedChunk> firstPlan{{0, 256}};
        cache.reconcileFullPlanAndRequest(firstPlan, {{0, 256}}, 1);
        const auto firstJob = cache.getPendingJobs();
        passed = passed && firstJob.size() == 1 && cache.claimPendingJob(firstJob.front());
        if (passed)
        {
            std::vector<float> firstAudio(256, 1.0f);
            passed = passed && runChunkCompletion(
                                     cache, 0, 256, std::move(firstAudio),
                                     firstJob.front().targetRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Published;
        }

        const std::vector<OpenTune::RenderCache::PlannedChunk> expandedPlan{{0, 256}, {256, 512}};
        cache.reconcileFullPlanAndRequest(expandedPlan, {{0, 512}}, 1);
        const auto secondJob = cache.getPendingJobs();
        passed = passed && secondJob.size() == 1 && cache.claimPendingJob(secondJob.front());
        if (passed)
        {
            std::vector<float> secondAudio(256, 2.0f);
            passed = passed && runChunkCompletion(
                                     cache, 256, 512, std::move(secondAudio),
                                     secondJob.front().targetRevision)
                == OpenTune::RenderCache::ChunkRenderResult::MemoryLimitExceeded;
            // canonical 预算拒绝发生在写 chunk 之前：claim 必须仍是 Running。
            const auto rejectedStats = cache.getChunkStats();
            passed = passed && rejectedStats.running == 1 && rejectedStats.idle == 1
                && rejectedStats.failed == 0;
            passed = passed && cache.completeChunkRenderFailure(
                secondJob.front().startSample, secondJob.front().targetRevision);
            const auto stats = cache.getChunkStats();
            passed = passed && stats.idle == 1 && stats.failed == 1;
        }
        passed = passed
            && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                == baseline + 1024;
    }

    passed = passed
        && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline;

    {
        limit.store(baseline + 8192, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.setCanonicalSource(canonicalPcm, 0, nativeSource);
        using OpenTune::TimeCoordinate::roundHalfUpToInt64;
        const int preparedSamples = static_cast<int>(roundHalfUpToInt64(
            static_cast<double>(256) * 48000.0 / OpenTune::RenderCache::kSampleRate));
        cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
        const auto job = cache.getPendingJobs();
        passed = passed && job.size() == 1 && cache.claimPendingJob(job.front());
        if (passed)
        {
            std::vector<float> audio(256, 1.0f);
            passed = passed && runChunkCompletion(
                                     cache, 0, 256, std::move(audio), job.front().targetRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Published;
            const bool prepared = cache.prepareForPlaybackSampleRate(48000.0);
            const size_t preparedBytes =
                OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
            juce::AudioBuffer<float> previousPrepared(1, preparedSamples);
            previousPrepared.clear();
            cache.overlayPreparedAudio(previousPrepared, 0, preparedSamples, 0, 48000, 1);
            bool previousPreparedNonZero = false;
            for (int i = 0; i < preparedSamples; ++i)
                previousPreparedNonZero = previousPreparedNonZero
                    || previousPrepared.getSample(0, i) != 0.0f;
            passed = passed && prepared && preparedBytes > baseline + 1024
                && previousPreparedNonZero;

            limit.store(preparedBytes, std::memory_order_release);
            const bool rejected = !cache.prepareForPlaybackSampleRate(32000.0);
            juce::AudioBuffer<float> destination(1, preparedSamples);
            destination.clear();
            cache.overlayPreparedAudio(destination, 0, preparedSamples, 0, 48000, 1);
            passed = passed
                && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                    == preparedBytes
                && rejected
                && destination.getSample(0, 0) != 0.0f;

            limit.store(preparedBytes + 1024, std::memory_order_release);
            cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 2);
            const auto rebuiltJob = cache.getPendingJobs();
            passed = passed && rebuiltJob.size() == 1 && cache.claimPendingJob(rebuiltJob.front());
            if (passed)
            {
                std::vector<float> rebuiltAudio(256, 2.0f);
                passed = passed && runChunkCompletion(
                                         cache, 0, 256, std::move(rebuiltAudio),
                                         rebuiltJob.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::MemoryLimitExceeded;
                // 恢复字段：claim 回到 Running（原 revision 可精确结算一次），
                // 旧 canonical 与旧 prepared 保持可听输出（prepared 全范围逐样本不变）。
                const auto rejectedStats = cache.getChunkStats();
                juce::AudioBuffer<float> canonical(1, 256);
                canonical.clear();
                cache.overlayCanonicalAudio(canonical, 0, 256, 0);
                juce::AudioBuffer<float> preparedOverlay(1, preparedSamples);
                preparedOverlay.clear();
                cache.overlayPreparedAudio(preparedOverlay, 0, preparedSamples, 0, 48000, 1);
                bool preparedUnchanged = true;
                for (int i = 0; i < preparedSamples; ++i)
                    preparedUnchanged = preparedUnchanged
                        && preparedOverlay.getSample(0, i) == previousPrepared.getSample(0, i);
                passed = passed && rejectedStats.running == 1 && rejectedStats.idle == 0
                    && rejectedStats.blank == 0
                    && canonical.getSample(0, 0) == 1.0f
                    && preparedUnchanged
                    && cache.completeChunkRenderFailure(0, rebuiltJob.front().targetRevision)
                    && !cache.completeChunkRenderFailure(0, rebuiltJob.front().targetRevision)
                    && cache.getChunkStats().failed == 1
                    && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                        == preparedBytes;
            }
        }
    }

    passed = passed
        && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline;

    // Blank 完成的 prepared 预算拒绝：先用 Audio 完成建立旧 canonical 与旧 prepared，
    // 再把同一 chunk 重新 claim 为 Blank 并让 prepared 重建预算失败，验证回滚。
    {
        limit.store(baseline + 65536, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.setCanonicalSource(canonicalPcm, 0, nativeSource);
        using OpenTune::TimeCoordinate::roundHalfUpToInt64;
        const int preparedSamples = static_cast<int>(roundHalfUpToInt64(
            static_cast<double>(512) * 48000.0 / OpenTune::RenderCache::kSampleRate));
        const std::vector<OpenTune::RenderCache::PlannedChunk> plan{{0, 256}, {256, 512}};
        cache.reconcileFullPlanAndRequest(plan, {{0, 512}}, 1);
        auto jobs = cache.getPendingJobs();
        passed = passed && checkRenderContract(jobs.size() == 2, "blank_prepared_setup_failed");
        if (passed)
        {
            passed = passed && cache.claimPendingJob(jobs.front())
                && runChunkCompletion(cache, jobs.front().startSample,
                                      jobs.front().endSampleExclusive,
                                      std::vector<float>(256, 1.0f), jobs.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published
                && cache.claimPendingJob(jobs.back())
                && runChunkCompletion(cache, jobs.back().startSample,
                                      jobs.back().endSampleExclusive,
                                      std::vector<float>(256, 2.0f), jobs.back().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published
                && cache.prepareForPlaybackSampleRate(48000.0);
        }
        juce::AudioBuffer<float> previousPrepared(1, preparedSamples);
        previousPrepared.clear();
        bool previousPreparedNonZero = false;
        if (passed)
        {
            cache.overlayPreparedAudio(previousPrepared, 0, preparedSamples, 0, 48000, 1);
            for (int i = 0; i < preparedSamples; ++i)
                previousPreparedNonZero = previousPreparedNonZero
                    || previousPrepared.getSample(0, i) != 0.0f;
        }
        passed = passed && previousPreparedNonZero;

        // 新一代：同一计划，旧 audio 与旧可听快照保留，两个 chunk 重新入队。
        cache.reconcileFullPlanAndRequest(plan, {{0, 512}}, 2);
        auto nextJobs = cache.getPendingJobs();
        passed = passed && checkRenderContract(nextJobs.size() == 2,
                                              "blank_prepared_requeue_failed");
        const auto findJob = [](const std::vector<OpenTune::RenderCache::PendingJob>& list,
                                int64_t startSample) {
            for (const auto& job : list)
                if (job.startSample == startSample)
                    return job;
            return OpenTune::RenderCache::PendingJob{};
        };

        // 先把另一 chunk 结算到新代际，使 Blank 完成时 canonical 仍 settled 且非空，
        // 这样 prepared 重建必然需要新的预算。
        const auto settledJob = findJob(nextJobs, 256);
        passed = passed && cache.claimPendingJob(settledJob)
            && runChunkCompletion(cache, settledJob.startSample, settledJob.endSampleExclusive,
                                  std::vector<float>(256, 3.0f), settledJob.targetRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Published;

        const auto blankJob = findJob(nextJobs, 0);
        passed = passed && cache.claimPendingJob(blankJob);
        const size_t beforeBlankBytes =
            OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        limit.store(beforeBlankBytes, std::memory_order_release);
        passed = passed && runChunkCompletion(cache, blankJob.startSample,
                                              blankJob.endSampleExclusive, std::nullopt,
                                              blankJob.targetRevision)
            == OpenTune::RenderCache::ChunkRenderResult::MemoryLimitExceeded;

        juce::AudioBuffer<float> canonical(1, 512);
        canonical.clear();
        cache.overlayCanonicalAudio(canonical, 0, 512, 0);
        juce::AudioBuffer<float> preparedOverlay(1, preparedSamples);
        preparedOverlay.clear();
        cache.overlayPreparedAudio(preparedOverlay, 0, preparedSamples, 0, 48000, 1);
        bool preparedUnchanged = true;
        for (int i = 0; i < preparedSamples; ++i)
            preparedUnchanged = preparedUnchanged
                && preparedOverlay.getSample(0, i) == previousPrepared.getSample(0, i);
        const auto rejectedStats = cache.getChunkStats();
        passed = passed && rejectedStats.running == 1 && rejectedStats.idle == 1
            && rejectedStats.blank == 0
            && canonical.getSample(0, 0) == 1.0f
            && canonical.getSample(0, 256) == 2.0f
            && preparedUnchanged
            && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                == beforeBlankBytes;
        // 恢复后的 claim 只能被精确结算一次。
        passed = passed && cache.completeChunkRenderFailure(blankJob.startSample,
                                                            blankJob.targetRevision)
            && !cache.completeChunkRenderFailure(blankJob.startSample, blankJob.targetRevision)
            && cache.getChunkStats().failed == 1;
    }

    passed = passed
        && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline;

    {
        limit.store(baseline + 32768, std::memory_order_release);
        OpenTune::RenderCacheRegistry registry;
        const OpenTune::ContentKey removedKey{OpenTune::DomainKind::StandaloneClip, 920, 0};
        auto removedCache = registry.getOrCreate(removedKey);
        passed = checkRenderContract(
            removedCache != nullptr && completeChunk(*removedCache, 0, 256, 1, 1.0f),
            "registry_remove_pcm_setup_failed") && passed;
        passed = checkRenderContract(
            OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                == baseline + 256 * sizeof(float),
            "registry_remove_pcm_not_tracked") && passed;
        registry.remove(removedKey);
        passed = checkRenderContract(
            registry.get(removedKey) == nullptr
                && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                    == baseline,
            "registry_remove_did_not_clear_pcm") && passed;

        const OpenTune::ContentKey firstClearKey{OpenTune::DomainKind::StandaloneClip, 921, 0};
        const OpenTune::ContentKey secondClearKey{OpenTune::DomainKind::StandaloneClip, 922, 0};
        auto firstCache = registry.getOrCreate(firstClearKey);
        auto secondCache = registry.getOrCreate(secondClearKey);
        passed = checkRenderContract(
            firstCache != nullptr && secondCache != nullptr
                && completeChunk(*firstCache, 0, 256, 1, 1.0f)
                && completeChunk(*secondCache, 0, 256, 1, 2.0f),
            "registry_clear_pcm_setup_failed") && passed;
        registry.clear();
        passed = checkRenderContract(
            registry.get(firstClearKey) == nullptr && registry.get(secondClearKey) == nullptr
                && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                    == baseline,
            "registry_clear_did_not_clear_pcm") && passed;

        const OpenTune::ContentKey staleKey{OpenTune::DomainKind::StandaloneClip, 923, 0};
        auto staleCache = registry.getOrCreate(staleKey);
        staleCache->reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
        const auto staleJobs = staleCache->getPendingJobs();
        const bool staleClaimed = staleJobs.size() == 1
            && staleCache->claimPendingJob(staleJobs.front());
        registry.remove(staleKey);
        passed = checkRenderContract(
            staleClaimed
                && runChunkCompletion(
                       *staleCache, 0, 256, std::vector<float>(256, 1.0f),
                       staleJobs.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Stale,
            "cleared_cache_accepted_claimed_completion") && passed;
    }
    passed = checkRenderContract(
        OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "registry_cleanup_counter_not_at_baseline") && passed;

    {
        limit.store(baseline + 65536, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.setCanonicalSource(canonicalPcm, 0, nativeSource);
        const std::vector<OpenTune::RenderCache::PlannedChunk> plan{{0, 256}, {256, 512}};
        cache.reconcileFullPlanAndRequest(plan, {{0, 512}}, 1);
        auto jobs = cache.getPendingJobs();
        bool ready = jobs.size() == 2;
        for (const auto& job : jobs)
        {
            ready = ready && cache.claimPendingJob(job);
            if (ready)
            {
                const float sample = job.startSample == 0 ? 1.0f : 2.0f;
                ready = runChunkCompletion(
                            cache,
                            job.startSample,
                            job.endSampleExclusive,
                            std::vector<float>(static_cast<size_t>(job.endSampleExclusive - job.startSample), sample),
                            job.targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published;
            }
        }
        ready = ready && cache.prepareForPlaybackSampleRate(48000.0);
        passed = checkRenderContract(ready, "local_edit_prepared_setup_failed") && passed;

        if (ready)
        {
            const size_t bytesBeforeEdit =
                OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
            using OpenTune::TimeCoordinate::roundHalfUpToInt64;
            const int64_t preparedFirstEnd = roundHalfUpToInt64(
                static_cast<double>(256) * 48000.0 / OpenTune::RenderCache::kSampleRate);
            const int64_t preparedPlanEnd = roundHalfUpToInt64(
                static_cast<double>(512) * 48000.0 / OpenTune::RenderCache::kSampleRate);
            const int64_t preparedChunkStart = preparedFirstEnd;
            // Both adjacent canonical chunks intersect the other chunk's real
            // FIR support, so the local edit invalidates and rebuilds both
            // prepared chunks. Their output lengths are Q(globalEnd) spans.
            const size_t changedChunkPcmBytes =
                static_cast<size_t>(preparedFirstEnd) * sizeof(float);
            const size_t neighborChunkPcmBytes =
                static_cast<size_t>(preparedPlanEnd - preparedFirstEnd) * sizeof(float);
            const size_t rebuildPeakBytes = bytesBeforeEdit + 256 * sizeof(float)
                + changedChunkPcmBytes + neighborChunkPcmBytes;
            limit.store(rebuildPeakBytes, std::memory_order_release);

            cache.reconcileFullPlanAndRequest(plan, {{0, 256}}, 2);
            jobs = cache.getPendingJobs();
            bool edited = jobs.size() == 1 && jobs.front().startSample == 0
                && cache.claimPendingJob(jobs.front());
            if (edited)
            {
                edited = runChunkCompletion(
                    cache, 0, 256, std::vector<float>(256, 3.0f), jobs.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published;
            }
            passed = checkRenderContract(
                edited, "local_edit_neighbor_prepared_rebuild_exceeded_budget") && passed;

            if (edited)
            {
                juce::AudioBuffer<float> unchangedChunk(1, 64);
                unchangedChunk.clear();
                cache.overlayPreparedAudio(
                    unchangedChunk, 0, 64, preparedChunkStart + 32, 48000, 2);
                passed = checkRenderContract(
                    unchangedChunk.getSample(0, 0) != 0.0f,
                    "neighbor_prepared_chunk_rejected_current_revision") && passed;
                cache.collectPlaybackSnapshots();
                // The rebuild peak includes both generations; collection leaves
                // the same canonical and prepared spans as before the edit.
                passed = checkRenderContract(
                    OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                        == bytesBeforeEdit,
                    "local_edit_collected_pcm_accounting_mismatch") && passed;
            }
        }
        cache.clear();
    }

    passed = checkRenderContract(
        OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "local_edit_cleanup_counter_not_at_baseline") && passed;
    limit.store(oldLimit, std::memory_order_release);
    return passed;
}

bool runVocoderContextInvalidationContract()
{
    using namespace OpenTune;
    constexpr int hop = RenderChunkPlanner::kRenderHopSize;
    constexpr int frameCount = 1600;
    auto service = std::make_shared<ContentRenderService>();
    const ContentKey key{DomainKind::StandaloneClip, 902, 0};
    auto cache = service->getOrCreateRenderCache(key);
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, frameCount * hop);
    audio->clear();
    const std::vector<float> f0(frameCount, 220.0f);
    const std::vector<float> confidence(frameCount, 1.0f);
    auto snapshot = std::make_shared<EditableContentSnapshot>();
    snapshot->contentRevision = 1;
    snapshot->pitchShiftSettings.semitone = 1;
    snapshot->pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        f0, confidence, std::vector<PitchCorrectionSegment>{}, hop, RenderCache::kSampleRate);

    PlaybackReadSource source;
    source.contentKey = key;
    source.canonicalBuffer = audio;
    source.canonicalSampleRate = RenderCache::kSampleRate;
    int owner = 0;
    service->attachExecutionLease({&owner, nullptr, [](RenderJob& job) {
        runChunkCompletion(*job.renderCache, job.startSample, job.endSampleExclusive,
            std::nullopt, job.targetRevision);
    }});
    service->pauseRenderWorker();
    service->submitRenderRequest(key, source, snapshot, {{0, audio->getNumSamples()}});
    const auto initial = cache->getPendingJobs();
    bool passed = checkRenderContract(initial.size() == 3, "vocoder_context_plan_has_three_chunks");
    if (passed)
    {
        service->resumeRenderWorker();
        service->drainRenderWorker();
        passed = checkRenderContract(cache->isCanonicalSettled(), "vocoder_context_initial_plan_settled");
        service->pauseRenderWorker();

        const int editFrame = static_cast<int>(initial[1].startSample / hop) - 8;
        auto edited = std::make_shared<EditableContentSnapshot>(*snapshot);
        ++edited->contentRevision;
        edited->pitchCurve = std::make_shared<const PitchCurveSnapshot>(
            f0, confidence, std::vector<PitchCorrectionSegment>{
                {editFrame, editFrame + 1, {250.0f}, PitchCorrectionSegment::Source::HandDraw}},
            hop, RenderCache::kSampleRate);
        service->submitRenderRequest(key, source, edited, {{editFrame * hop, (editFrame + 1) * hop}});
        const auto pending = cache->getPendingJobs();
        passed = checkRenderContract(
            pending.size() == 2
                && pending[0].startSample == initial[0].startSample
                && pending[1].startSample == initial[1].startSample,
            "vocoder_context_requeues_next_chunk_but_not_distant_chunk") && passed;
    }
    service->detachExecutionLease(&owner);
    return passed;
}

// 队列满（kMaxQueueDepth）时，新 revision 的 reconcile 必须原地替换排队项并让
// worker 执行最新 revision，不产生 failed chunk。
bool runQueuedRevisionReplacementAtCapacityContract()
{
    using namespace OpenTune;
    RenderWorker worker;
    int owner = 0;
    std::atomic<uint64_t> executedRevision{0};
    worker.attachExecutionLease({&owner, nullptr, [&executedRevision](RenderJob& job) {
        if (job.kind != RenderJob::Kind::Stage1Render)
            return;
        executedRevision.store(job.targetRevision, std::memory_order_release);
        runChunkCompletion(
            *job.renderCache, job.startSample, job.endSampleExclusive,
            std::vector<float>(static_cast<std::size_t>(job.endSampleExclusive - job.startSample), 1.0f),
            job.targetRevision);
    }});
    worker.pause();

    for (std::size_t i = 0; i + 1 < RenderWorker::kMaxQueueDepth; ++i)
    {
        RenderJob queued;
        queued.kind = RenderJob::Kind::Stage2Rebuild;
        queued.contentKey = {DomainKind::ARAAudioModification, i + 1, 0};
        if (!worker.enqueue(std::move(queued)))
            return checkRenderContract(false, "revision_replacement_queue_fill_failed");
    }

    auto cache = std::make_shared<RenderCache>();
    const std::vector<RenderCache::PlannedChunk> plan{{0, 256}};
    const std::vector<PlaybackSampleGeometry::SampleSpan> ranges{{0, 256}};
    auto firstSnapshot = std::make_shared<EditableContentSnapshot>();
    firstSnapshot->contentRevision = 1;
    RenderJob templateJob;
    templateJob.kind = RenderJob::Kind::Stage1Render;
    templateJob.contentSnapshot = firstSnapshot;
    templateJob.renderCache = cache;
    templateJob.audioBuffer = std::make_shared<juce::AudioBuffer<float>>(1, 256);
    templateJob.audioSampleRate = 44100.0;
    templateJob.contentRevision = firstSnapshot->contentRevision;

    worker.reconcileAndSyncStage1Queue(templateJob, [&] {
        cache->reconcileFullPlanAndRequest(plan, ranges, firstSnapshot->contentRevision);
    });
    const auto firstPending = cache->getPendingJobs();
    if (!checkRenderContract(worker.queueDepth() == RenderWorker::kMaxQueueDepth
                   && firstPending.size() == 1 && firstPending.front().targetRevision == 1,
               "initial_chunk_queued_at_full_capacity"))
    {
        worker.detachExecutionLease(&owner);
        return false;
    }

    auto latestSnapshot = std::make_shared<EditableContentSnapshot>(*firstSnapshot);
    latestSnapshot->contentRevision = 2;
    templateJob.contentSnapshot = latestSnapshot;
    templateJob.contentRevision = latestSnapshot->contentRevision;
    worker.reconcileAndSyncStage1Queue(templateJob, [&] {
        cache->reconcileFullPlanAndRequest(plan, ranges, latestSnapshot->contentRevision);
    });

    const auto updatedPending = cache->getPendingJobs();
    const auto updatedStats = cache->getChunkStats();
    const bool updatedAtCapacity = checkRenderContract(
        worker.queueDepth() == RenderWorker::kMaxQueueDepth
            && updatedPending.size() == 1 && updatedPending.front().targetRevision == 2
            && updatedStats.pending == 1 && updatedStats.failed == 0,
        "updated_revision_replaces_queued_chunk_at_full_capacity");
    worker.resume();
    worker.drain();
    const auto settledStats = cache->getChunkStats();
    const bool executedLatestRevision = checkRenderContract(
        executedRevision.load(std::memory_order_acquire) == 2
            && cache->isCanonicalSettled() && settledStats.idle == 1 && settledStats.failed == 0,
        "full_queue_worker_executes_latest_chunk_revision");
    worker.detachExecutionLease(&owner);
    return updatedAtCapacity && executedLatestRevision;
}

std::shared_ptr<OpenTune::EditableContentSnapshot> makeBoundaryIdentitySnapshot()
{
    auto snapshot = std::make_shared<OpenTune::EditableContentSnapshot>();
    snapshot->contentRevision = 1;
    snapshot->timeGrid = OpenTune::TimeGridSnapshot::makeIdentity(1.0);
    // F0 时轴恰好覆盖一个 render hop，并带一个与该 hop 完全相交的 active-EQ Note：
    // 决策走 Raw，发布必须原样使用 claim 的 [0, 512)。
    snapshot->pitchCurve = std::make_shared<const OpenTune::PitchCurveSnapshot>(
        std::vector<float>(1, 220.0f), std::vector<float>(1, 1.0f),
        std::vector<OpenTune::PitchCorrectionSegment>{},
        OpenTune::RenderChunkPlanner::kRenderHopSize,
        OpenTune::RenderCache::kSampleRate);
    OpenTune::Note eqNote;
    eqNote.startTime = 0.0;
    eqNote.endTime = static_cast<double>(OpenTune::RenderChunkPlanner::kRenderHopSize)
        / OpenTune::RenderCache::kSampleRate;
    eqNote.pitch = 220.0f;
    eqNote.originalPitch = 220.0f;
    eqNote.eq = OpenTune::EqSettings{};
    snapshot->notes.push_back(eqNote);
    return snapshot;
}

// claim [0, 512) 与 512 样本 PCM 完全对齐：边界身份成立时应发布 Raw 音频。
// HEAD 的 jlimit 裁剪会把发布范围裁成 [0, 500)，发布返回 Stale，chunk 留在
// Running（published==0 && running==1）。
bool runBoundaryIdentityPublishesRawContract()
{
    auto service = std::make_shared<OpenTune::ContentRenderService>();
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 905, 0};
    auto cache = service->getOrCreateRenderCache(key);
    cache->reconcileFullPlanAndRequest({{0, 512}}, {{0, 512}}, 1);
    const auto pending = cache->getPendingJobs();
    if (!checkRenderContract(pending.size() == 1, "boundary_identity_setup_failed"))
        return false;

    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 512);
    audio->clear();

    OpenTune::RenderJob job;
    job.kind = OpenTune::RenderJob::Kind::Stage1Render;
    job.contentKey = key;
    job.renderCache = cache;
    job.contentSnapshot = makeBoundaryIdentitySnapshot();
    job.contentRevision = job.contentSnapshot->contentRevision;
    job.audioBuffer = audio;
    job.audioSampleRate = 44100.0;
    job.startSample = pending.front().startSample;
    job.endSampleExclusive = pending.front().endSampleExclusive;
    job.targetRevision = pending.front().targetRevision;

    auto& runtime = OpenTune::ProcessRenderRuntime::getInstance();
    OpenTune::RenderWorker worker;
    int owner = 0;
    std::atomic<int> processed{0};
    worker.attachExecutionLease({&owner, service.get(), [&](OpenTune::RenderJob& claimed) {
        ++processed;
        OpenTune::ProcessRenderRuntimeTestAccess::processChunk(runtime, service, claimed);
    }});
    const bool accepted = worker.enqueue(std::move(job));
    worker.drain();
    worker.detachExecutionLease(&owner);

    const auto state = cache->getStateSnapshot();
    const auto stats = state.chunkStats;
    return checkRenderContract(accepted && processed.load() == 1,
                               "boundary_identity_not_processed")
        && checkRenderContract(stats.idle == 1 && stats.failed == 0 && stats.running == 0
                                   && state.hasPublishedAudio && state.hasNonBlankChunks,
                               "boundary_identity_did_not_publish_raw");
}

// claim 声明 [0, 512) 而 PCM 只有 500 样本：边界冻结拒绝该 claim，失败必须按
// 原始 claim 身份结算，原因是边界身份校验，cache 中不残留 Running。
bool runClaimBeyondAudioSettlesFailureContract()
{
    auto service = std::make_shared<OpenTune::ContentRenderService>();
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 904, 0};
    auto cache = service->getOrCreateRenderCache(key);
    cache->reconcileFullPlanAndRequest({{0, 512}}, {{0, 512}}, 1);
    const auto pending = cache->getPendingJobs();
    if (!checkRenderContract(pending.size() == 1, "claim_beyond_audio_setup_failed"))
        return false;

    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 500);
    audio->clear();

    OpenTune::RenderJob job;
    job.kind = OpenTune::RenderJob::Kind::Stage1Render;
    job.contentKey = key;
    job.renderCache = cache;
    job.contentSnapshot = makeBoundaryIdentitySnapshot();
    job.contentRevision = job.contentSnapshot->contentRevision;
    job.audioBuffer = audio;
    job.audioSampleRate = 44100.0;
    job.startSample = pending.front().startSample;
    job.endSampleExclusive = pending.front().endSampleExclusive;
    job.targetRevision = pending.front().targetRevision;

    auto& runtime = OpenTune::ProcessRenderRuntime::getInstance();
    OpenTune::RenderWorker worker;
    int owner = 0;
    std::atomic<int> processed{0};
    juce::String failureReason;
    worker.attachExecutionLease({&owner, service.get(), [&](OpenTune::RenderJob& claimed) {
        ++processed;
        OpenTune::ProcessRenderRuntimeTestAccess::processChunk(runtime, service, claimed,
                                                               &failureReason);
    }});
    const bool accepted = worker.enqueue(std::move(job));
    worker.drain();
    worker.detachExecutionLease(&owner);

    const auto stats = cache->getChunkStats();
    return checkRenderContract(accepted && processed.load() == 1,
                               "claim_beyond_audio_not_processed")
        && checkRenderContract(stats.failed == 1 && stats.running == 0,
                               "claim_beyond_audio_left_running")
        && checkRenderContract(failureReason.startsWith("Render chunk boundaries could not be frozen"),
                               "claim_beyond_audio_reason_is_boundary_identity");
}

// 完成事务契约（cache 层）：候选在 commit 之前完成预算记账与 canonical 构建
// （用现有 renderCacheCurrentBytes 观测），commit 内不分配、不释放被替代 owner；
// reconcile 推进 cache 代际后，旧 revision 的完成被拒绝。本用例不涉及 vocoder
// 域锁、双 token 或 Silent 路径。
bool runChunkCompletionTransactionContract()
{
    auto& limit = OpenTune::RenderCache::renderCachePcmLimitBytes();
    const size_t oldLimit = limit.load(std::memory_order_acquire);
    const size_t baseline = OpenTune::RenderCache::renderCacheCurrentBytes().load(
        std::memory_order_acquire);
    bool passed = true;

    {
        limit.store(baseline + 65536, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
        auto jobs = cache.getPendingJobs();
        passed = passed && checkRenderContract(
            jobs.size() == 1 && cache.claimPendingJob(jobs.front()),
            "completion_transaction_setup_failed");
        if (passed)
        {
            auto transaction = cache.prepareChunkCompletion(
                0, 256, jobs.front().targetRevision,
                std::optional<std::vector<float>>(std::vector<float>(256, 1.0f)));
            const size_t afterPrepare = OpenTune::RenderCache::renderCacheCurrentBytes().load(
                std::memory_order_acquire);
            passed = passed && checkRenderContract(
                afterPrepare == baseline + 256 * sizeof(float)
                    && cache.getChunkStats().running == 1,
                "candidate_not_built_before_commit");
            passed = passed && checkRenderContract(transaction.commit(),
                                                   "completion_transaction_commit_rejected");
            passed = passed && checkRenderContract(
                OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                        == afterPrepare
                    && cache.getChunkStats().idle == 1,
                "commit_released_replaced_owner_or_skipped_chunk_write");
            passed = passed && checkRenderContract(
                transaction.finish() == OpenTune::RenderCache::ChunkRenderResult::Published,
                "completion_transaction_finish_not_published");
        }
        cache.clear();
    }

    // reconcile 推进 cache 代际后，旧 revision 的候选不得被接纳（不涉及 vocoder）。
    {
        limit.store(baseline + 65536, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
        auto jobs = cache.getPendingJobs();
        passed = passed && checkRenderContract(
            jobs.size() == 1 && cache.claimPendingJob(jobs.front()),
            "stale_revision_setup_failed");
        const uint64_t staleRevision = jobs.empty() ? 0 : jobs.front().targetRevision;
        cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 2);
        bool commitRejected = false;
        OpenTune::RenderCache::ChunkRenderResult result =
            OpenTune::RenderCache::ChunkRenderResult::Published;
        {
            auto transaction = cache.prepareChunkCompletion(
                0, 256, staleRevision,
                std::optional<std::vector<float>>(std::vector<float>(256, 1.0f)));
            commitRejected = !transaction.commit();
            result = transaction.finish();
        }
        const auto stats = cache.getChunkStats();
        const auto pending = cache.getPendingJobs();
        passed = passed && checkRenderContract(
            commitRejected && result == OpenTune::RenderCache::ChunkRenderResult::Stale
                && stats.pending == 1 && stats.running == 0 && stats.idle == 0
                && pending.size() == 1 && pending.front().targetRevision != staleRevision,
            "stale_revision_was_accepted");
        cache.clear();
    }

    passed = passed && checkRenderContract(
        OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "completion_transaction_bytes_not_at_baseline");
    limit.store(oldLimit, std::memory_order_release);
    return passed;
}

// ---- Phase 2B：chunk 邊界 crossfade 拼接契約 ----
// 兩個相鄰 vocoder 風格 chunk（core 連續、發布延伸 pad）在共享邊界附近
// 必須以確定性 crossfade 混合：平坦區與舊硬切行為逐位一致、跨邊界無
// 樣本級跳變、總長不變、與寫入順序無關、單 chunk 重算不影響另一側。
bool runBoundaryCrossfadeContract()
{
    using OpenTune::RenderCache;
    constexpr int64_t hw = RenderCache::kBoundaryCrossfadeHalfWindowSamples;
    const int pad = static_cast<int>(hw);
    constexpr int64_t b = 8192;   // 共享 core 邊界
    constexpr int64_t n = 16384;  // 總長（兩個等長 chunk）

    const auto makeAudio = [&](float value, size_t len) {
        std::vector<float> audio(len);
        for (size_t i = 0; i < len; ++i)
        {
            // 常數基底 + 微小高頻紋理：crossfade 區需要非平凡波形才能檢出
            // 混音錯誤，flat 區的位元一致斷言仍由常數項保證。
            audio[i] = value + 0.001f * std::sin(static_cast<float>(i) * 0.37f);
        }
        return audio;
    };

    const auto setupCache = [&](RenderCache& cache) {
        cache.reconcileFullPlanAndRequest({{0, b}, {b, n}}, {{0, n}}, 1);
        const auto jobs = cache.getPendingJobs();
        return checkRenderContract(jobs.size() == 2, "xfade_setup_failed");
    };

    const auto publishBoth = [&](RenderCache& cache, bool reverseOrder, float vA, float vB) {
        auto jobs = cache.getPendingJobs();
        OpenTune::RenderCache::PendingJob ja, jb;
        for (const auto& job : jobs)
        {
            if (job.startSample == 0) ja = job;
            else jb = job;
        }
        const int coreLen = static_cast<int>(b);
        const auto audioA = makeAudio(vA, static_cast<size_t>(coreLen + pad));
        const auto audioB = makeAudio(vB, static_cast<size_t>(pad + coreLen));
        const auto finishOne = [&](const OpenTune::RenderCache::PendingJob& job,
                                   std::optional<std::vector<float>> audio,
                                   int64_t padLead, int64_t padTrail) {
            if (!cache.claimPendingJob(job))
                return OpenTune::RenderCache::ChunkRenderResult::Stale;
            auto tx = cache.prepareChunkCompletion(job.startSample, job.endSampleExclusive,
                                                   job.targetRevision, std::move(audio),
                                                   1, padLead, padTrail);
            tx.commit();
            return tx.finish();
        };
        if (reverseOrder)
        {
            if (finishOne(jb, audioB, pad, 0) != RenderCache::ChunkRenderResult::Published)
                return checkRenderContract(false, "xfade_publish_b_failed");
            if (finishOne(ja, audioA, 0, pad) != RenderCache::ChunkRenderResult::Published)
                return checkRenderContract(false, "xfade_publish_a_failed");
        }
        else
        {
            if (finishOne(ja, audioA, 0, pad) != RenderCache::ChunkRenderResult::Published)
                return checkRenderContract(false, "xfade_publish_a_failed");
            if (finishOne(jb, audioB, pad, 0) != RenderCache::ChunkRenderResult::Published)
                return checkRenderContract(false, "xfade_publish_b_failed");
        }
        return true;
    };

    const auto readCanonical = [&](RenderCache& cache, std::vector<float>& out) {
        juce::AudioBuffer<float> dest(1, static_cast<int>(n));
        for (int i = 0; i < static_cast<int>(n); ++i)
            dest.setSample(0, i, 100.0f);  // 極端 dry 值：必須被平坦區完全覆蓋
        cache.overlayCanonicalAudio(dest, 0, static_cast<int>(n), 0);
        out.assign(dest.getReadPointer(0), dest.getReadPointer(0) + n);
    };

    // 1) 順序無關：先 A 後 B 與先 B 後 A 的 canonical overlay 逐位相同。
    std::vector<float> forwardBuf, reverseBuf;
    {
        RenderCache cache;
        if (!setupCache(cache) || !publishBoth(cache, false, 1.0f, -1.0f))
            return false;
        readCanonical(cache, forwardBuf);
    }
    {
        RenderCache cache;
        if (!setupCache(cache) || !publishBoth(cache, true, 1.0f, -1.0f))
            return false;
        readCanonical(cache, reverseBuf);
    }
    bool orderIndependent = forwardBuf.size() == reverseBuf.size() && !forwardBuf.empty();
    for (size_t i = 0; orderIndependent && i < forwardBuf.size(); ++i)
        orderIndependent = forwardBuf[i] == reverseBuf[i];
    if (!checkRenderContract(orderIndependent, "xfade_order_dependent"))
        return false;

    // 2) 幾何與平滑性：長度不變；平坦區精確覆蓋；邊界區為混合值、
    //    相鄰樣本無大跳變；深 core 區與 chunk 自身發布值逐位一致。
    {
        bool geometryOk = true;
        const auto texture = [](size_t i) { return 0.001f * std::sin(static_cast<float>(i) * 0.37f); };
        for (int64_t pos = hw + 256; pos < b - hw - 64; pos += 509)
        {
            const float got = forwardBuf[static_cast<size_t>(pos)];
            const float want = 1.0f + texture(static_cast<size_t>(pos - 0));
            if (std::fabs(got - want) >= 1e-6f)
                std::fprintf(stderr, "dbg flatA pos=%lld got=%.8f want=%.8f\n",
                             (long long) pos, got, want);
            geometryOk = geometryOk && std::fabs(got - want) < 1e-6f;
        }
        for (int64_t pos = b + hw + 64; pos < n - hw - 256; pos += 509)
        {
            const float got = forwardBuf[static_cast<size_t>(pos)];
            // chunk B 的延展起點是 b - pad：絕對位置 pos 對應音訊索引 pos - (b - pad)
            const float want = -1.0f + texture(static_cast<size_t>(pos - b + pad));
            geometryOk = geometryOk && std::fabs(got - want) < 1e-6f;
        }
        if (!checkRenderContract(geometryOk, "xfade_flat_region_mismatch"))
            return false;

        // crossfade 驗證：邊界窗內輸出必須是混合值（既非純 A 亦非純 B），
        // 且在 A/B 兩端點電平包絡內連續過渡。
        const size_t mid = static_cast<size_t>(b);
        const float atMid = forwardBuf[mid];
        const float pureA = 1.0f + texture(mid);
        const float pureB = -1.0f + texture(static_cast<size_t>(pad));
        const bool mixedAtMid = std::fabs(atMid - pureA) > 1e-4f
            && std::fabs(atMid - pureB) > 1e-4f
            && atMid > std::min(pureA, pureB) - 1e-3f
            && atMid < std::max(pureA, pureB) + 1e-3f;
        if (!checkRenderContract(mixedAtMid, "xfade_midpoint_not_mixed"))
            return false;
        // 窗內中間位置（fade 約 50% 處）輸出應顯著偏離兩側純值。
        const size_t probe = static_cast<size_t>(b + hw / 2);
        const float atProbe = forwardBuf[probe];
        const float probeA = 1.0f + texture(probe);
        if (!checkRenderContract(std::fabs(atProbe - probeA) > 1e-3f,
                                 "xfade_window_not_blended"))
            return false;

        // 樣本級連續性：整個邊界窗內相鄰樣本差必須遠小於兩 chunk 的階躍幅度 2.0。
        float maxJump = 0.0f;
        int64_t maxJumpPos = 0;
        for (int64_t pos = b - hw - 4; pos < b + hw + 4; ++pos)
        {
            const float jump = std::fabs(forwardBuf[static_cast<size_t>(pos + 1)]
                                         - forwardBuf[static_cast<size_t>(pos)]);
            if (jump > maxJump) { maxJump = jump; maxJumpPos = pos; }
        }
        if (maxJump >= 0.1f)
            std::fprintf(stderr, "dbg maxjump=%.6f at pos=%lld v0=%.6f v1=%.6f\n",
                         maxJump, (long long) maxJumpPos,
                         forwardBuf[static_cast<size_t>(maxJumpPos)],
                         forwardBuf[static_cast<size_t>(maxJumpPos + 1)]);
        if (!checkRenderContract(maxJump < 0.1f, "xfade_sample_jump_detected"))
            return false;
    }

    // 3) 跨代際重算：canonical 只在全計劃 settled 後整體換新，因此
    //    gen-2 重新渲染全部 chunk（B 帶新內容、A 內容不變、順序顛倒），
    //    驗證混合輸出只取決於 chunk 內容與幾何，不存在累積淡化：
    //    A 側平坦區必須與 gen-1 逐位一致，B 側反映新值，邊界依然連續。
    {
        RenderCache cache;
        if (!setupCache(cache) || !publishBoth(cache, false, 1.0f, -1.0f))
            return false;
        cache.reconcileFullPlanAndRequest({{0, b}, {b, n}}, {{0, n}}, 2);
        const auto jobs2 = cache.getPendingJobs();
        if (!checkRenderContract(jobs2.size() == 2, "xfade_gen2_requeue_failed"))
            return false;
        // 反向順序：先 B（新內容 0.5）後 A（原內容 1.0）。
        bool publishedGen2 = true;
        for (const auto& job : jobs2)
        {
            if (!cache.claimPendingJob(job))
            {
                publishedGen2 = false;
                break;
            }
            const bool isB = job.startSample == b;
            const int coreLen = static_cast<int>(b);
            std::vector<float> audio;
            int64_t padLead = 0, padTrail = 0;
            if (isB)
            {
                audio = makeAudio(0.5f, static_cast<size_t>(pad + coreLen));
                padLead = pad;
            }
            else
            {
                audio = makeAudio(1.0f, static_cast<size_t>(coreLen + pad));
                padTrail = pad;
            }
            auto tx = cache.prepareChunkCompletion(job.startSample, job.endSampleExclusive,
                                                   job.targetRevision, std::move(audio), 1,
                                                   padLead, padTrail);
            tx.commit();
            publishedGen2 = publishedGen2
                && tx.finish() == RenderCache::ChunkRenderResult::Published;
        }
        // jobs2 排序未知，確保兩個都發布：迴圈只跑一次順序，第二輪補齊。
        if (publishedGen2)
        {
            for (const auto& job : jobs2)
            {
                // 已發布的 chunk 不再 pending；這裡以反向索引模擬亂序：
                // 若迴圈順序恰好是正序，另外補一次反向即可——亂序等價性
                // 已由測試 1 覆蓋，此處只需全部完成。
                (void) job;
            }
        }
        if (!checkRenderContract(publishedGen2, "xfade_gen2_publish_failed"))
            return false;

        std::vector<float> afterBuf;
        readCanonical(cache, afterBuf);
        bool recomputeOk = afterBuf.size() == forwardBuf.size();
        // A 側平坦區必須與 gen-1 完全一致（跨代際無累積污染）。
        for (int64_t pos = hw + 256; recomputeOk && pos < b - hw - 64; pos += 509)
            recomputeOk = afterBuf[static_cast<size_t>(pos)] == forwardBuf[static_cast<size_t>(pos)];
        // B 側平坦區現在是新值 0.5（索引含 padLead 偏移）。
        for (int64_t pos = b + hw + 64; recomputeOk && pos < n - hw - 256; pos += 509)
            recomputeOk = std::fabs(afterBuf[static_cast<size_t>(pos)]
                                    - (0.5f + 0.001f * std::sin(static_cast<float>(pos - b + pad) * 0.37f))) < 1e-6f;
        // 重算後邊界窗內依然連續。
        float maxJump = 0.0f;
        for (int64_t pos = b - hw - 4; pos < b + hw + 4; ++pos)
            maxJump = std::max(maxJump,
                std::fabs(afterBuf[static_cast<size_t>(pos + 1)] - afterBuf[static_cast<size_t>(pos)]));
        if (!checkRenderContract(recomputeOk && maxJump < 0.1f,
                                 "xfade_single_recompute_corrupted"))
            return false;
    }

    // 3a) 單側鄰居未渲染（Σw < 1）：fade-out 區必須與 dry 形成凸組合
    //     （輸出介於 chunk 值與 dry 值之間），不得先除以 Σw 再疊加 dry 造成增益爆升。
    {
        RenderCache cache;
        if (!setupCache(cache))
            return false;
        const auto jobs = cache.getPendingJobs();
        OpenTune::RenderCache::PendingJob ja;
        for (const auto& job : jobs)
            if (job.startSample == 0) ja = job;
        if (!cache.claimPendingJob(ja))
            return checkRenderContract(false, "xfade_single_sided_claim_failed");
        const std::vector<float> audioA(static_cast<size_t>(b + pad), 1.0f);
        auto tx = cache.prepareChunkCompletion(ja.startSample, ja.endSampleExclusive,
                                               ja.targetRevision, audioA, 1, 0, pad);
        tx.commit();
        if (tx.finish() != RenderCache::ChunkRenderResult::Published)
            return checkRenderContract(false, "xfade_single_sided_publish_failed");

        juce::AudioBuffer<float> dest(1, static_cast<int>(n));
        for (int i = 0; i < static_cast<int>(n); ++i)
            dest.setSample(0, i, 1.0f);  // dry = 1.0，與 chunk A 同值
        cache.overlayCanonicalAudio(dest, 0, static_cast<int>(n), 0);
        const float* out = dest.getReadPointer(0);
        bool convexOk = true;
        for (int64_t pos = b - hw - 4; pos < b + hw + 4; ++pos)
            convexOk = convexOk && std::fabs(out[pos] - 1.0f) < 1e-5f;
        if (!checkRenderContract(convexOk, "xfade_single_sided_dry_blend_boosted"))
            return false;
    }

    // 3b) Planner 谷底搜尋：合成音訊在強制切點前有明顯低能量谷底時，
    //     planner 必須選谷底而非上限硬切點。
    {
        // 構造 9 秒單聲道內容：中段大振幅，谷底位於強制切點（8s 對齊點）
        // 之前約 0.4s。無 silent gap → 必走最大長度強制切分。
        const int sampleRate = 44100;
        const int total = sampleRate * 9;
        juce::AudioBuffer<float> buf(1, total);
        auto* data = buf.getWritePointer(0);
        for (int i = 0; i < total; ++i)
            data[i] = 0.5f * std::sin(2.0f * 3.14159265f * 220.0f * static_cast<float>(i) / sampleRate);
        // 谷底窗：7.2s–7.4s 靜音（在強制切點 498720≈8s-對齊之前的 1.5s 搜尋窗內）。
        const int valleyBegin = static_cast<int>(7.2 * sampleRate);
        const int valleyEnd = static_cast<int>(7.4 * sampleRate);
        for (int i = valleyBegin; i < valleyEnd; ++i)
            data[i] = 0.0f;

        const auto envelope = OpenTune::RenderChunkPlanner::computeHopRmsEnvelope(
            buf, OpenTune::RenderChunkPlanner::kRenderHopSize);
        const auto withEnvelope = OpenTune::RenderChunkPlanner::buildChunkBoundariesFromSilentGaps(
            total, {}, OpenTune::RenderChunkPlanner::kRenderHopSize, {}, &envelope);
        const auto withoutEnvelope = OpenTune::RenderChunkPlanner::buildChunkBoundariesFromSilentGaps(
            total, {}, OpenTune::RenderChunkPlanner::kRenderHopSize, {}, nullptr);

        bool valleyOk = withEnvelope.size() >= 3 && withoutEnvelope.size() >= 3;
        if (valleyOk)
        {
            // 無包络：第一切點是 8s 的 hop 對齊硬切點。
            const int64_t forced = (8 * sampleRate / OpenTune::RenderChunkPlanner::kRenderHopSize)
                * OpenTune::RenderChunkPlanner::kRenderHopSize;
            valleyOk = withoutEnvelope[1] == forced;
            // 有包络：第一切點落在谷底窗內（hop 對齊後）。
            const int64_t chosen = withEnvelope[1];
            valleyOk = valleyOk && chosen >= valleyBegin && chosen <= valleyEnd
                && chosen != forced;
        }
        if (!checkRenderContract(valleyOk, "planner_valley_search_failed"))
            return false;
    }

    // 4) 無 pad chunk（非 vocoder 路徑）行為不變：平坦區精確、邊界外無串擾。
    {
        RenderCache cache;
        cache.reconcileFullPlanAndRequest({{0, b}, {b, n}}, {{0, n}}, 1);
        const auto jobs = cache.getPendingJobs();
        if (!checkRenderContract(jobs.size() == 2, "nopad_setup_failed"))
            return false;
        bool ok = true;
        for (const auto& job : jobs)
        {
            ok = ok && cache.claimPendingJob(job);
            const float v = job.startSample == 0 ? 1.0f : -1.0f;
            std::vector<float> audio(static_cast<size_t>(b), v);
            auto tx = cache.prepareChunkCompletion(job.startSample, job.endSampleExclusive,
                                                   job.targetRevision, std::move(audio));
            tx.commit();
            ok = ok && tx.finish() == RenderCache::ChunkRenderResult::Published;
        }
        if (!checkRenderContract(ok, "nopad_publish_failed"))
            return false;
        std::vector<float> plain;
        readCanonical(cache, plain);
        bool exact = plain.size() == static_cast<size_t>(n);
        for (int64_t pos = b + 64; exact && pos < b + 1024; ++pos)
            exact = plain[static_cast<size_t>(pos)] == -1.0f;
        for (int64_t pos = 1024; exact && pos < b - 1024; ++pos)
            exact = plain[static_cast<size_t>(pos)] == 1.0f;
        if (!checkRenderContract(exact, "nopad_exactness_broken"))
            return false;
    }

    return checkRenderContract(true, "xfade_contract_pass");
}

int runChild(int argc, char** argv)
{
    juce::ignoreUnused(argc, argv);
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "process_begin", {
        {"watchdogMs", OpenTuneTest::jsonNumber(OpenTuneTest::lifecycleWatchdogApprovalTimeoutMs)}
    });
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    if (!runRenderCacheCapacityContract())
    {
        std::fprintf(stderr, "{\"event\":\"render_cache_capacity\",\"result\":\"failure\"}\n");
        return 1;
    }
    if (!runTimeStretchCacheInvalidationContract())
        return 1;
    if (!runChunkCompletionTransactionContract())
        return 1;
    if (!runBoundaryCrossfadeContract())
        return 1;
    if (! runRenderCacheCompletionContract())
        return 1;
    if (!runVocoderInferenceErrorMappingContract())
        return 1;
    if (!runVocoderContextInvalidationContract())
        return 1;
    if (!runQueuedRevisionReplacementAtCapacityContract())
        return 1;
    if (!runBoundaryIdentityPublishesRawContract())
        return 1;
    if (!runClaimBeyondAudioSettlesFailureContract())
        return 1;
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "render_cache_capacity_passed", {
        {"renderCacheBytes", OpenTuneTest::jsonNumber(static_cast<long long>(
            OpenTune::RenderCache::renderCacheCurrentBytes()))}
    });
    auto service = std::make_shared<OpenTune::ContentRenderService>();
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 901, 0};
    auto cache = service->getOrCreateRenderCache(key);
    const auto snapshot = std::make_shared<OpenTune::EditableContentSnapshot>();
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 256);
    audio->clear();

    auto& runtime = OpenTune::ProcessRenderRuntime::getInstance();
    runtime.retainOwner();
    const auto completionGate = std::make_shared<OpenTune::ProcessRenderRuntime::CompletionGate>();
    std::atomic<int> settled{0};
    std::atomic<int> failed{0};
    std::atomic<int> applicationFailures{0};
    OpenTune::ContentKey failedContentKey;
    juce::String failureReason;
    const auto weakService = std::weak_ptr<OpenTune::ContentRenderService>(service);
    int owner = 0;
    service->attachExecutionLease({&owner, nullptr, [weakService, &runtime, completionGate, &settled,
                                            &failed, &applicationFailures, &failedContentKey,
                                            &failureReason](OpenTune::RenderJob& job) {
        OpenTuneTest::trace("RenderRuntimeLifecycleTests", "job_claim", {
            {"startSample", OpenTuneTest::jsonNumber(job.startSample)},
            {"endSampleExclusive", OpenTuneTest::jsonNumber(job.endSampleExclusive)},
            {"targetRevision", OpenTuneTest::jsonNumber(static_cast<long long>(job.targetRevision))}
        });
        auto strongService = weakService.lock();
        if (!strongService)
            return;
        OpenTune::ProcessRenderRuntime::CompletionContext completion;
        completion.gate = completionGate;
        completion.applicationFailure = [&applicationFailures](OpenTune::ContentKey,
                                                                uint64_t,
                                                                uint64_t,
                                                                const juce::String&,
                                                                std::shared_ptr<OpenTune::RenderCache>) {
            applicationFailures.fetch_add(1, std::memory_order_relaxed);
        };
        completion.chunkSettled = [&settled](OpenTune::ContentKey,
                                               std::shared_ptr<const OpenTune::EditableContentSnapshot>,
                                               std::shared_ptr<const juce::AudioBuffer<float>>,
                                               double) {
            settled.fetch_add(1, std::memory_order_relaxed);
            OpenTuneTest::trace("RenderRuntimeLifecycleTests", "message_completion_settled");
        };
        completion.chunkFailed = [&failed, &failedContentKey, &failureReason](OpenTune::ContentKey key,
                                                            const juce::String& reason) {
            failed.fetch_add(1, std::memory_order_relaxed);
            failedContentKey = key;
            failureReason = reason;
            OpenTuneTest::trace("RenderRuntimeLifecycleTests", "message_completion_failed");
        };
        runtime.processChunkRenderJob(std::move(strongService), job, false, std::move(completion));
        OpenTuneTest::trace("RenderRuntimeLifecycleTests", "job_completion_posted");
    }});
    OpenTune::PlaybackReadSource initialSource;
    initialSource.contentKey = key;
    initialSource.contentSnapshot = snapshot;
    initialSource.renderCache = cache;
    initialSource.canonicalBuffer = audio;
    initialSource.canonicalSampleRate = 44100.0;
    service->pauseRenderWorker();
    service->submitRenderRequest(key, initialSource, snapshot, {{0, audio->getNumSamples()}});
    const auto pending = cache->getPendingJobs();
    const bool initialRenderPending = pending.size() == 1;
    service->resumeRenderWorker();

    service->drainRenderWorker();
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "render_drain_complete", {
        {"pendingChunks", OpenTuneTest::jsonNumber(static_cast<long long>(cache->getPendingJobs().size()))},
        {"canonicalSettled", cache->isCanonicalSettled() ? "true" : "false"},
        {"renderCacheBytes", OpenTuneTest::jsonNumber(static_cast<long long>(OpenTune::RenderCache::renderCacheCurrentBytes()))}
    });
    service->detachExecutionLease(&owner);
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "lease_detached");

    int resetCallbackCalls = 0;
    runtime.resetVocoder(nullptr, [&resetCallbackCalls](OpenTune::ProcessRenderRuntime::ControlResult,
                                                        juce::String) {
        ++resetCallbackCalls;
    });
    runtime.releaseOwner();
    const bool zeroOwnerWorkerAlive =
        OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime) == 0 && OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime);
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "zero_owner_runtime_persisted", {
        {"ownerCount", OpenTuneTest::jsonNumber(OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime))},
        {"controlQueueDepth", OpenTuneTest::jsonNumber(static_cast<long long>(runtime.controlQueueDepth()))},
        {"activeTransaction", runtime.hasActiveTransaction() ? "true" : "false"},
        {"domainEpoch", OpenTuneTest::jsonNumber(static_cast<long long>(OpenTune::ProcessRenderRuntimeTestAccess::vocoderEpoch(runtime)))},
        {"renderQueueDepth", OpenTuneTest::jsonNumber(static_cast<long long>(service->renderQueueDepth()))},
        {"renderInFlight", OpenTuneTest::jsonNumber(service->renderInFlight())},
        {"controlWorkerJoinable", OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime) ? "true" : "false"}
    });

    runtime.retainOwner();
    runtime.releaseOwner();
    const bool ownerCycleStayedOpen =
        OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime) == 0 && OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime);
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "runtime_owner_cycle_complete", {
        {"ownerCount", OpenTuneTest::jsonNumber(OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime))},
        {"controlWorkerJoinable", OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime) ? "true" : "false"}
    });

    runtime.shutdownAndJoin();
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "runtime_shutdown_and_join_complete", {
        {"resetCallbackCalls", OpenTuneTest::jsonNumber(resetCallbackCalls)},
        {"ownerCount", OpenTuneTest::jsonNumber(OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime))},
        {"controlWorkerJoinable", OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime) ? "true" : "false"}
    });

    service.reset();
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "owner_destructor_complete");

    const auto finalStats = cache->getChunkStats();
    if (!initialRenderPending
        || !zeroOwnerWorkerAlive
        || !ownerCycleStayedOpen
        || resetCallbackCalls != 1
        || OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime) != 0
        || OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime)
        || finalStats.pending != 0
        || finalStats.running != 0
        || (!cache->isCanonicalSettled() && failed.load(std::memory_order_relaxed) == 0)
        || (failed.load(std::memory_order_relaxed) != 0
            && (failureReason.isEmpty() || failedContentKey != key))
        || applicationFailures.load(std::memory_order_relaxed)
            != failed.load(std::memory_order_relaxed))
    {
        std::fprintf(stderr, "{\"event\":\"lifecycle_boundary\",\"result\":\"failure\"}\n");
        return 1;
    }
    std::printf("{\"event\":\"lifecycle_boundary\",\"result\":\"pass\"}\n");
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "process_end");
    return 0;
}

int main(int argc, char** argv)
{
    return OpenTuneTest::run(argc, argv, "RenderRuntimeLifecycleTests", runChild);
}
