#pragma once

/**
 * Pure range-scoped geometry for content note/segment patches.
 *
 * Operates only on notes / PitchCorrectionSegment / frame or second ranges:
 * it knows nothing about ContentKey, DomainKind, owners, revisions, render or
 * Undo. The processor remains the orchestrator that reads the snapshot, calls
 * these helpers, dispatches to the owner by DomainKind and completes the local
 * mutation.
 */

#include "../Utils/Note.h"
#include "../Utils/PitchCurve.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

namespace OpenTune {

// Notes overlapping the affected range in the seconds domain: a note is kept
// when [startTime, endTime) strictly intersects [rangeStartSeconds, rangeEndSeconds).
inline std::vector<Note> filterNotesToRange(const std::vector<Note>& notes,
                                            double rangeStartSeconds,
                                            double rangeEndSeconds)
{
    std::vector<Note> filtered;
    for (const auto& note : notes) {
        if (note.endTime > rangeStartSeconds && note.startTime < rangeEndSeconds)
            filtered.push_back(note);
    }
    return filtered;
}

// 唯一段切片原语：f0Data 恒按 [startFrame, endFrame) 裁切；baseF0Data 在覆盖到
// 切片末帧时按同偏移裁切，参数快照随段复制。
inline PitchCorrectionSegment sliceCorrectionSegment(const PitchCorrectionSegment& segment,
                                                     int startFrame, int endFrame)
{
    PitchCorrectionSegment piece;
    piece.startFrame = startFrame;
    piece.endFrame = endFrame;
    piece.parameterSnapshot = segment.parameterSnapshot;
    piece.source = segment.source;
    const int offset = startFrame - segment.startFrame;
    const int end = endFrame - segment.startFrame;
    piece.f0Data.assign(segment.f0Data.begin() + offset, segment.f0Data.begin() + end);
    if (static_cast<size_t>(end) <= segment.baseF0Data.size())
        piece.baseF0Data.assign(segment.baseF0Data.begin() + offset, segment.baseF0Data.begin() + end);
    return piece;
}

inline std::optional<PitchCorrectionSegment> clipPitchCorrectionSegment(
    const PitchCorrectionSegment& segment, int startFrame, int endFrameExclusive)
{
    const int start = std::max(segment.startFrame, startFrame);
    const int end = std::min(segment.endFrame, endFrameExclusive);
    if (end <= start || static_cast<size_t>(end - segment.startFrame) > segment.f0Data.size())
        return std::nullopt;
    return sliceCorrectionSegment(segment, start, end);
}

// 唯一段裁剪规则：把 [first, last) 中与 range 相交的段裁到交集，越过边界的段
// 经共享切片原语保留落在交集内的 f0Data/baseF0Data。完全在 range 外或裁剪后为空的段丢弃。
template <typename Iterator>
inline void appendClippedSegments(Iterator first, Iterator last,
                                  const F0FrameRange& range,
                                  std::vector<PitchCorrectionSegment>& out)
{
    for (auto it = first; it != last; ++it) {
        const auto& seg = *it;
        if (seg.endFrame <= range.startFrame || seg.startFrame >= range.endFrameExclusive)
            continue;

        const int clipStart = std::max(seg.startFrame, range.startFrame);
        const int clipEnd = std::min(seg.endFrame, range.endFrameExclusive);
        if (clipEnd <= clipStart)
            continue;

        out.push_back(sliceCorrectionSegment(seg, clipStart, clipEnd));
    }
}

// Filters incoming segments to the affected frame range and clips boundary
// crossings through the shared slice primitive, so each clipped segment keeps
// the f0Data samples that belong to its retained frame span.
// Segments fully outside the range or empty after clipping are dropped.
inline std::vector<PitchCorrectionSegment> clipSegmentsToFrameRange(
    const std::vector<PitchCorrectionSegment>& segments,
    int rangeStartFrame,
    int rangeEndFrameExclusive)
{
    std::vector<PitchCorrectionSegment> filtered;
    appendClippedSegments(segments.begin(), segments.end(),
                          F0FrameRange{rangeStartFrame, rangeEndFrameExclusive}, filtered);
    return filtered;
}

// 写区的实际差分：候选写区里只有段内容真正变化的那些才成立。
// 前提：beforeSegments/afterSegments 均按 startFrame 升序且互不重叠；writes 已归并、
// 有序且互不重叠（mergeFrameRanges 输出）。不做运行期排序兜底。
// 有序游标只前进到每个写区的重叠窗口，每个写区只裁剪一次（appendClippedSegments 是
// 唯一裁剪规则），不整层扫描、不做 epsilon 容差。diff.writes 是 writes 的有序子集，
// diff.segments 是保留写区内 after 切片的按序拼接，形状与 replaceSegmentsInFrameRanges
// 的输入一致。
struct SegmentWriteDiff
{
    std::vector<F0FrameRange> writes;
    std::vector<PitchCorrectionSegment> segments;
};

inline SegmentWriteDiff changedSegmentWrites(
    const std::vector<PitchCorrectionSegment>& beforeSegments,
    const std::vector<PitchCorrectionSegment>& afterSegments,
    const std::vector<F0FrameRange>& writes)
{
    SegmentWriteDiff diff;
    std::size_t beforeCursor = 0;
    std::size_t afterCursor = 0;
    for (const auto& write : writes) {
        while (beforeCursor < beforeSegments.size()
               && beforeSegments[beforeCursor].endFrame <= write.startFrame)
            ++beforeCursor;
        std::size_t beforeEnd = beforeCursor;
        while (beforeEnd < beforeSegments.size()
               && beforeSegments[beforeEnd].startFrame < write.endFrameExclusive)
            ++beforeEnd;

        while (afterCursor < afterSegments.size()
               && afterSegments[afterCursor].endFrame <= write.startFrame)
            ++afterCursor;
        std::size_t afterEnd = afterCursor;
        while (afterEnd < afterSegments.size()
               && afterSegments[afterEnd].startFrame < write.endFrameExclusive)
            ++afterEnd;

        std::vector<PitchCorrectionSegment> beforePieces;
        appendClippedSegments(beforeSegments.begin() + beforeCursor,
                              beforeSegments.begin() + beforeEnd, write, beforePieces);
        std::vector<PitchCorrectionSegment> afterPieces;
        appendClippedSegments(afterSegments.begin() + afterCursor,
                              afterSegments.begin() + afterEnd, write, afterPieces);
        if (std::equal(beforePieces.begin(), beforePieces.end(),
                       afterPieces.begin(), afterPieces.end(), sameSegmentContent))
            continue;
        diff.writes.push_back(write);
        diff.segments.insert(diff.segments.end(),
                             std::make_move_iterator(afterPieces.begin()),
                             std::make_move_iterator(afterPieces.end()));
    }
    return diff;
}

// 扩展帧区间使其完整覆盖相交的手工段：范围提交和撤销以整段替换，
// 手工段不被写区边界切分。
inline F0FrameRange expandRangeToCoverWholeManualSegments(
    const std::vector<PitchCorrectionSegment>& segments, F0FrameRange range)
{
    for (const auto& segment : segments) {
        if (segment.endFrame <= range.startFrame || segment.startFrame >= range.endFrameExclusive)
            continue;
        if (isManualCorrectionSource(segment.source)) {
            range.startFrame = std::min(range.startFrame, segment.startFrame);
            range.endFrameExclusive = std::max(range.endFrameExclusive, segment.endFrame);
        }
    }
    return range;
}

// 音符帧体半开区间：两端都用 exclusiveFrameAt。帧空短音（两端相等）没有帧体，
// 返回空区间；它既不会与写区相交，也不会扩大任何写区。
inline F0FrameRange noteFrameBody(const Note& note, const F0Timeline& timeline)
{
    if (timeline.isEmpty())
        return {};
    return {timeline.exclusiveFrameAt(note.startTime), timeline.exclusiveFrameAt(note.endTime)};
}

// 单个音符 pitchOffset 变化造成的帧区半音平移量：帧区为该音符的帧体
// （两端 exclusiveFrameAt），区间内手绘/线锚修正段的频率值乘 2^(delta/12)。
struct ManualPitchShiftSpan
{
    int startFrame = 0;
    int endFrameExclusive = 0;
    double deltaSemitones = 0.0;

    bool isEmpty() const noexcept
    {
        return endFrameExclusive <= startFrame || deltaSemitones == 0.0;
    }
};

// 配对编辑前后的同名音符（同下标且时间边界一致：升降/移调不改拓扑），
// 为每个 pitchOffset 实际变化的音符产出一个平移 span。时间边界变化的音符
// （移动/缩放/拆分/合并）不产生 span——画线只跟随纯音高升降。
// 供「混合模式手画线跟随音符升降」与未来「移动式参考轨修音」共用。
inline std::vector<ManualPitchShiftSpan> collectNotePitchShiftSpans(
    const std::vector<Note>& beforeNotes,
    const std::vector<Note>& afterNotes,
    const F0Timeline& timeline)
{
    std::vector<ManualPitchShiftSpan> spans;
    if (timeline.isEmpty() || beforeNotes.size() != afterNotes.size())
        return spans;
    constexpr double kDeltaEpsilon = 1.0e-3;
    for (std::size_t i = 0; i < beforeNotes.size(); ++i) {
        const auto& before = beforeNotes[i];
        const auto& after = afterNotes[i];
        const double delta = static_cast<double>(after.pitchOffset) - static_cast<double>(before.pitchOffset);
        if (std::abs(delta) <= kDeltaEpsilon)
            continue;
        if (before.startTime != after.startTime || before.endTime != after.endTime)
            continue;
        const auto body = noteFrameBody(after, timeline);
        if (body.isEmpty())
            continue;
        spans.push_back({body.startFrame, body.endFrameExclusive, delta});
    }
    return spans;
}

// 把手绘/线锚修正段按帧区平移 span 逐帧缩放频率：f0Data 与 baseF0Data 同乘
// 2^(delta/12)，跨界段在 span 边界切分，span 外的帧与无声帧（<=0）原样保留。
// 非手工段（NoteBased）与无 span 命中帧的段原样通过。Undo 正确性由调用方保证：
// 平移后的段必须整体进入提交写区（音符帧体本身在写区内，跨界段由写区扩展覆盖）。
inline std::vector<PitchCorrectionSegment> shiftManualCorrectionSegments(
    const std::vector<PitchCorrectionSegment>& segments,
    const std::vector<ManualPitchShiftSpan>& spans)
{
    if (spans.empty())
        return segments;

    const auto deltaAtFrame = [&spans](int frame) -> double {
        double delta = 0.0;
        for (const auto& span : spans)
            if (frame >= span.startFrame && frame < span.endFrameExclusive)
                delta = span.deltaSemitones;
        return delta;
    };

    std::vector<PitchCorrectionSegment> result;
    result.reserve(segments.size());
    for (const auto& segment : segments) {
        if (!isManualCorrectionSource(segment.source) || segment.f0Data.empty()) {
            result.push_back(segment);
            continue;
        }
        const int spanLength = segment.endFrame - segment.startFrame;
        bool anyHit = false;
        for (int f = segment.startFrame; f < segment.endFrame && !anyHit; ++f)
            anyHit = deltaAtFrame(f) != 0.0;
        if (!anyHit) {
            result.push_back(segment);
            continue;
        }

        // 按 delta 值把段切成同值游程：span 边界处 delta 变化，游程即切分点。
        int runStart = 0;
        double runDelta = deltaAtFrame(segment.startFrame);
        const auto emitRun = [&](int runEndExclusive) {
            if (runEndExclusive <= runStart)
                return;
            PitchCorrectionSegment piece;
            piece.startFrame = segment.startFrame + runStart;
            piece.endFrame = segment.startFrame + runEndExclusive;
            piece.parameterSnapshot = segment.parameterSnapshot;
            piece.source = segment.source;
            const double ratio = runDelta != 0.0 ? std::pow(2.0, runDelta / 12.0) : 1.0;
            piece.f0Data.reserve(static_cast<std::size_t>(runEndExclusive - runStart));
            for (int i = runStart; i < runEndExclusive; ++i) {
                const float value = segment.f0Data[static_cast<std::size_t>(i)];
                piece.f0Data.push_back(value > 0.0f ? static_cast<float>(value * ratio) : value);
            }
            if (segment.baseF0Data.size() >= static_cast<std::size_t>(spanLength)) {
                piece.baseF0Data.reserve(static_cast<std::size_t>(runEndExclusive - runStart));
                for (int i = runStart; i < runEndExclusive; ++i) {
                    const float value = segment.baseF0Data[static_cast<std::size_t>(i)];
                    piece.baseF0Data.push_back(value > 0.0f ? static_cast<float>(value * ratio) : value);
                }
            }
            result.push_back(std::move(piece));
        };

        for (int i = 1; i < spanLength; ++i) {
            const double delta = deltaAtFrame(segment.startFrame + i);
            if (delta != runDelta) {
                emitRun(i);
                runStart = i;
                runDelta = delta;
            }
        }
        emitRun(spanLength);
    }
    return result;
}

// 受影响音符（旧记录 ∪ 新记录）在秒区窗口内的帧体并集，已按帧归并。
// 秒区窗口只用于挑选受影响音符，写区一律来自音符帧体；帧空短音没有帧体，不扩任何帧。
inline std::vector<F0FrameRange> affectedNoteFrameBodies(
    const std::vector<Note>& beforeNotes,
    const std::vector<Note>& afterNotes,
    const F0Timeline& timeline,
    double startSeconds,
    double endSeconds)
{
    std::vector<F0FrameRange> bodies;
    const auto collect = [&](const std::vector<Note>& notes) {
        for (const auto& note : notes) {
            if (note.endTime <= startSeconds || note.startTime >= endSeconds)
                continue;
            const auto body = noteFrameBody(note, timeline);
            if (!body.isEmpty())
                bodies.push_back(body);
        }
    };
    collect(beforeNotes);
    collect(afterNotes);
    return mergeFrameRanges(std::move(bodies));
}

// Replaces the segments inside every write range with the new segments clipped
// to that range: segments outside all writes are kept as-is, boundary-crossing
// old segments are split through the shared slice primitive so their outside
// parts are preserved (f0Data offsets maintained), and the whole layer is
// merged and sorted once by startFrame. writes must be sorted, non-overlapping
// frame ranges (mergeFrameRanges output); each write lands in the result once.
inline std::vector<PitchCorrectionSegment> replaceSegmentsInFrameRanges(
    const std::vector<PitchCorrectionSegment>& existingSegments,
    const std::vector<PitchCorrectionSegment>& newSegments,
    const std::vector<F0FrameRange>& writes)
{
    std::vector<PitchCorrectionSegment> mergedSegments;
    mergedSegments.reserve(existingSegments.size() + newSegments.size());

    for (const auto& seg : existingSegments) {
        int cursor = seg.startFrame;
        bool touched = false;
        for (const auto& write : writes) {
            if (write.startFrame >= seg.endFrame)
                break;
            if (write.endFrameExclusive <= cursor)
                continue;
            touched = true;
            if (write.startFrame > cursor)
                mergedSegments.push_back(sliceCorrectionSegment(seg, cursor, write.startFrame));
            cursor = std::max(cursor, write.endFrameExclusive);
            if (cursor >= seg.endFrame)
                break;
        }
        if (!touched)
            mergedSegments.push_back(seg);
        else if (cursor < seg.endFrame)
            mergedSegments.push_back(sliceCorrectionSegment(seg, cursor, seg.endFrame));
    }

    for (const auto& seg : newSegments) {
        for (const auto& write : writes) {
            if (write.startFrame >= seg.endFrame)
                break;
            if (write.endFrameExclusive <= seg.startFrame)
                continue;
            const int clipStart = std::max(seg.startFrame, write.startFrame);
            const int clipEnd = std::min(seg.endFrame, write.endFrameExclusive);
            if (clipStart >= clipEnd)
                continue;
            if (clipStart == seg.startFrame && clipEnd == seg.endFrame)
                mergedSegments.push_back(seg);
            else
                mergedSegments.push_back(sliceCorrectionSegment(seg, clipStart, clipEnd));
        }
    }

    std::sort(mergedSegments.begin(), mergedSegments.end(),
              [](const PitchCorrectionSegment& a, const PitchCorrectionSegment& b) {
                  return a.startFrame < b.startFrame;
              });
    return mergedSegments;
}

} // namespace OpenTune
