#pragma once

#include "../Utils/SilentGapDetector.h"
#include <juce_audio_basics/juce_audio_basics.h>
#include <vector>
#include <cstdint>

namespace OpenTune {

/**
 * RenderChunkPlanner — 根据 silent gaps 规划 render chunk boundary。
 * 
 * 纯函数工具类，不持有状态。
 */
class RenderChunkPlanner
{
public:
    // 唯一渲染 hop：planner 边界对齐、ContentRenderService 计划与 Runtime freeze
    // 共用。独立于 F0 提取 frame hop 与 Vocoder 内部 hop，是 Stage1 渲染的
    // 固定常数，无第二来源。
    static constexpr int kRenderHopSize = 512;
    static constexpr int kVocoderLeadMaxFrames = 129;
    static constexpr int kVocoderTrailFrames = 32;

    struct ChunkRange
    {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
    };

    // 纯样本域保护范围：active-EQ Note 的秒域边界经 TimeCoordinate floor/ceil
    // 转换后的覆盖区间。任何 silent-gap 分割与最大块分割都不得落入其内部，
    // 保证 Note 完整进 EQ；长 active-EQ Note 允许块超过既有最大时长。
    struct ProtectedRange
    {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
    };

    /**
     * 根据 silent gaps 和 hop size 构建 chunk boundaries。
     * 
     * @param sampleCount 音频总样本数
     * @param silentGaps 静音段列表
     * @param hopSize 渲染 hop size（用于对齐边界）
     * @param protectedRanges active-EQ Note 保护范围；分割不得落入其内部。
     *        默认空：调用方无 Note 保护语义。
     * @param rmsEnvelope 可选：以 hop 为单位的 mono RMS 包络（索引 = sample / hopSize）。
     *        提供时，被迫在最大长度处切分的 chunk 会在上限前的搜寻窗内
     *        优先选择 RMS 最低的 hop-aligned 位置（呼吸/低能量谷底），
     *        避免把切点落在高能量持续母音上；空指针行为与之前完全一致。
     * @return 按升序排列的 chunk boundary 位置（sample index）
     */
    static std::vector<int64_t> buildChunkBoundariesFromSilentGaps(
        int64_t sampleCount,
        const std::vector<SilentGap>& silentGaps,
        int hopSize,
        const std::vector<ProtectedRange>& protectedRanges = {},
        const std::vector<float>* rmsEnvelope = nullptr);

    /** 由單聲道音訊計算以 hop 為單位的 RMS 包络（索引 = sample / hopSize）。
     *  用於 buildChunkBoundariesFromSilentGaps 的谷底搜尋；呼叫端應對同一
     *  內容重複使用結果以避免重複掃描。多聲道時取所有聲道混合能量。 */
    static std::vector<float> computeHopRmsEnvelope(const juce::AudioBuffer<float>& audio,
                                                    int hopSize);

    static std::vector<ChunkRange> selectChunksIntersectingRange(
        int64_t contentSampleCount,
        const std::vector<SilentGap>& silentGaps,
        const std::vector<ProtectedRange>& protectedRanges,
        int64_t requestStartSample,
        int64_t requestEndSampleExclusive,
        int hopSize,
        const std::vector<float>* rmsEnvelope = nullptr);
};

} // namespace OpenTune
