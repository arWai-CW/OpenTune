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

void recordRenderCachePeak(size_t current) noexcept
{
    auto& peak = RenderCache::renderCachePeakBytes();
    size_t observed = peak.load(std::memory_order_relaxed);
    while (current > observed
           && !peak.compare_exchange_weak(observed, current,
                                          std::memory_order_relaxed,
                                          std::memory_order_relaxed)) {}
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

    recordRenderCachePeak(RenderCache::renderCacheCurrentBytes().load(std::memory_order_relaxed));
    // shared_ptr invokes its deleter if allocating the control block fails.
    return std::shared_ptr<const std::vector<float>>(
        raw, [reservedBytes](const std::vector<float>* value) {
            delete value;
            releaseRenderCacheBytes(reservedBytes);
        });
}

} // namespace

std::atomic<size_t>& RenderCache::renderCachePcmLimitBytes() {
    static std::atomic<size_t> value{kDefaultRenderCachePcmLimitBytes};
    return value;
}

std::atomic<size_t>& RenderCache::globalCacheCurrentBytes() {
    static std::atomic<size_t> value{0};
    return value;
}

std::atomic<size_t>& RenderCache::globalCachePeakBytes() {
    static std::atomic<size_t> value{0};
    return value;
}

std::atomic<size_t>& RenderCache::renderCacheCurrentBytes() {
    static std::atomic<size_t> value{0};
    return value;
}

std::atomic<size_t>& RenderCache::renderCachePeakBytes() {
    static std::atomic<size_t> value{0};
    return value;
}

RenderCache::RenderCache() {
    std::shared_ptr<const PublishedRenderSnapshot> emptySnapshot = std::make_shared<PublishedRenderSnapshot>();
    publishedSnapshot_.publish(std::move(emptySnapshot));
}

RenderCache::~RenderCache() {
    clear();
}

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

void RenderCache::publishLocked(CanonicalOwner snapshot) noexcept {
    publishedSnapshot_.publish(std::move(snapshot));
}

RenderCache::CanonicalOwner RenderCache::buildCanonicalSnapshotFor(const Chunk* projected) const {
    auto snapshot = std::make_shared<PublishedRenderSnapshot>();
    snapshot->chunks.reserve(chunks_.size());
    for (const auto& [key, chunk] : chunks_) {
        juce::ignoreUnused(key);
        const Chunk& candidate = projected != nullptr && projected->startSample == key
            ? *projected : chunk;
        if (candidate.publishedRevision == 0 || candidate.audio == nullptr
            || candidate.audio->empty())
            continue;
        PublishedChunk pc;
        pc.startSample = candidate.startSample;
        pc.endSampleExclusive = candidate.endSampleExclusive;
        pc.padLead = candidate.padLead;
        pc.padTrail = candidate.padTrail;
        pc.audio = candidate.audio;
        pc.contentRevision = candidate.lastRequestedContentRevision;
        pc.audioRevision = candidate.audioRevision;
        snapshot->chunks.push_back(pc);
    }
    return snapshot;
}

// ============================================================================
// Prepared range SRC — non-audio thread, preparedBuildMutex_ already held.
// ============================================================================

bool RenderCache::PreparedDependencies::operator==(const PreparedDependencies& other) const noexcept
{
    if (canonicalBuffer != other.canonicalBuffer
        || firstCanonicalSample != other.firstCanonicalSample
        || !(nativeSource == other.nativeSource)
        || edits.size() != other.edits.size())
        return false;
    for (size_t i = 0; i < edits.size(); ++i) {
        const auto& lhs = edits[i];
        const auto& rhs = other.edits[i];
        if (lhs.audio != rhs.audio
            || lhs.startSample != rhs.startSample
            || lhs.endSampleExclusive != rhs.endSampleExclusive
            || lhs.padLead != rhs.padLead
            || lhs.padTrail != rhs.padTrail
            || lhs.audioRevision != rhs.audioRevision)
            return false;
    }
    return true;
}

void RenderCache::setCanonicalSource(
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer,
    int64_t firstCanonicalSample,
    NativePcmSource nativeSource)
{
    std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
    {
        std::lock_guard<std::mutex> lg(preparedBuildMutex_);
        if (canonicalBuffer_ == canonicalBuffer && firstCanonicalSample_ == firstCanonicalSample
            && nativeSource_ == nativeSource)
            return;
        canonicalBuffer_ = std::move(canonicalBuffer);
        firstCanonicalSample_ = firstCanonicalSample;
        nativeSource_ = std::move(nativeSource);
    }
    rebuildPrepared();
}

// Fetches canonical-rate PCM for a global canonical range that lies outside the
// cropped canonical storage by resampling the retained native source. Only the
// actual native source boundaries zero-extend; the canonical crop boundary
// itself is filled with real PCM.
bool RenderCache::appendCanonicalContextFromNative(std::vector<float>& context,
                                                   int64_t globalBegin,
                                                   int64_t globalEnd,
                                                    int channel)
{
    const auto* nativeBuffer = nativeSource_.buffer.get();
    if (nativeBuffer == nullptr
        || !(nativeSource_.sampleRate > 0.0)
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
        nativeSource_.sampleRate, kSampleRate,
        nativeSource_.firstSourceSample, globalBegin, static_cast<int>(outputLength));
    context.insert(context.end(), halo.begin(), halo.end());
    return true;
}

// Builds one continuous canonical input context for the exact filter support of
// a target chunk: canonical PCM base, native halo across canonical crop
// boundaries, then every intersecting published edited chunk overlaid.
std::vector<float> RenderCache::resampleCanonicalRange(
    const PublishedRenderSnapshot& canonicalSnapshot,
    const PlaybackSampleGeometry::SampleSpan& support,
    int64_t targetBegin,
    int outputLength,
    double targetSampleRate,
    int channel)
{
    const auto* canonicalBuffer = canonicalBuffer_.get();
    const int64_t canonicalSamples = canonicalBuffer != nullptr ? canonicalBuffer->getNumSamples() : 0;
    const int64_t canonicalGlobalEnd = firstCanonicalSample_ + canonicalSamples;
    const int64_t copyBegin = std::max(support.begin, firstCanonicalSample_);
    const int64_t copyEnd = std::min(support.end, canonicalGlobalEnd);

    const auto inputLength = static_cast<size_t>(support.end - support.begin);
    std::vector<float> context;
    context.reserve(inputLength);
    if (support.begin < firstCanonicalSample_
        && !appendCanonicalContextFromNative(context, support.begin,
            std::min(support.end, firstCanonicalSample_), channel))
        return {};

    if (copyEnd > copyBegin) {
        if (canonicalBuffer->getNumChannels() <= 0) {
            AppLogger::error("RenderCache: canonical PCM has no channels for prepared SRC");
            return {};
        }
        const auto* canonical = canonicalBuffer->getReadPointer(channelOrFirst(channel, canonicalBuffer->getNumChannels()));
        context.insert(context.end(), canonical + (copyBegin - firstCanonicalSample_),
                       canonical + (copyEnd - firstCanonicalSample_));
    }

    if (support.end > canonicalGlobalEnd
        && !appendCanonicalContextFromNative(context, std::max(support.begin, canonicalGlobalEnd),
            support.end, channel))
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
        const int64_t editGlobalBegin = firstCanonicalSample_ + edit.startSample;
        const int64_t editGlobalEnd = firstCanonicalSample_ + edit.endSampleExclusive;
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
            // chunk 位置以内容局部坐标表示：减去 firstCanonicalSample_ 偏移
            const int64_t localPos = pos - firstCanonicalSample_;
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

    return preparedResampler_.resampleRange(
        context.data(), context.size(), kSampleRate, targetSampleRate,
        support.begin, targetBegin, outputLength);
}

// ============================================================================
// rebuildPrepared — non-audio thread, serialized by preparedBuildMutex_
// ============================================================================

bool RenderCache::rebuildPrepared(double requestedSampleRate)
{
    std::lock_guard<std::mutex> lg(preparedBuildMutex_);

    const double targetSr = requestedSampleRate > 0.0
        ? requestedSampleRate : preparedSampleRate_;

    std::shared_ptr<const PublishedRenderSnapshot> canonicalSnapshot;
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        canonicalSnapshot = publishedSnapshot_.latestOwner();
    }
    const auto oldPrepared = preparedSnapshot_.latestOwner();

    const bool rateUnchanged = oldPrepared != nullptr && oldPrepared->sampleRate == targetSr;
    std::map<std::pair<int64_t, int64_t>, const PublishedPreparedChunk*> previous;
    if (rateUnchanged) {
        for (const auto& chunk : oldPrepared->chunks)
            previous.emplace(std::make_pair(chunk.startSample, chunk.endSampleExclusive), &chunk);
    }

    auto preparedSnapshot = std::make_shared<PublishedPreparedSnapshot>();
    preparedSnapshot->sampleRate = targetSr;

    if (targetSr > 0.0 && canonicalSnapshot && !canonicalSnapshot->chunks.empty()) {
        const bool aliasCanonical = targetSr == kSampleRate;
        const int64_t canonicalEnd = firstCanonicalSample_
            + (canonicalBuffer_ != nullptr ? canonicalBuffer_->getNumSamples() : 0);
        preparedSnapshot->chunks.reserve(canonicalSnapshot->chunks.size());

        for (const auto& chunk : canonicalSnapshot->chunks) {
            if (!chunk.audio || chunk.audio->empty()) continue;

            // Canonical chunk indices stay content-local; the global canonical
            // origin maps them onto the playback grid with one fixed phase.
            const int64_t globalBegin = firstCanonicalSample_ + chunk.startSample;
            const int64_t globalEnd = firstCanonicalSample_ + chunk.endSampleExclusive;
            // 发布 PCM 覆盖延展区间 [globalBegin - padLead, globalEnd + padTrail)；
            // prepared 输出也覆盖延展区间，使 read-time 边界 mixing 在非 44.1kHz
            // 路径下与 canonical 域语义一致。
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
                pc.startSample = TimeCoordinate::sampleRateProject(globalExtBegin, kSampleRate, targetSr);
                pc.endSampleExclusive = TimeCoordinate::sampleRateProject(globalExtEnd, kSampleRate, targetSr);
                pc.padLead = 0;
                pc.padTrail = 0;
            }
            if (pc.endSampleExclusive <= pc.startSample)
                continue;

            if (aliasCanonical) {
                pc.audio = chunk.audio;
                pc.audioRevision = chunk.audioRevision;
                pc.sourceRevision = chunk.contentRevision;
                preparedSnapshot->chunks.push_back(std::move(pc));
                continue;
            }

            const int64_t extStart = pc.startSample - pc.padLead;
            const int64_t extEnd = pc.endSampleExclusive + pc.padTrail;
            const int64_t outputLength64 = extEnd - extStart;
            if (outputLength64 > static_cast<int64_t>(std::numeric_limits<int>::max()))
                continue;
            const int outputLength = static_cast<int>(outputLength64);

            // Real FIR support of the continuous canonical signal for this
            // target chunk. Performance depends on the chunk and its filter
            // support, never on the total source length.
            const auto support = preparedResampler_.requiredInputRange(
                kSampleRate, targetSr, extStart, extEnd);
            if (support.empty())
                continue;

            PreparedDependencies dependencies;
            dependencies.canonicalBuffer = canonicalBuffer_;
            dependencies.firstCanonicalSample = firstCanonicalSample_;
            dependencies.nativeSource = nativeSource_;
            // A mono edit can still have distinct channel values after SRC
            // if the filter reaches a stereo neighbour or dry source.
            size_t numChannels = 1;
            int64_t coveredUntil = support.begin;
            const auto includeDryChannels = [&](int64_t begin, int64_t end) {
                if (end <= begin)
                    return;
                if (canonicalBuffer_ != nullptr && begin < canonicalEnd && end > firstCanonicalSample_)
                    numChannels = std::max(numChannels, static_cast<size_t>(canonicalBuffer_->getNumChannels()));
                if (nativeSource_.buffer != nullptr && (begin < firstCanonicalSample_ || end > canonicalEnd))
                    numChannels = std::max(numChannels, static_cast<size_t>(nativeSource_.buffer->getNumChannels()));
            };
            for (const auto& edit : canonicalSnapshot->chunks) {
                if (!edit.audio || edit.audio->empty())
                    continue;
                const int64_t editGlobalBegin = firstCanonicalSample_ + edit.startSample;
                const int64_t editGlobalEnd = firstCanonicalSample_ + edit.endSampleExclusive;
                const int64_t editExtBegin = editGlobalBegin - edit.padLead;
                const int64_t editExtEnd = editGlobalEnd + edit.padTrail;
                if (editExtEnd <= support.begin || editExtBegin >= support.end)
                    continue;
                includeDryChannels(coveredUntil, editExtBegin);
                coveredUntil = std::max(coveredUntil, editExtEnd);
                numChannels = std::max(numChannels, edit.audio->size()
                    / static_cast<size_t>(editExtEnd - editExtBegin));
                dependencies.edits.push_back(
                    { edit.audio, edit.startSample, edit.endSampleExclusive,
                      edit.padLead, edit.padTrail, edit.audioRevision });
            }
            includeDryChannels(coveredUntil, support.end);

            // Reuse only when every value dependency of this target chunk is
            // unchanged: canonical input identity/origin, native halo
            // identity, and each intersecting edited chunk's PCM/range/version.
            auto prevIt = previous.find(std::make_pair(pc.startSample, pc.endSampleExclusive));
            if (prevIt != previous.end()
                && prevIt->second->audio
                && prevIt->second->dependencies == dependencies)
            {
                pc.audio = prevIt->second->audio;
                pc.audioRevision = chunk.audioRevision;
                pc.sourceRevision = chunk.contentRevision;
                pc.dependencies = std::move(dependencies);
                preparedSnapshot->chunks.push_back(std::move(pc));
                continue;
            }

            const size_t channelBytes = static_cast<size_t>(outputLength) * sizeof(float);
            if (numChannels > std::numeric_limits<size_t>::max() / channelBytes)
                return false;
            const size_t reservedBytes = numChannels * channelBytes;
            if (!reserveRenderCacheBytes(reservedBytes))
                return false;

            std::vector<float> resampled;
            try {
                resampled.reserve(numChannels * static_cast<size_t>(outputLength));
                for (size_t channel = 0; channel < numChannels; ++channel) {
                    auto plane = resampleCanonicalRange(*canonicalSnapshot, support,
                        extStart, outputLength, targetSr, static_cast<int>(channel));
                    if (plane.size() != static_cast<size_t>(outputLength)) {
                        releaseRenderCacheBytes(reservedBytes);
                        return false;
                    }
                    resampled.insert(resampled.end(), plane.begin(), plane.end());
                }
            } catch (...) {
                releaseRenderCacheBytes(reservedBytes);
                throw;
            }

            pc.audio = makeTrackedPcm(std::move(resampled), reservedBytes);
            if (!pc.audio)
                return false;
            pc.audioRevision = chunk.audioRevision;
            pc.sourceRevision = chunk.contentRevision;
            pc.dependencies = std::move(dependencies);

            preparedSnapshot->chunks.push_back(std::move(pc));
        }
        if (!aliasCanonical && preparedSnapshot->chunks.size() > 1) {
            std::sort(preparedSnapshot->chunks.begin(), preparedSnapshot->chunks.end(),
                [](const PublishedPreparedChunk& a, const PublishedPreparedChunk& b) {
                    return a.startSample < b.startSample;
                });
        }
    }

    preparedSnapshot_.publish(std::move(preparedSnapshot));
    preparedSnapshot_.collect();
    if (requestedSampleRate > 0.0)
        preparedSampleRate_ = targetSr;
    return true;
}

// ============================================================================
// prepareForPlaybackSampleRate — 设置目标率并触发非音频线程 rebuild
// ============================================================================

bool RenderCache::prepareForPlaybackSampleRate(double targetSr) {
    if (!(targetSr > 0.0)) return false;
    std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
    return rebuildPrepared(targetSr);
}

RenderCache::PreparedSnapshotRollback RenderCache::capturePreparedSnapshot() const
{
    std::lock_guard<std::mutex> lg(preparedBuildMutex_);
    const auto& current = preparedSnapshot_.latestOwner();
    return {std::shared_ptr<const void>(current),
            current != nullptr ? current->sampleRate : preparedSampleRate_, true};
}

bool RenderCache::restorePreparedSnapshot(PreparedSnapshotRollback&& rollback)
{
    if (!rollback.valid)
        return false;

    std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
    std::lock_guard<std::mutex> lg(preparedBuildMutex_);
    std::shared_ptr<const PublishedPreparedSnapshot> restored;
    if (rollback.snapshot != nullptr) {
        restored = std::shared_ptr<const PublishedPreparedSnapshot>(
            rollback.snapshot,
            static_cast<const PublishedPreparedSnapshot*>(rollback.snapshot.get()));
    }
    preparedSnapshot_.publish(restored);
    preparedSampleRate_ = rollback.sampleRate;
    preparedSnapshot_.collect();
    rollback.snapshot.reset();
    rollback.valid = false;
    return true;
}

// ============================================================================
// overlayPreparedAudio — 音频线程直接从 prepared snapshot replace（非叠加）
// 只复制 sourceRevision == expectedContentRevision 的 chunk。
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

    auto snap = preparedSnapshot_.read();
    if (!snap) return;
    if (snap->sampleRate != targetSampleRate || snap->chunks.empty()) return;

    const int64_t requestStart = readStartSample;

    // 边界 crossfade 半窗按目标采样率缩放，与 canonical 域保持相同时长
    const int64_t halfWindow = std::max<int64_t>(1,
        (RenderCache::kBoundaryCrossfadeHalfWindowSamples * static_cast<int64_t>(targetSampleRate) + RenderCache::kSampleRate / 2)
            / RenderCache::kSampleRate);

    mixChunksIntoDestination(snap->chunks,
        [expectedContentRevision](const PublishedPreparedChunk& chunk) {
            return chunk.sourceRevision == expectedContentRevision;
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

    auto canonicalSnap = publishedSnapshot_.read();
    if (!canonicalSnap || canonicalSnap->chunks.empty()) return;

    const int64_t requestStart = readStartSample;

    mixChunksIntoDestination(canonicalSnap->chunks,
        [](const PublishedChunk&) { return true; },
        destination, destStartSample, writableSamples, requestStart,
        RenderCache::kBoundaryCrossfadeHalfWindowSamples);
}

void RenderCache::clear() {
    std::map<int64_t, Chunk> chunksToRelease;
    {
        std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
        {
            const juce::SpinLock::ScopedLockType guard(lock_);
            chunksToRelease = std::move(chunks_);
            publishLocked(std::make_shared<PublishedRenderSnapshot>());
            publishedSnapshot_.collect();
        }
        {
            std::lock_guard<std::mutex> lg(preparedBuildMutex_);
            preparedSnapshot_.clear();
            preparedSnapshot_.collect();
        }
    }
}

void RenderCache::collectPlaybackSnapshotsLocked_(bool waitForPrepared)
{
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        publishedSnapshot_.collect();
    }
    std::unique_lock<std::mutex> preparedLock(preparedBuildMutex_, std::defer_lock);
    if (waitForPrepared)
        preparedLock.lock();
    else if (!preparedLock.try_lock())
        return;
    preparedSnapshot_.collect();
}

void RenderCache::collectPlaybackSnapshots(bool waitForPrepared)
{
    std::unique_lock<std::mutex> transactionGuard(snapshotTransactionMutex_, std::defer_lock);
    if (waitForPrepared)
        transactionGuard.lock();
    else if (!transactionGuard.try_lock())
        return;
    collectPlaybackSnapshotsLocked_(waitForPrepared);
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

        for (; oldIt != oldChunksToRelease.end(); ++oldIt)
        {
            geometryChanged = true;
            result.stateChanged = true;
        }

        chunks_ = std::move(newChunks);
        if (result.stateChanged)
            renderGeneration_ = nextRenderGeneration();
        // Do NOT publish or rebuild on geometry change: the old snapshot (or empty
        // initial) stays visible to the audio thread until all chunks are settled.
        // prepareChunkCompletion gates the canonical publish on isCanonicalSettled.
    }

    // Do NOT rebuild prepared on geometry change: the completion transaction
    // rebuilds only when all chunks are canonical settled.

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

bool RenderCache::getRunningChunk(int64_t startSample, RunningChunkSnapshot& out) const
{
    const juce::SpinLock::ScopedLockType guard(lock_);
    const auto it = chunks_.find(startSample);
    if (it == chunks_.end() || it->second.status != Chunk::Status::Running)
        return false;
    out = {it->second.startSample, it->second.endSampleExclusive,
           it->second.runningRevision, it->second.lastRequestedContentRevision};
    return true;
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
    tx.writeTransaction_ = std::unique_lock<std::mutex>(snapshotTransactionMutex_);
    tx.startSample_ = startSample;
    tx.endSampleExclusive_ = endSampleExclusive;
    tx.revision_ = revision;
    tx.audioCompletion_ = audio.has_value();
    // pad 不得为负，且不得越过 crossfade 半窗（更长的延展只存在于推理内部，无输出语义）
    tx.padLead_ = (tx.audioCompletion_ && padLead > 0)
        ? std::min(padLead, kBoundaryCrossfadeHalfWindowSamples) : 0;
    tx.padTrail_ = (tx.audioCompletion_ && padTrail > 0)
        ? std::min(padTrail, kBoundaryCrossfadeHalfWindowSamples) : 0;

    // 原入口前置收集：域锁外、写事务内，合并到唯一入口。
    collectPlaybackSnapshotsLocked_();

    if (tx.audioCompletion_) {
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
            + tx.padLead_ + tx.padTrail_;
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

    // 资格复核 + 被替代 owner 捕获。写事务已排除其他写者，快照到此稳定。
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        const auto it = chunks_.find(startSample);
        if (it == chunks_.end()) {
            tx.outcome_ = ChunkRenderResult::Stale;
            return tx;
        }
        const Chunk& chunk = it->second;
        const bool identity = tx.audioCompletion_
            ? (chunk.startSample == startSample
               && chunk.endSampleExclusive == endSampleExclusive
               && chunk.status == RenderCache::Chunk::Status::Running
               && chunk.runningRevision == revision)
            : (chunk.status == RenderCache::Chunk::Status::Running
               && chunk.runningRevision == revision);
        if (!identity) {
            tx.outcome_ = ChunkRenderResult::Stale;
            return tx;
        }
        if (!tx.audioCompletion_)
            tx.endSampleExclusive_ = chunk.endSampleExclusive;
        tx.projectedChunk_ = chunk;
        tx.previousPublishedRevision_ = chunk.publishedRevision;
        tx.replacedAudio_ = chunk.audio;
        tx.replacedCanonical_ = publishedSnapshot_.latestOwner();
        tx.replacedPrepared_ = preparedSnapshot_.latestOwner();
    }

    // 域外构建候选：预算拒绝发生在写 chunk 之前，claim 仍为 Running。
    if (tx.audioCompletion_) {
        tx.newAudio_ = makeTrackedPcm(std::move(*audio));
        if (!tx.newAudio_) {
            tx.outcome_ = ChunkRenderResult::MemoryLimitExceeded;
            return tx;
        }
    }

    // 投影视图判定 settled 并构建 canonical 候选；不写 chunk。
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        Chunk projected = tx.projectedChunk_;
        if (tx.audioCompletion_) {
            projected.audio = tx.newAudio_;
            projected.publishedRevision = revision;
            projected.status = Chunk::Status::Idle;
            projected.runningRevision = 0;
            projected.padLead = tx.padLead_;
            projected.padTrail = tx.padTrail_;
        } else {
            projected.audio = nullptr;
            projected.publishedRevision = 0;
            projected.status = Chunk::Status::Blank;
            projected.runningRevision = 0;
            projected.padLead = 0;
            projected.padTrail = 0;
        }
        tx.settled_ = isCanonicalSettledLocked_(&projected);
        if (tx.settled_)
            tx.canonicalCandidate_ = buildCanonicalSnapshotFor(&projected);
    }

    tx.commitReady_ = true;
    return tx;
}

bool ChunkCompletionTransaction::commit() noexcept
{
    if (!commitReady_ || !writeTransaction_.owns_lock())
        return false;

    const juce::SpinLock::ScopedLockType guard(cache_->lock_);
    auto it = cache_->chunks_.find(startSample_);
    if (it == cache_->chunks_.end())
        return false;
    auto& chunk = it->second;
    const bool identity = audioCompletion_
        ? (chunk.startSample == startSample_
           && chunk.endSampleExclusive == endSampleExclusive_
           && chunk.status == RenderCache::Chunk::Status::Running
           && chunk.runningRevision == revision_)
        : (chunk.status == RenderCache::Chunk::Status::Running
           && chunk.runningRevision == revision_);
    if (!identity)
        return false;

    replacedAudio_ = std::move(chunk.audio);
    if (audioCompletion_) {
        chunk.audio = std::move(newAudio_);
        chunk.publishedRevision = revision_;
        chunk.status = RenderCache::Chunk::Status::Idle;
        chunk.runningRevision = 0;
        chunk.padLead = padLead_;
        chunk.padTrail = padTrail_;
    } else {
        chunk.publishedRevision = 0;
        chunk.status = RenderCache::Chunk::Status::Blank;
        chunk.runningRevision = 0;
        chunk.padLead = 0;
        chunk.padTrail = 0;
    }
    if (settled_)
        cache_->publishLocked(std::move(canonicalCandidate_));
    committed_ = true;
    return true;
}

RenderCache::ChunkRenderResult ChunkCompletionTransaction::finish()
{
    if (!committed_)
        return outcome_;

    // 发布后、SRC 前：canonical 收集（等价基线 publishLocked 的 publish+collect，
    // 只有 settled 才发布；域锁内禁止 collect，故在域锁外恢复）。
    if (settled_) {
        const juce::SpinLock::ScopedLockType guard(cache_->lock_);
        cache_->publishedSnapshot_.collect();
    }

    RenderCache::ChunkRenderResult result = RenderCache::ChunkRenderResult::Published;
    if (settled_ && !cache_->rebuildPrepared()) {
        rollbackPreparedFailure();
        result = RenderCache::ChunkRenderResult::MemoryLimitExceeded;
    }

    // 基线日志语义：Audio 完成区分 PUBLISHED/SETTLED，Blank 完成单独一条；
    // prepared 失败路径保持静默（返回 MemoryLimitExceeded 前不打印）。
    if (result == RenderCache::ChunkRenderResult::Published) {
        if (audioCompletion_) {
            AppLogger::log("RenderCache::completeChunkRenderWithAudio "
                + juce::String(settled_ ? "PUBLISHED" : "SETTLED")
                + " start=" + juce::String(projectRenderSeconds(startSample_), 3)
                + " revision=" + juce::String(static_cast<juce::int64>(revision_)));
        } else {
            AppLogger::log("RenderCache::markChunkAsBlank start="
                + juce::String(projectRenderSeconds(startSample_), 3)
                + " endSampleExclusive=" + juce::String(endSampleExclusive_)
                + " revision=" + juce::String(static_cast<juce::int64>(revision_)));
        }
    }

    // 尾收集：canonical 后 prepared（与基线 collectPlaybackSnapshots 一致）。
    cache_->collectPlaybackSnapshotsLocked_();
    return result;
}

void ChunkCompletionTransaction::rollbackPreparedFailure() noexcept
{
    const juce::SpinLock::ScopedLockType guard(cache_->lock_);
    // 仅 committed_ 事务可回滚；commit() 已在同一写事务内确认该 chunk 存在。
    const auto it = cache_->chunks_.find(startSample_);
    jassert(it != cache_->chunks_.end());

    auto& chunk = it->second;
    std::shared_ptr<const std::vector<float>> failedAudio = std::move(chunk.audio);
    chunk.audio = std::move(replacedAudio_);
    replacedAudio_ = std::move(failedAudio);
    chunk.status = projectedChunk_.status;
    chunk.runningRevision = revision_;
    chunk.padLead = projectedChunk_.padLead;
    chunk.padTrail = projectedChunk_.padTrail;
    chunk.publishedRevision = audioCompletion_ ? previousPublishedRevision_ : 0;
    cache_->publishedSnapshot_.publish(replacedCanonical_);
    cache_->publishedSnapshot_.collect();
}

bool RenderCache::completeChunkRenderFailure(int64_t startSample, uint64_t revision,
                                             FailureMatch match) {
    const double startSeconds = projectRenderSeconds(startSample);
    std::shared_ptr<const std::vector<float>> oldAudio;
    {
        std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
        collectPlaybackSnapshotsLocked_();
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

        // Failure must NOT trigger rebuildPrepared: the old snapshot stays visible.
        collectPlaybackSnapshotsLocked_();
    }
    return true;
}

RenderCache::ChunkStats RenderCache::getChunkStats() const {
    ChunkStats stats;
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        publishedSnapshot_.collect();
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
        publishedSnapshot_.collect();
        snapshot.renderGeneration = renderGeneration_;
        snapshot.canonicalSettled = isCanonicalSettledLocked_();
        for (const auto& [key, chunk] : chunks_) {
            juce::ignoreUnused(key);

            snapshot.hasPublishedAudio = snapshot.hasPublishedAudio
                || (chunk.publishedRevision > 0 && chunk.audio != nullptr && !chunk.audio->empty());
            snapshot.hasNonBlankChunks = snapshot.hasNonBlankChunks
                || chunk.status != Chunk::Status::Blank;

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
