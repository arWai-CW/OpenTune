#include "RenderCache.h"
#include "../DSP/ResamplingManager.h"
#include "Utils/AppLogger.h"
#include "Utils/PlaybackSampleGeometry.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

namespace OpenTune {

namespace {

int channelOrFirst(int channel, size_t numChannels) noexcept;
const float* planarChannel(const std::vector<float>& audio, size_t frames, int channel) noexcept;

inline constexpr double kBoundaryPi = 3.14159265358979323846;

// 单 chunk 在绝对位置 pos 的确定性边界权重。
// 核心区间内、远离边界处权重为 1；核心起点/终点附近 ±halfWindow 内为
// sin²/cos² 渐变；延展 pad 覆盖之外为 0。相邻连续 chunk 在同一共享边界上
// 的权重恰好互补（cos²+sin²=1），与写入顺序无关，重复计算不累积。
template <typename ChunkT>
inline float chunkBoundaryWeight(const ChunkT& chunk, int64_t pos, int64_t halfWindow) noexcept
{
    const int64_t extLo = chunk.startSample - chunk.padLead;
    const int64_t extHi = chunk.endSampleExclusive + chunk.padTrail;
    if (pos < extLo || pos >= extHi)
        return 0.0f;
    if (halfWindow <= 0)
        return (pos >= chunk.startSample && pos < chunk.endSampleExclusive) ? 1.0f : 0.0f;

    // 漸變只存在於各側 pad 覆蓋的重疊帶內；核心內不 fade 的位置權重
    // 精確為 1.0f（不能依賴 sin(π/2) 的浮點結果，否則平坦區會摻入微量
    // dry 底）。無 pad 的一側完全不 fade：非 vocoder 路徑（pad=0）保持
    // 原 replace 語義逐位不變。
    // 漸變窗以 core 邊界為中心 ±halfWindow：跨越 pad 與 core 邊緣，
    // 相鄰連續 chunk 的 sin²/cos² 在共享窗內互補（總和為 1）。無 pad
    // 的一側不產生 fade（非 vocoder 路徑保持原 replace 語義）；fade
    // 區外 core 位置權重精確為 1.0f（不依賴 sin(π/2) 浮點結果）。
    float w = 1.0f;
    const int64_t cs = chunk.startSample;
    if (chunk.padLead > 0 && pos < cs + halfWindow)
    {
        if (pos <= cs - halfWindow)
            return 0.0f;
        const double alpha = static_cast<double>(pos - (cs - halfWindow))
            / (2.0 * static_cast<double>(halfWindow));
        const double s = std::sin(alpha * kBoundaryPi * 0.5);
        w *= static_cast<float>(s * s);
    }
    const int64_t ce = chunk.endSampleExclusive;
    if (chunk.padTrail > 0 && pos >= ce - halfWindow)
    {
        if (pos >= ce + halfWindow)
            return 0.0f;
        const double alpha = static_cast<double>(pos - (ce - halfWindow))
            / (2.0 * static_cast<double>(halfWindow));
        const double c = std::cos(alpha * kBoundaryPi * 0.5);
        w *= static_cast<float>(c * c);
    }
    return w;
}

// 把 chunks 的延展 PCM 以确定性边界权重混入 destination（初始内容为 dry 底）。
// 输出 = dry·max(0, 1-Σw) + Σw·a：
//  - 核心平坦区 w=1 → 逐位等于 chunk 音频（等价原 replace 语义）；
//  - 相邻 chunk 重叠窗内 Σw=1 → 纯 crossfade，不掺 dry；
//  - 邻居缺失（stale/blank/计划边缘）时退化为与 dry 的平滑过渡，无硬切换。
// 无堆分配：按固定大小块处理，可在音频线程使用。
template <typename ChunkT, typename IncludeFn>
void mixChunksIntoDestination(const std::vector<ChunkT>& chunks, IncludeFn&& includeChunk,
                              juce::AudioBuffer<float>& destination, int destStartSample,
                              int writableSamples, int64_t requestStart, int64_t halfWindow)
{
    constexpr int kMixBlockSize = 1024;
    const int numChannels = destination.getNumChannels();

    for (int ch = 0; ch < numChannels; ++ch)
    {
        for (int blockStart = 0; blockStart < writableSamples; blockStart += kMixBlockSize)
        {
            const int blockLen = std::min(kMixBlockSize, writableSamples - blockStart);
            const int64_t blockPosStart = requestStart + blockStart;
            const int64_t blockPosEnd = blockPosStart + blockLen;
            const int destBlockOffset = destStartSample + blockStart;

            float dry[kMixBlockSize];
            float wsum[kMixBlockSize];
            float* destWrite = destination.getWritePointer(ch, destBlockOffset);
            std::memcpy(dry, destWrite, sizeof(float) * static_cast<size_t>(blockLen));
            std::memset(wsum, 0, sizeof(float) * static_cast<size_t>(blockLen));
            std::memset(destWrite, 0, sizeof(float) * static_cast<size_t>(blockLen));

            bool anyContribution = false;
            for (const auto& chunk : chunks)
            {
                if (!includeChunk(chunk))
                    continue;
                if (!chunk.audio || chunk.audio->empty())
                    continue;
                const int64_t extLo = chunk.startSample - chunk.padLead;
                const int64_t extHi = chunk.endSampleExclusive + chunk.padTrail;
                if (extHi <= blockPosStart)
                    continue;
                if (extLo >= blockPosEnd)
                {
                    // chunks 按 startSample 排序；即使後續 chunk 帶有最大
                    // padLead=halfWindow，延展起點也不會小於 startSample - halfWindow。
                    if (chunk.startSample - halfWindow >= blockPosEnd)
                        break;
                    continue;
                }

                const size_t frames = static_cast<size_t>(extHi - extLo);
                if (chunk.audio->size() % frames != 0)
                    continue;
                const float* src = planarChannel(*chunk.audio, frames, ch);
                // src[0] 对应绝对位置 extLo

                // 平坦区（权重恰为 1）：fade 區外的 core 位置。重疊位置
                // （鄰居權重 > 0）由 Σw 歸一化正確處理，與寫入順序無關。
                const int64_t cs = chunk.startSample;
                const int64_t ce = chunk.endSampleExclusive;
                const int64_t flatEdgeLo = chunk.padLead > 0 ? cs + halfWindow : cs;
                const int64_t flatEdgeHi = chunk.padTrail > 0 ? ce - halfWindow : ce;
                const int64_t flatLo = std::max(blockPosStart, flatEdgeLo);
                const int64_t flatHi = std::min(blockPosEnd, flatEdgeHi);
                if (flatHi > flatLo)
                {
                    const int64_t srcOff = flatLo - extLo;
                    const int dstOff = static_cast<int>(flatLo - blockPosStart);
                    const int len = static_cast<int>(flatHi - flatLo);
                    for (int i = 0; i < len; ++i)
                    {
                        destWrite[dstOff + i] += src[srcOff + i];
                        wsum[dstOff + i] += 1.0f;
                    }
                    anyContribution = true;
                }

                // 渐变区：覆盖范围内除平坦区之外的位置，逐样本计算权重
                const int64_t rampLo = std::max(blockPosStart, extLo);
                const int64_t rampHi = std::min(blockPosEnd, extHi);
                for (int64_t pos = rampLo; pos < rampHi; ++pos)
                {
                    if (pos >= flatLo && pos < flatHi)
                        continue;
                    const float w = chunkBoundaryWeight(chunk, pos, halfWindow);
                    if (w <= 0.0f)
                        continue;
                    const int idx = static_cast<int>(pos - blockPosStart);
                    destWrite[idx] += w * src[pos - extLo];
                    wsum[idx] += w;
                    anyContribution = true;
                }
            }

            if (!anyContribution)
            {
                // 无 chunk 覆盖：恢复 dry
                std::memcpy(destWrite, dry, sizeof(float) * static_cast<size_t>(blockLen));
                continue;
            }
            for (int i = 0; i < blockLen; ++i)
            {
                // Σw >= 1（含 sin²+cos² 浮點誤差）時歸一化，確保重疊區精確回到
                // chunk 電平；Σw < 1（單側鄰居缺失或未渲染）時保留原權重並以
                // 1 - Σw 補 dry，構成凸組合而不產生增益抬升或硬跳變。
                const float w = wsum[i];
                if (w >= 1.0f - 1.0e-6f)
                    destWrite[i] /= w;
                else
                    destWrite[i] += dry[i] * (1.0f - w);
            }
        }
    }
}

uint64_t nextRenderGeneration() noexcept
{
    static std::atomic<uint64_t> generation{0};
    return generation.fetch_add(1, std::memory_order_relaxed) + 1;
}

double projectRenderSeconds(int64_t sample) {
    return TimeCoordinate::samplesToSeconds(sample, RenderCache::kSampleRate);
}

int channelOrFirst(int channel, size_t numChannels) noexcept
{
    return static_cast<size_t>(channel) < numChannels ? channel : 0;
}

const float* planarChannel(const std::vector<float>& audio, size_t frames, int channel) noexcept
{
    return audio.data() + channelOrFirst(channel, audio.size() / frames) * frames;
}

bool reserveRenderCacheBytes(size_t bytes) noexcept
{
    // This counter covers only canonical/prepared PCM.  Other caches use the
    // legacy aggregate counter but do not consume this budget.
    auto& current = RenderCache::renderCacheCurrentBytes();
    const size_t limit = RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire);
    size_t observed = current.load(std::memory_order_relaxed);
    for (;;) {
        if (bytes > limit || observed > limit - bytes)
            return false;
        if (current.compare_exchange_weak(observed, observed + bytes,
                                          std::memory_order_acq_rel,
                                          std::memory_order_relaxed))
            return true;
    }
}

void releaseRenderCacheBytes(size_t bytes) noexcept
{
    RenderCache::renderCacheCurrentBytes().fetch_sub(bytes, std::memory_order_acq_rel);
}

std::shared_ptr<const std::vector<float>> makeTrackedPcm(
    std::vector<float>&& audio, size_t preReservedBytes = 0)
{
    if (audio.empty()) {
        if (preReservedBytes > 0)
            releaseRenderCacheBytes(preReservedBytes);
        return {};
    }

    // The allocation owner, rather than each snapshot, owns the accounting.
    // Canonical/prepared aliases therefore consume the budget only once, while
    // retired snapshots keep the allocation charged until their last reference.
    const size_t requestedBytes = audio.capacity() * sizeof(float);
    size_t reservedBytes = preReservedBytes;
    if (reservedBytes == 0) {
        if (!reserveRenderCacheBytes(requestedBytes))
            return {};
        reservedBytes = requestedBytes;
    } else if (requestedBytes > reservedBytes) {
        const size_t extraBytes = requestedBytes - reservedBytes;
        if (!reserveRenderCacheBytes(extraBytes)) {
            releaseRenderCacheBytes(reservedBytes);
            return {};
        }
        reservedBytes += extraBytes;
    } else if (requestedBytes < reservedBytes) {
        releaseRenderCacheBytes(reservedBytes - requestedBytes);
        reservedBytes = requestedBytes;
    }

    std::vector<float>* raw = nullptr;
    try {
        raw = new std::vector<float>(std::move(audio));
    } catch (...) {
        releaseRenderCacheBytes(reservedBytes);
        throw;
    }

    // shared_ptr invokes its deleter if allocating the control block fails.
    return std::shared_ptr<const std::vector<float>>(
        raw, [reservedBytes](const std::vector<float>* value) {
            delete value;
            releaseRenderCacheBytes(reservedBytes);
        });
}

// 升序遍历 canonical chunk 与 target support 求交：cursor 是单调游标，
// 停在不早于 support.begin 的首个候选；每次调用只走真实相交的 chunk。
template <typename Iterator, typename Visitor>
void forEachChunkIntersectingSupport(Iterator& cursor, Iterator end,
                                     int64_t firstCanonicalSample,
                                     const PlaybackSampleGeometry::SampleSpan& support,
                                     Visitor&& visit)
{
    while (cursor != end
           && firstCanonicalSample + cursor->endSampleExclusive
                  + RenderCache::kBoundaryCrossfadeHalfWindowSamples <= support.begin)
        ++cursor;
    for (auto it = cursor; it != end; ++it) {
        if (firstCanonicalSample + it->startSample
                - RenderCache::kBoundaryCrossfadeHalfWindowSamples >= support.end)
            break;
        if (firstCanonicalSample + it->endSampleExclusive + it->padTrail <= support.begin
            || firstCanonicalSample + it->startSample - it->padLead >= support.end)
            continue;
        visit(*it);
    }
}

template <typename Iterator>
Iterator firstChunkIntersectingSupport(Iterator begin, Iterator end, int64_t firstCanonicalSample,
                                       const PlaybackSampleGeometry::SampleSpan& support)
{
    const int64_t searchBegin = support.begin - RenderCache::kBoundaryCrossfadeHalfWindowSamples;
    return std::lower_bound(begin, end, searchBegin,
        [firstCanonicalSample](const auto& chunk, int64_t globalBegin) {
            return firstCanonicalSample + chunk.endSampleExclusive <= globalBegin;
        });
}

} // namespace

template <typename Visitor>
void RenderCache::forEachPreparedEditDependency(const PublishedRenderSnapshot& canonicalSnapshot,
                                                const PreparedSourceKey& source,
                                                const PlaybackSampleGeometry::SampleSpan& support,
                                                Visitor&& visitor) const
{
    auto cursor = firstChunkIntersectingSupport(
        canonicalSnapshot.chunks.begin(), canonicalSnapshot.chunks.end(),
        source.firstCanonicalSample, support);
    forEachChunkIntersectingSupport(cursor, canonicalSnapshot.chunks.end(),
                                    source.firstCanonicalSample, support,
        [&](const PublishedChunk& edit) {
            if (!edit.audio || edit.audio->empty())
                return;
            visitor(PreparedEditDependency{edit.audio, edit.startSample,
                                           edit.endSampleExclusive, edit.padLead,
                                           edit.padTrail, edit.audioRevision});
        });
}

std::atomic<size_t>& RenderCache::renderCachePcmLimitBytes() {
    static std::atomic<size_t> value{kDefaultRenderCachePcmLimitBytes};
    return value;
}

std::atomic<size_t>& RenderCache::globalCacheCurrentBytes() {
    static std::atomic<size_t> value{0};
    return value;
}

std::atomic<size_t>& RenderCache::renderCacheCurrentBytes() {
    static std::atomic<size_t> value{0};
    return value;
}

RenderCache::RenderCache() {
    publishedSnapshot_.publish(std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
        std::make_shared<PublishedRenderSnapshot>(), {}, {}, true}));
}

RenderCache::~RenderCache() = default;

bool RenderCache::markFailureNotificationForContentRevision(uint64_t contentRevision)
{
    const juce::SpinLock::ScopedLockType guard(lock_);
    if (hasNotifiedFailureContentRevision_
        && notifiedFailureContentRevision_ >= contentRevision)
        return false;
    notifiedFailureContentRevision_ = contentRevision;
    hasNotifiedFailureContentRevision_ = true;
    return true;
}

RenderCache::SnapshotOwner RenderCache::playbackOwner() {
    const std::lock_guard<std::mutex> guard(snapshotTransactionMutex_);
    publishedSnapshot_.collect();
    return publishedSnapshot_.latestOwner();
}

bool RenderCache::isPreparedRateReady(double targetSr) const noexcept
{
    const auto playback = publishedSnapshot_.read();
    if (!playback) return false;
    const auto it = playback->prepared.find(targetSr);
    return it != playback->prepared.end() && it->second.ready;
}

RenderCache::CanonicalOwner RenderCache::buildCanonicalSnapshotFor(const Chunk* projected) const {
    auto snapshot = std::make_shared<PublishedRenderSnapshot>();
    snapshot->chunks.reserve(chunks_.size());
    for (const auto& [key, chunk] : chunks_) {
        const Chunk& candidate = projected->startSample == key ? *projected : chunk;
        if (candidate.publishedRevision == 0 || candidate.audio == nullptr
            || candidate.audio->empty())
            continue;
        PublishedChunk pc;
        pc.startSample = candidate.startSample;
        pc.endSampleExclusive = candidate.endSampleExclusive;
        pc.padLead = candidate.padLead;
        pc.padTrail = candidate.padTrail;
        pc.audio = candidate.audio;
        pc.audioRevision = candidate.audioRevision;
        snapshot->chunks.push_back(pc);
    }
    // 结算时所有 chunk 共享同一个整内容版本；快照版本取正在结算的 chunk 所携带的请求版本。
    snapshot->contentRevision = projected->lastRequestedContentRevision;
    return snapshot;
}

bool RenderCache::PreparedSourceKey::operator==(const PreparedSourceKey& other) const noexcept
{
    return canonicalBuffer == other.canonicalBuffer
        && firstCanonicalSample == other.firstCanonicalSample
        && nativeSource == other.nativeSource;
}

bool RenderCache::PreparedEditDependency::operator==(const PreparedEditDependency& other) const noexcept
{
    return audio == other.audio
        && startSample == other.startSample
        && endSampleExclusive == other.endSampleExclusive
        && padLead == other.padLead
        && padTrail == other.padTrail
        && audioRevision == other.audioRevision;
}

bool RenderCache::PreparedDependencies::operator==(const PreparedDependencies& other) const noexcept
{
    return source == other.source && edits == other.edits;
}

void RenderCache::setCanonicalSource(
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer,
    int64_t firstCanonicalSample,
    NativePcmSource nativeSource,
    bool prepareOutput)
{
    const PreparedSourceKey source{std::move(canonicalBuffer), firstCanonicalSample,
                                   std::move(nativeSource)};
    for (;;) {
        const auto base = playbackOwner();
        bool allReady = true;
        for (const auto& [rate, view] : base->prepared) {
            juce::ignoreUnused(rate);
            allReady = allReady && view.ready;
        }
        if (base->source == source && base->prepareOutput == prepareOutput && allReady)
            return;
        // Rebuild every existing rate view from the new source. A failed view
        // keeps its previous audible prepared snapshot and is marked not ready
        // so same-rate preparation retries the build.
        std::map<double, PreparedRateView> views;
        for (const auto& [rate, view] : base->prepared) {
            auto prepared = buildPrepared(base->canonical, view.prepared, source, rate, prepareOutput);
            if (prepared)
                views.emplace(rate, PreparedRateView{std::move(prepared), true});
            else
                views.emplace(rate, PreparedRateView{view.prepared, false});
        }
        auto next = std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
            base->canonical, std::move(views), source, prepareOutput});
        const std::lock_guard<std::mutex> guard(snapshotTransactionMutex_);
        if (publishedSnapshot_.latestOwner() != base)
            continue;
        publishedSnapshot_.publish(std::move(next));
        return;
    }
}

// Fetches canonical-rate PCM for a global canonical range that lies outside the
// cropped canonical storage by resampling the retained native source. Only the
// actual native source boundaries zero-extend; the canonical crop boundary
// itself is filled with real PCM.
bool RenderCache::appendCanonicalContextFromNative(std::vector<float>& context,
                                                   const NativePcmSource& nativeSource,
                                                   int64_t globalBegin,
                                                   int64_t globalEnd,
                                                    int channel)
{
    const auto* nativeBuffer = nativeSource.buffer.get();
    if (nativeBuffer == nullptr
        || !(nativeSource.sampleRate > 0.0)
        || nativeBuffer->getNumChannels() <= 0
        || nativeBuffer->getNumSamples() <= 0) {
        AppLogger::error("RenderCache: missing or invalid native PCM for prepared SRC halo");
        return false;
    }

    const int64_t outputLength = globalEnd - globalBegin;
    if (outputLength > static_cast<int64_t>(std::numeric_limits<int>::max())) {
        AppLogger::error("RenderCache: prepared SRC halo exceeds the resampler range");
        return false;
    }

    const auto halo = preparedResampler_.resampleRange(
        nativeBuffer->getReadPointer(channelOrFirst(channel, nativeBuffer->getNumChannels())), nativeBuffer->getNumSamples(),
        nativeSource.sampleRate, kSampleRate,
        nativeSource.firstSourceSample, globalBegin, static_cast<int>(outputLength));
    context.insert(context.end(), halo.begin(), halo.end());
    return true;
}

#if defined(OPENTUNE_RENDER_COMMIT_TEST_HOOKS)
void recordRenderCommitSrcHook() noexcept;
void recordRenderCommitCandidatePcmHook(const float* pcm) noexcept;
#endif

// Builds one continuous canonical input context for the exact filter support of
// a target chunk: canonical PCM base, native halo across canonical crop
// boundaries, then every intersecting published edited chunk overlaid.
std::vector<float> RenderCache::resampleCanonicalRange(
    const PublishedRenderSnapshot& canonicalSnapshot,
    const PreparedSourceKey& source,
    const PlaybackSampleGeometry::SampleSpan& support,
    int64_t targetBegin,
    int outputLength,
    double targetSampleRate,
    int channel)
{
    const auto* canonicalBuffer = source.canonicalBuffer.get();
    const int64_t canonicalSamples = canonicalBuffer != nullptr ? canonicalBuffer->getNumSamples() : 0;
    const int64_t canonicalGlobalEnd = source.firstCanonicalSample + canonicalSamples;
    const int64_t copyBegin = std::max(support.begin, source.firstCanonicalSample);
    const int64_t copyEnd = std::min(support.end, canonicalGlobalEnd);

    const auto inputLength = static_cast<size_t>(support.end - support.begin);
    std::vector<float> context;
    context.reserve(inputLength);
    if (support.begin < source.firstCanonicalSample
        && !appendCanonicalContextFromNative(context, source.nativeSource, support.begin,
            std::min(support.end, source.firstCanonicalSample), channel))
        return {};

    if (copyEnd > copyBegin) {
        if (canonicalBuffer->getNumChannels() <= 0) {
            AppLogger::error("RenderCache: canonical PCM has no channels for prepared SRC");
            return {};
        }
        const auto* canonical = canonicalBuffer->getReadPointer(channelOrFirst(channel, canonicalBuffer->getNumChannels()));
        context.insert(context.end(), canonical + (copyBegin - source.firstCanonicalSample),
                       canonical + (copyEnd - source.firstCanonicalSample));
    }

    if (support.end > canonicalGlobalEnd
        && !appendCanonicalContextFromNative(context, source.nativeSource,
            std::max(support.begin, canonicalGlobalEnd), support.end, channel))
        return {};

    jassertquiet(context.size() == inputLength);

    // 与 read-time overlay 完全一致的确定性边界 mixing：
    // 每位置累加 Σw·a 与 Σw，Σw >= 1 时归一化，Σw < 1 时以 1 - Σw 补 dry。
    // 重采样输入因而与 44.1kHz canonical 输出完全连续一致；非 44.1kHz prepared
    // chunk 自身 pad 置 0，不在 overlayPreparedAudio 中重复淡化。
    std::vector<float> mixedSum(inputLength, 0.0f);
    std::vector<float> weightSum(inputLength, 0.0f);
    for (const auto& edit : canonicalSnapshot.chunks) {
        if (!edit.audio || edit.audio->empty())
            continue;
        const int64_t editGlobalBegin = source.firstCanonicalSample + edit.startSample;
        const int64_t editGlobalEnd = source.firstCanonicalSample + edit.endSampleExclusive;
        const int64_t editExtBegin = editGlobalBegin - edit.padLead;
        const int64_t editExtEnd = editGlobalEnd + edit.padTrail;
        const int64_t overlapBegin = std::max(editExtBegin, support.begin);
        const int64_t overlapEnd = std::min(editExtEnd, support.end);
        if (overlapEnd <= overlapBegin)
            continue;
        const auto sourceFrames = static_cast<size_t>(editExtEnd - editExtBegin);
        if (edit.audio->size() % sourceFrames != 0)
            continue;
        const float* srcChannel = planarChannel(*edit.audio, sourceFrames, channel);
        for (int64_t pos = overlapBegin; pos < overlapEnd; ++pos)
        {
            // chunk 位置以内容局部坐标表示：减去 source.firstCanonicalSample 偏移
            const int64_t localPos = pos - source.firstCanonicalSample;
            const float w = chunkBoundaryWeight(edit, localPos, kBoundaryCrossfadeHalfWindowSamples);
            if (w <= 0.0f)
                continue;
            const size_t dstIdx = static_cast<size_t>(pos - support.begin);
            mixedSum[dstIdx] += w * srcChannel[pos - editExtBegin];
            weightSum[dstIdx] += w;
        }
    }
    for (size_t i = 0; i < inputLength; ++i)
    {
        // 與 overlayCanonicalAudio 完全一致的凸組合歸一化：Σw >= 1 時除以 Σw，
        // Σw < 1 時保留原權重並以 1 - Σw 補底層。重採樣輸出已包含完整邊界混合，
        // 非 44.1kHz prepared chunk 以 pad=0 發布，避免重複淡化與接縫振鈴。
        const float w = weightSum[i];
        if (w >= 1.0f - 1.0e-6f)
            context[i] = mixedSum[i] / w;
        else
            context[i] = context[i] * (1.0f - w) + mixedSum[i];
    }

#if defined(OPENTUNE_RENDER_COMMIT_TEST_HOOKS)
    recordRenderCommitSrcHook();
#endif
    return preparedResampler_.resampleRange(
        context.data(), context.size(), kSampleRate, targetSampleRate,
        support.begin, targetBegin, outputLength);
}

RenderCache::PreparedOwner RenderCache::buildPrepared(
    const CanonicalOwner& canonicalSnapshot, const PreparedOwner& oldPrepared,
    const PreparedSourceKey& source, double targetSr, bool prepareOutput)
{
    auto preparedSnapshot = std::make_shared<PublishedPreparedSnapshot>();
    if (prepareOutput) {
        // Only a non-alias build can use the resampler. No cache writer lock here.
        const bool aliasCanonical = targetSr == kSampleRate;
        std::unique_lock<std::mutex> buildGuard(preparedBuildMutex_, std::defer_lock);
        std::map<std::pair<int64_t, int64_t>, const PublishedPreparedChunk*> previous;
        if (targetSr > 0.0 && !aliasCanonical && !canonicalSnapshot->chunks.empty()) {
            buildGuard.lock();
            if (oldPrepared != nullptr) {
                for (const auto& chunk : oldPrepared->chunks)
                    previous.emplace(std::make_pair(chunk.startSample, chunk.endSampleExclusive), &chunk);
            }
        }

        if (targetSr > 0.0 && !canonicalSnapshot->chunks.empty()) {
            const int64_t canonicalEnd = source.firstCanonicalSample
                + (source.canonicalBuffer != nullptr ? source.canonicalBuffer->getNumSamples() : 0);
            preparedSnapshot->chunks.reserve(canonicalSnapshot->chunks.size());

            for (const auto& chunk : canonicalSnapshot->chunks) {
                if (!chunk.audio || chunk.audio->empty()) continue;

                // Canonical chunk indices stay content-local; the global canonical
                // origin maps them onto the playback grid with one fixed phase.
                const int64_t globalBegin = source.firstCanonicalSample + chunk.startSample;
                const int64_t globalEnd = source.firstCanonicalSample + chunk.endSampleExclusive;
                const int64_t globalExtBegin = globalBegin - chunk.padLead;
                const int64_t globalExtEnd = globalEnd + chunk.padTrail;

                PublishedPreparedChunk pc;
                if (aliasCanonical) {
                    pc.startSample = globalBegin;
                    pc.endSampleExclusive = globalEnd;
                    pc.padLead = chunk.padLead;
                    pc.padTrail = chunk.padTrail;
                } else {
                    // resampleCanonicalRange 已在 canonical 域完成相鄰 chunk 與 dry 的
                    // 凸組合混合；prepared chunk 直接覆蓋投影後的延展區間且 pad=0，
                    // 避免 overlayPreparedAudio 重複淡化，同時保留單側 fade-out 尾巴。
                    pc.startSample = PlaybackSampleGeometry::projectRenderBoundary(globalExtBegin, kSampleRate, targetSr);
                    pc.endSampleExclusive = PlaybackSampleGeometry::projectRenderBoundary(globalExtEnd, kSampleRate, targetSr);
                    pc.padLead = 0;
                    pc.padTrail = 0;
                }
                if (pc.endSampleExclusive <= pc.startSample)
                    continue;

                const int64_t extStart = pc.startSample - pc.padLead;
                const int64_t extEnd = pc.endSampleExclusive + pc.padTrail;
                const int64_t outputLength64 = extEnd - extStart;
                if (outputLength64 > static_cast<int64_t>(std::numeric_limits<int>::max()))
                    continue;
                const int outputLength = static_cast<int>(outputLength64);

                auto prevIt = previous.find(std::make_pair(pc.startSample, pc.endSampleExclusive));
                const bool sameChunkBounds = prevIt != previous.end()
                    && prevIt->second->padLead == pc.padLead
                    && prevIt->second->padTrail == pc.padTrail;
                const auto support = aliasCanonical
                    ? PlaybackSampleGeometry::SampleSpan{globalExtBegin, globalExtEnd}
                    : (sameChunkBounds && !prevIt->second->support.empty()
                        ? prevIt->second->support
                        : preparedResampler_.requiredInputRange(
                            kSampleRate, targetSr, extStart, extEnd));
                if (support.empty())
                    continue;

                PreparedDependencies dependencies;
                dependencies.source = source;
                size_t numChannels = 1;
                int64_t coveredUntil = support.begin;
                const auto includeDryChannels = [&](int64_t begin, int64_t end) {
                    if (end <= begin)
                        return;
                    if (source.canonicalBuffer != nullptr && begin < canonicalEnd && end > source.firstCanonicalSample)
                        numChannels = std::max(numChannels, static_cast<size_t>(source.canonicalBuffer->getNumChannels()));
                    if (source.nativeSource.buffer != nullptr && (begin < source.firstCanonicalSample || end > canonicalEnd))
                        numChannels = std::max(numChannels, static_cast<size_t>(source.nativeSource.buffer->getNumChannels()));
                };
                forEachPreparedEditDependency(*canonicalSnapshot, source, support,
                    [&](const PreparedEditDependency& edit) {
                        const int64_t editExtBegin = source.firstCanonicalSample + edit.startSample - edit.padLead;
                        const int64_t editExtEnd = source.firstCanonicalSample + edit.endSampleExclusive + edit.padTrail;
                        includeDryChannels(coveredUntil, editExtBegin);
                        coveredUntil = std::max(coveredUntil, editExtEnd);
                        const auto editFrames = static_cast<size_t>(editExtEnd - editExtBegin);
                        if (editFrames > 0)
                            numChannels = std::max(numChannels, edit.audio->size() / editFrames);
                        dependencies.edits.push_back(edit);
                    });
                includeDryChannels(coveredUntil, support.end);
                pc.support = support;

                if (aliasCanonical) {
                    pc.audio = chunk.audio;
                    pc.dependencies = std::move(dependencies);
                    preparedSnapshot->chunks.push_back(std::move(pc));
                    continue;
                }

                // Reuse only when every value dependency of this target chunk is
                // unchanged: canonical input identity/origin, native halo
                // identity, and each intersecting edited chunk's PCM/range/version.
                if (sameChunkBounds && prevIt->second->audio
                    && prevIt->second->dependencies == dependencies)
                {
                    pc.audio = prevIt->second->audio;
                    pc.dependencies = std::move(dependencies);
                    preparedSnapshot->chunks.push_back(std::move(pc));
                    continue;
                }

                const size_t channelBytes = static_cast<size_t>(outputLength) * sizeof(float);
                if (numChannels > std::numeric_limits<size_t>::max() / channelBytes)
                    return {};
                const size_t reservedBytes = numChannels * channelBytes;
                if (!reserveRenderCacheBytes(reservedBytes))
                    return {};

                std::vector<float> resampled;
                try {
                    resampled.reserve(numChannels * static_cast<size_t>(outputLength));
                    for (size_t channel = 0; channel < numChannels; ++channel) {
                        auto plane = resampleCanonicalRange(*canonicalSnapshot, source, support,
                            extStart, outputLength, targetSr, static_cast<int>(channel));
                        if (plane.size() != static_cast<size_t>(outputLength)) {
                            releaseRenderCacheBytes(reservedBytes);
                            return {};
                        }
                        resampled.insert(resampled.end(), plane.begin(), plane.end());
                    }
                } catch (...) {
                    releaseRenderCacheBytes(reservedBytes);
                    throw;
                }

                pc.audio = makeTrackedPcm(std::move(resampled), reservedBytes);
                if (!pc.audio)
                    return {};
                pc.dependencies = std::move(dependencies);

                preparedSnapshot->chunks.push_back(std::move(pc));
            }
        }
        if (!aliasCanonical && preparedSnapshot->chunks.size() > 1) {
            std::sort(preparedSnapshot->chunks.begin(), preparedSnapshot->chunks.end(),
                [](const PublishedPreparedChunk& a, const PublishedPreparedChunk& b) {
                    return a.startSample < b.startSample;
                });
        }
    }
    // 视图级唯一写点：该视图全部 chunk 共享同一冻结整内容版本。
    preparedSnapshot->frozenRevision = canonicalSnapshot->contentRevision;
    return preparedSnapshot;
}

bool RenderCache::prepareForPlaybackSampleRate(double targetSr) {
    if (!(targetSr > 0.0)) return false;
    for (;;) {
        const auto base = playbackOwner();
        const auto it = base->prepared.find(targetSr);
        if (it != base->prepared.end() && it->second.ready)
            return true;
        const PreparedOwner oldPrepared = it != base->prepared.end() ? it->second.prepared : PreparedOwner{};
        auto prepared = buildPrepared(base->canonical, oldPrepared, base->source, targetSr,
                                      base->prepareOutput);
        if (!prepared)
            return false;
        auto views = base->prepared;
        views.insert_or_assign(targetSr, PreparedRateView{std::move(prepared), true});
        auto candidate = std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
            base->canonical, std::move(views), base->source, base->prepareOutput});
        const std::lock_guard<std::mutex> guard(snapshotTransactionMutex_);
        if (publishedSnapshot_.latestOwner() != base)
            continue;
        publishedSnapshot_.publish(std::move(candidate));
        return true;
    }
}

bool RenderCache::preparedChunkStillValid(const PlaybackSnapshot& playback,
                                          const PreparedRateView& view,
                                          const PublishedPreparedChunk& chunk,
                                          uint64_t expectedContentRevision) const noexcept
{
    if (chunk.audio == nullptr || chunk.audio->empty() || chunk.support.empty())
        return false;
    const auto* canonical = playback.canonical.get();
    if (canonical == nullptr)
        return false;

    const auto& deps = chunk.dependencies;
    bool keyMatches = deps.source == playback.source;
    if (keyMatches)
    {
        size_t index = 0;
        forEachPreparedEditDependency(*canonical, playback.source, chunk.support,
            [&](const PreparedEditDependency& edit) {
                if (!keyMatches)
                    return;
                if (index >= deps.edits.size() || !(deps.edits[index] == edit))
                {
                    keyMatches = false;
                    return;
                }
                ++index;
            });
        keyMatches = keyMatches && index == deps.edits.size();
    }
    if (keyMatches)
        return true;
    // 未就绪视图保留的是冻结旧版本：只允许持有该旧版本的请求按版本读取；
    // 同版本失败重试（expected == current）不得放行旧 prepared。
    return !view.ready
        && view.prepared->frozenRevision == expectedContentRevision
        && expectedContentRevision < canonical->contentRevision;
}

// ============================================================================
// overlayPreparedAudio — 音频线程直接从 prepared snapshot replace（非叠加）
// 快照身份匹配直接有效；否则按实际依赖键校验。
// ============================================================================

void RenderCache::overlayPreparedAudio(juce::AudioBuffer<float>& destination,
                                       int destStartSample,
                                       int numSamples,
                                       int64_t readStartSample,
                                       double targetSampleRate,
                                       uint64_t expectedContentRevision) const {
    if (targetSampleRate <= 0.0 || numSamples <= 0) return;

    const int destinationChannels = destination.getNumChannels();
    const int destinationSamples = destination.getNumSamples();
    if (destinationChannels <= 0 || destinationSamples <= 0) return;
    if (destStartSample < 0 || destStartSample >= destinationSamples) return;

    const int writableSamples = std::min(numSamples, destinationSamples - destStartSample);
    if (writableSamples <= 0) return;

    const auto playback = publishedSnapshot_.read();
    const auto rateIt = playback->prepared.find(targetSampleRate);
    if (rateIt == playback->prepared.end() || rateIt->second.prepared == nullptr) return;
    const auto* snap = rateIt->second.prepared.get();
    if (snap->chunks.empty()) return;

    const int64_t requestStart = readStartSample;

    // 边界 crossfade 半窗按目标采样率缩放，与 canonical 域保持相同时长
    const int64_t halfWindow = std::max<int64_t>(1,
        (RenderCache::kBoundaryCrossfadeHalfWindowSamples * static_cast<int64_t>(targetSampleRate) + RenderCache::kSampleRate / 2)
            / RenderCache::kSampleRate);

    mixChunksIntoDestination(snap->chunks,
        [&](const PublishedPreparedChunk& chunk) {
            return preparedChunkStillValid(*playback, rateIt->second, chunk, expectedContentRevision);
        },
        destination, destStartSample, writableSamples, requestStart, halfWindow);
}

// ============================================================================
// overlayCanonicalAudio — 非实时 canonical replace（仅供 Stage2/export）
// ============================================================================

void RenderCache::overlayCanonicalAudio(juce::AudioBuffer<float>& destination,
                                         int destStartSample,
                                         int numSamples,
                                         int64_t readStartSample) const {
    if (numSamples <= 0) return;

    const int destinationChannels = destination.getNumChannels();
    const int destinationSamples = destination.getNumSamples();
    if (destinationChannels <= 0 || destinationSamples <= 0) return;
    if (destStartSample < 0 || destStartSample >= destinationSamples) return;

    const int writableSamples = std::min(numSamples, destinationSamples - destStartSample);
    if (writableSamples <= 0) return;

    const auto playback = publishedSnapshot_.read();
    const auto* canonicalSnap = playback->canonical.get();
    if (canonicalSnap->chunks.empty()) return;

    const int64_t requestStart = readStartSample;

    mixChunksIntoDestination(canonicalSnap->chunks,
        [](const PublishedChunk&) { return true; },
        destination, destStartSample, writableSamples, requestStart,
        RenderCache::kBoundaryCrossfadeHalfWindowSamples);
}

void RenderCache::clear() {
    std::map<int64_t, Chunk> chunksToRelease;
    const std::lock_guard<std::mutex> writer(snapshotTransactionMutex_);
    const auto& base = publishedSnapshot_.latestOwner();
    // 保留已准备的 rate 集合，各 rate 视图清空为空的 ready 快照；
    // 后续结算仍按这些 rate 重建 prepared。
    std::map<double, PreparedRateView> emptyViews;
    for (const auto& [rate, view] : base->prepared) {
        juce::ignoreUnused(view);
        // 空视图无 chunk，preparedChunkStillValid 不会读取其 frozenRevision（保持默认 0）。
        auto emptyPrepared = std::make_shared<PublishedPreparedSnapshot>();
        emptyViews.emplace(rate, PreparedRateView{std::move(emptyPrepared), true});
    }
    auto empty = std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
        std::make_shared<PublishedRenderSnapshot>(), std::move(emptyViews), base->source,
        base->prepareOutput});
    publishedSnapshot_.ensureFreeSlots(1);
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        chunksToRelease.swap(chunks_);
        publishedSnapshot_.publishNoReclaim(std::move(empty));
    }
    publishedSnapshot_.collect();
}

bool RenderCache::collectPlaybackSnapshots(bool waitForPrepared)
{
    std::unique_lock<std::mutex> writer(snapshotTransactionMutex_, std::defer_lock);
    if (waitForPrepared)
        writer.lock();
    else if (!writer.try_lock())
        return true;
    return !publishedSnapshot_.collect();
}

// ---------------------------------------------------------------------------
// 调度状态管理实现
// ---------------------------------------------------------------------------

RenderCache::ReconcileResult RenderCache::reconcileFullPlanAndRequest(
    const std::vector<PlannedChunk>& fullPlan,
    const std::vector<PlaybackSampleGeometry::SampleSpan>& requestRanges,
    uint64_t contentRevision)
{
    jassert(!fullPlan.empty());
    jassert(!requestRanges.empty());
    jassert(contentRevision != 0);

    ReconcileResult result;
    bool geometryChanged = false;
    std::size_t pendingChunkCount = 0;
    std::map<int64_t, Chunk> oldChunksToRelease;
    std::vector<std::shared_ptr<const std::vector<float>>> audioReleases;

    {
        std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
        const juce::SpinLock::ScopedLockType guard(lock_);

        std::map<int64_t, Chunk> newChunks;
        oldChunksToRelease = std::move(chunks_);

        auto oldIt = oldChunksToRelease.begin();

        for (std::size_t i = 0; i < fullPlan.size(); ++i)
        {
            const PlannedChunk& planned = fullPlan[i];
            jassert(planned.endSampleExclusive > planned.startSample);
            if (i > 0)
                jassert(planned.startSample >= fullPlan[i - 1].endSampleExclusive);

            const int64_t startSample = planned.startSample;
            const int64_t endSampleExclusive = planned.endSampleExclusive;

            while (oldIt != oldChunksToRelease.end() && oldIt->first < startSample)
            {
                geometryChanged = true;
                ++oldIt;
            }

            Chunk newChunk;
            newChunk.startSample = planned.startSample;
            newChunk.endSampleExclusive = endSampleExclusive;

            const bool sameSpan = oldIt != oldChunksToRelease.end()
                && oldIt->first == startSample
                && oldIt->second.endSampleExclusive == endSampleExclusive;

            const PlaybackSampleGeometry::SampleSpan plannedSpan{startSample, endSampleExclusive};
            const bool intersectsRequest = std::any_of(
                requestRanges.begin(), requestRanges.end(), [&plannedSpan](const auto& requestRange) {
                    return !PlaybackSampleGeometry::intersect(plannedSpan, requestRange).empty();
                });

            if (sameSpan)
            {
                newChunk = oldIt->second;
                ++oldIt;

                const bool alreadySettled = (newChunk.status == Chunk::Status::Idle
                        && newChunk.publishedRevision > 0
                        && newChunk.publishedRevision == newChunk.desiredRevision)
                    || newChunk.status == Chunk::Status::Blank;

                // A local edit advances the content identity for the whole
                // published snapshot. Unaffected chunks remain valid audio,
                // including chunks that are still pending/running, because
                // their edit range is disjoint. Keep their eventual publish
                // label aligned with the snapshot carried by the queued job.
                if (!intersectsRequest)
                    newChunk.lastRequestedContentRevision = contentRevision;

                if (intersectsRequest)
                {
                    const bool contentUnchanged = contentRevision == newChunk.lastRequestedContentRevision;

                    // Same geometry + same contentRevision → no-op for
                    // Pending, Running, Blank, and successful Idle.
                    // Only Failed allows explicit same-version retry.
                    if (contentUnchanged && alreadySettled)
                    {
                        // no-op
                    }
                    else if (contentUnchanged && newChunk.status == Chunk::Status::Pending)
                    {
                        // Already queued for same revision: no-op
                    }
                    else if (contentUnchanged && newChunk.status == Chunk::Status::Running)
                    {
                        // Already executing for same revision: no-op
                    }
                    else if (contentUnchanged && newChunk.status == Chunk::Status::Failed)
                    {
                        // Same revision retry: re-queue
                        newChunk.desiredRevision = nextTargetRevision_++;
                        newChunk.status = Chunk::Status::Pending;
                        newChunk.runningRevision = 0;
                        newChunk.publishedRevision = 0;
                        audioReleases.push_back(std::move(newChunk.audio));
                        result.stateChanged = true;
                    }
                    else
                    {
                        newChunk.desiredRevision = nextTargetRevision_++;
                        newChunk.lastRequestedContentRevision = contentRevision;
                        newChunk.audioRevision = ++audioRevisionCounter_;
                        if (newChunk.status != Chunk::Status::Pending)
                        {
                            newChunk.status = Chunk::Status::Pending;
                            newChunk.runningRevision = 0;
                        }
                        result.stateChanged = true;
                    }
                }
            }
            else
            {
                geometryChanged = true;

                if (oldIt != oldChunksToRelease.end() && oldIt->first == startSample)
                    ++oldIt;

                newChunk.desiredRevision = nextTargetRevision_++;
                newChunk.status = Chunk::Status::Pending;
                newChunk.runningRevision = 0;
                newChunk.publishedRevision = 0;
                newChunk.audio = nullptr;
                newChunk.lastRequestedContentRevision = contentRevision;
                newChunk.audioRevision = ++audioRevisionCounter_;
                result.stateChanged = true;
            }

            if (newChunk.status == Chunk::Status::Pending)
                ++pendingChunkCount;
            newChunks.emplace(startSample, std::move(newChunk));
        }

        geometryChanged |= oldIt != oldChunksToRelease.end();
        result.stateChanged |= geometryChanged;
        chunks_ = std::move(newChunks);
        if (result.stateChanged)
            renderGeneration_ = nextRenderGeneration();
        // Do NOT publish or rebuild on geometry change: the old snapshot (or empty
        // initial) stays visible to the audio thread until all chunks are settled.
        // prepareChunkCompletion gates the canonical publish on isCanonicalSettled.
    }

    AppLogger::log("RenderCache::reconcileFullPlanAndRequest"
        " fullPlan=" + juce::String(static_cast<juce::int64>(fullPlan.size()))
        + " requestRangeCount=" + juce::String(static_cast<juce::int64>(requestRanges.size()))
        + " pendingChunks=" + juce::String(static_cast<juce::int64>(pendingChunkCount))
        + " stateChanged=" + juce::String(result.stateChanged ? 1 : 0)
        + " geometryChanged=" + juce::String(geometryChanged ? 1 : 0));

    return result;
}

bool RenderCache::claimPendingJob(const RenderCache::PendingJob& expectedJob) {
    bool claimed = false;
    {
        std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
        const juce::SpinLock::ScopedLockType guard(lock_);
        auto it = chunks_.find(expectedJob.startSample);
        if (it == chunks_.end()) {
            return false;
        }

        auto& chunk = it->second;
        if (chunk.startSample != expectedJob.startSample
            || chunk.endSampleExclusive != expectedJob.endSampleExclusive
            || chunk.desiredRevision != expectedJob.targetRevision
            || chunk.status != Chunk::Status::Pending) {
            return false;
        }

        chunk.status = Chunk::Status::Running;
        chunk.runningRevision = chunk.desiredRevision;
        claimed = true;
    }

    AppLogger::log("RenderCache::claimPendingJob start=" + juce::String(projectRenderSeconds(expectedJob.startSample), 3)
        + " startSample=" + juce::String(expectedJob.startSample)
        + " endSampleExclusive=" + juce::String(expectedJob.endSampleExclusive)
        + " revision=" + juce::String(static_cast<juce::int64>(expectedJob.targetRevision)));

    return claimed;
}

std::vector<RenderCache::PendingJob> RenderCache::getPendingJobs() const
{
    const juce::SpinLock::ScopedLockType guard(lock_);
    std::vector<PendingJob> jobs;
    for (const auto& [startSample, chunk] : chunks_) {
        if (chunk.status == Chunk::Status::Pending)
            jobs.push_back({startSample, chunk.endSampleExclusive, chunk.desiredRevision});
    }
    return jobs;
}

ChunkCompletionTransaction RenderCache::prepareChunkCompletion(int64_t startSample,
                                                               int64_t endSampleExclusive,
                                                               uint64_t revision,
                                                               std::optional<std::vector<float>> audio,
                                                               int numChannels,
                                                               int64_t padLead,
                                                               int64_t padTrail) {
    ChunkCompletionTransaction tx;
    tx.cache_ = this;
    const int64_t clampedPadLead = (audio && padLead > 0)
        ? std::min(padLead, kBoundaryCrossfadeHalfWindowSamples) : 0;
    const int64_t clampedPadTrail = (audio && padTrail > 0)
        ? std::min(padTrail, kBoundaryCrossfadeHalfWindowSamples) : 0;
    if (audio) {
        const auto& samples = *audio;
        if (samples.empty() || revision == 0 || endSampleExclusive <= startSample) {
            jassert(!samples.empty() && revision != 0 && endSampleExclusive > startSample);
            AppLogger::log("RenderCache::completeChunkRenderWithAudio INVALID_INPUT"
                " startSample=" + juce::String(startSample)
                + " audioEmpty=" + juce::String(samples.empty() ? 1 : 0)
                + " revision=" + juce::String(static_cast<juce::int64>(revision)));
            tx.outcome_ = ChunkRenderResult::InvalidInput;
            return tx;
        }
        const int64_t expectedSamples = endSampleExclusive - startSample
            + clampedPadLead + clampedPadTrail;
        const bool validLayout = numChannels > 0
            && samples.size() % static_cast<size_t>(numChannels) == 0
            && samples.size() / static_cast<size_t>(numChannels) == static_cast<size_t>(expectedSamples);
        if (!validLayout) {
            jassert(validLayout);
            AppLogger::log("RenderCache::completeChunkRenderWithAudio SAMPLE_SPAN_MISMATCH"
                " expected=" + juce::String(expectedSamples)
                + " actual=" + juce::String(static_cast<int64_t>(samples.size())));
            tx.outcome_ = ChunkRenderResult::InvalidInput;
            return tx;
        }
    }

    // Every chunk writer owns snapshotTransactionMutex_. Blank uses the claimed span.
    const auto claim = [&]() -> const Chunk* {
        const auto it = chunks_.find(startSample);
        if (it == chunks_.end() || it->second.status != Chunk::Status::Running
            || it->second.runningRevision != revision || it->second.desiredRevision != revision
            || (audio && it->second.endSampleExclusive != endSampleExclusive))
            return nullptr;
        return &it->second;
    };
    tx.writeTransaction_ = std::unique_lock<std::mutex>(snapshotTransactionMutex_);
    publishedSnapshot_.collect();
    auto& projected = tx.projectedChunk_;
    {
        const auto* current = claim();
        if (!current) {
            tx.writeTransaction_.unlock();
            return tx;
        }
        projected = *current;
    }
    projected.audio = audio ? makeTrackedPcm(std::move(*audio)) : nullptr;
    if (audio && !projected.audio) {
        tx.writeTransaction_.unlock();
        tx.outcome_ = ChunkRenderResult::MemoryLimitExceeded;
        return tx;
    }
#if defined(OPENTUNE_RENDER_COMMIT_TEST_HOOKS)
    if (projected.audio)
        recordRenderCommitCandidatePcmHook(projected.audio->data());
#endif
    projected.publishedRevision = audio ? revision : 0;
    projected.status = audio ? Chunk::Status::Idle : Chunk::Status::Blank;
    projected.runningRevision = 0;
    projected.padLead = clampedPadLead;
    projected.padTrail = clampedPadTrail;

    while (isCanonicalSettledLocked_(&projected)) {
        const auto generation = renderGeneration_;
        auto canonical = buildCanonicalSnapshotFor(&projected);
        auto base = publishedSnapshot_.latestOwner();
        tx.writeTransaction_.unlock();
        // Rebuild every existing rate view independently: a failed rate keeps its
        // previous view and is marked not ready without blocking settlement or
        // any other rate.
        std::map<double, PreparedRateView> views;
        for (const auto& [rate, view] : base->prepared) {
            auto prepared = buildPrepared(canonical, view.prepared, base->source, rate,
                                          base->prepareOutput);
            if (prepared)
                views.emplace(rate, PreparedRateView{std::move(prepared), true});
            else
                views.emplace(rate, PreparedRateView{view.prepared, false});
        }
        tx.candidate_ = std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
            std::move(canonical), std::move(views), base->source, base->prepareOutput});
        canonical.reset();
        tx.writeTransaction_.lock();

        const auto* current = claim();
        if (!current) {
            tx.writeTransaction_.unlock();
            return tx;
        }
        if (generation == renderGeneration_ && base == publishedSnapshot_.latestOwner()
            && current->lastRequestedContentRevision == projected.lastRequestedContentRevision) {
            // The slot table is writer-only. The matching base is still owned
            // by the current slot; releasing this local reference cannot reclaim it.
            publishedSnapshot_.ensureFreeSlots(1);
            tx.settled_ = true;
            break;
        }

        // Discard obsolete owners without the writer lock, then re-check the
        // claim after that gap. A disjoint edit may only have changed its label.
        tx.writeTransaction_.unlock();
        tx.candidate_.reset();
        base.reset();
        tx.writeTransaction_.lock();
        current = claim();
        if (!current) {
            tx.writeTransaction_.unlock();
            return tx;
        }
        projected.lastRequestedContentRevision = current->lastRequestedContentRevision;
    }
    tx.commitReady_ = true;
    return tx;
}

bool ChunkCompletionTransaction::commit() noexcept
{
    if (!commitReady_ || !writeTransaction_.owns_lock())
        return false;

    // The writer lock has been held continuously since the final claim check.
    // Exchange PCM so that even the last old reference survives the domain lock.
    const juce::SpinLock::ScopedLockType guard(cache_->lock_);
    auto& chunk = cache_->chunks_.find(projectedChunk_.startSample)->second;
    chunk.audio.swap(projectedChunk_.audio);
    chunk.publishedRevision = projectedChunk_.publishedRevision;
    chunk.status = projectedChunk_.status;
    chunk.runningRevision = 0;
    chunk.padLead = projectedChunk_.padLead;
    chunk.padTrail = projectedChunk_.padTrail;
    if (settled_) {
        auto next = std::move(candidate_);
        candidate_ = cache_->publishedSnapshot_.latestOwner();
        cache_->publishedSnapshot_.publishNoReclaim(std::move(next));
    }
    commitReady_ = false;
    outcome_ = RenderCache::ChunkRenderResult::Published;
    return true;
}

RenderCache::ChunkRenderResult ChunkCompletionTransaction::finish()
{
    if (outcome_ != RenderCache::ChunkRenderResult::Published)
        return outcome_;

    // Only serialized writers may update the slot table. The transaction pins
    // the outgoing root through collection, then releases both owners unlocked.
    if (settled_)
        cache_->publishedSnapshot_.collect();
    writeTransaction_.unlock();
    candidate_.reset();
    projectedChunk_.audio.reset();
    const auto& chunk = projectedChunk_;
    if (chunk.status == RenderCache::Chunk::Status::Idle) {
        AppLogger::log("RenderCache::completeChunkRenderWithAudio "
            + juce::String(settled_ ? "PUBLISHED" : "SETTLED")
            + " start=" + juce::String(projectRenderSeconds(chunk.startSample), 3)
            + " revision=" + juce::String(static_cast<juce::int64>(chunk.desiredRevision)));
    } else {
        AppLogger::log("RenderCache::markChunkAsBlank start="
            + juce::String(projectRenderSeconds(chunk.startSample), 3)
            + " endSampleExclusive=" + juce::String(chunk.endSampleExclusive)
            + " revision=" + juce::String(static_cast<juce::int64>(chunk.desiredRevision)));
    }
    return outcome_;
}

bool RenderCache::completeChunkRenderFailure(int64_t startSample, uint64_t revision,
                                             FailureMatch match) {
    const double startSeconds = projectRenderSeconds(startSample);
    std::shared_ptr<const std::vector<float>> oldAudio;
    {
        std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
        publishedSnapshot_.collect();
        {
            const juce::SpinLock::ScopedLockType guard(lock_);
            auto it = chunks_.find(startSample);
            if (it == chunks_.end()) {
                AppLogger::log("RenderCache::completeChunkRenderFailure NOT_FOUND start=" + juce::String(startSeconds, 3));
                return false;
            }

            auto& chunk = it->second;

            const bool matched = match == FailureMatch::ClaimedChunk
                ? (chunk.status == RenderCache::Chunk::Status::Running && chunk.runningRevision == revision)
                : (chunk.status == Chunk::Status::Pending && chunk.desiredRevision == revision);
            if (!matched) {
                AppLogger::log("RenderCache::completeChunkRenderFailure STALE match="
                    + juce::String(match == FailureMatch::ClaimedChunk ? "claimed" : "rejected")
                    + " runningRevision=" + juce::String(static_cast<juce::int64>(chunk.runningRevision))
                    + " desired=" + juce::String(static_cast<juce::int64>(chunk.desiredRevision))
                    + " != completionRev=" + juce::String(static_cast<juce::int64>(revision))
                    + " -> ignore");
                return false;
            }

            oldAudio = std::move(chunk.audio);
            chunk.publishedRevision = 0;
            chunk.status = Chunk::Status::Failed;
            chunk.runningRevision = 0;
            // Do NOT publish on failure: the old snapshot (or empty) remains visible
            // to the audio thread. Failure keeps this chunk unsettled.

            AppLogger::log("RenderCache::completeChunkRenderFailure start=" + juce::String(startSeconds, 3)
                + " revision=" + juce::String(static_cast<juce::int64>(revision))
                + " desired=" + juce::String(static_cast<juce::int64>(chunk.desiredRevision)));
        }
    }
    return true;
}

RenderCache::ChunkStats RenderCache::getChunkStats() const {
    ChunkStats stats;
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        for (const auto& [key, chunk] : chunks_) {
            juce::ignoreUnused(key);
            switch (chunk.status) {
                case Chunk::Status::Idle: ++stats.idle; break;
                case Chunk::Status::Pending: ++stats.pending; break;
                case Chunk::Status::Running: ++stats.running; break;
                case Chunk::Status::Blank: ++stats.blank; break;
                case Chunk::Status::Failed: ++stats.failed; break;
            }
        }
    }
    return stats;
}

RenderCache::StateSnapshot RenderCache::getStateSnapshot() const {
    StateSnapshot snapshot;
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        snapshot.renderGeneration = renderGeneration_;
        snapshot.canonicalSettled = isCanonicalSettledLocked_();
        for (const auto& [key, chunk] : chunks_) {
            juce::ignoreUnused(key);
            snapshot.hasPublishedAudio = snapshot.hasPublishedAudio
                || (chunk.publishedRevision > 0 && chunk.audio != nullptr && !chunk.audio->empty());

            switch (chunk.status) {
                case Chunk::Status::Idle: ++snapshot.chunkStats.idle; break;
                case Chunk::Status::Pending: ++snapshot.chunkStats.pending; break;
                case Chunk::Status::Running: ++snapshot.chunkStats.running; break;
                case Chunk::Status::Blank: ++snapshot.chunkStats.blank; break;
                case Chunk::Status::Failed: ++snapshot.chunkStats.failed; break;
            }
        }
    }
    return snapshot;
}

bool RenderCache::isCanonicalSettledLocked_(const Chunk* projected) const
{
    if (chunks_.empty())
        return false;

    for (const auto& [key, chunk] : chunks_)
    {
        const Chunk& candidate = projected != nullptr && projected->startSample == key
            ? *projected : chunk;
        if (candidate.status == Chunk::Status::Pending || candidate.status == Chunk::Status::Running)
            return false;

        if (candidate.status == Chunk::Status::Blank)
            continue;

        if (candidate.status == Chunk::Status::Failed)
            return false;

        if (candidate.status != Chunk::Status::Idle
            || candidate.audio == nullptr
            || candidate.audio->empty()
            || candidate.publishedRevision == 0
            || candidate.publishedRevision != candidate.desiredRevision)
        {
            return false;
        }
    }
    return true;
}

bool RenderCache::isCanonicalSettled() const
{
    const juce::SpinLock::ScopedLockType guard(lock_);
    return isCanonicalSettledLocked_();
}

} // namespace OpenTune
