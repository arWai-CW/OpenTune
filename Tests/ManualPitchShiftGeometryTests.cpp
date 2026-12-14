/**
 * 手画线跟随音符升降的几何原语测试（ContentPatchGeometry.h）。
 *
 * 覆盖：collectNotePitchShiftSpans 的配对规则、shiftManualCorrectionSegments 的
 * 跨界切分、频率倍率、无声帧保留、非手工段原样通过、边界相邻性（供 undo 重接合并）。
 */
#include "Content/ContentPatchGeometry.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using namespace OpenTune;

bool near(float actual, float expected, float tolerance = 0.01f)
{
    return std::abs(actual - expected) <= tolerance * std::max(1.0f, std::abs(expected));
}

bool nearD(double actual, double expected, double tolerance = 1.0e-9)
{
    return std::abs(actual - expected) <= tolerance;
}

Note makeNote(double startTime, double endTime, float pitch, float pitchOffset)
{
    Note note;
    note.startTime = startTime;
    note.endTime = endTime;
    note.pitch = pitch;
    note.originalPitch = pitch;
    note.pitchOffset = pitchOffset;
    return note;
}

PitchCorrectionSegment makeManualSegment(int startFrame, int endFrame,
                                         const std::vector<float>& f0,
                                         PitchCorrectionSegment::Source source)
{
    PitchCorrectionSegment segment;
    segment.startFrame = startFrame;
    segment.endFrame = endFrame;
    segment.f0Data = f0;
    segment.baseF0Data = f0;
    segment.source = source;
    return segment;
}

// 标准时间线：44100 Hz / hop 512 → 每帧约 11.6 ms。
F0Timeline makeTimeline(int frameCount)
{
    return F0Timeline(512, 44100.0, frameCount);
}

bool checkSpanCollection()
{
    const auto timeline = makeTimeline(200);
    auto before = std::vector<Note>{
        makeNote(0.0, 0.5, 220.0f, 0.0f),
        makeNote(0.5, 1.0, 330.0f, 1.0f),
    };
    auto after = before;
    after[0].pitchOffset = 2.0f;  // +2 半音
    // after[1] 不变。

    const auto spans = collectNotePitchShiftSpans(before, after, timeline);
    if (spans.size() != 1 || !nearD(spans[0].deltaSemitones, 2.0))
        return false;

    // 帧区必须落在第一个音符的帧体内。
    const auto body = noteFrameBody(after[0], timeline);
    if (spans[0].startFrame != body.startFrame || spans[0].endFrameExclusive != body.endFrameExclusive)
        return false;

    // 时间边界变化（移动/缩放）不产生 span。
    auto moved = before;
    moved[0].pitchOffset = 2.0f;
    moved[0].endTime += 0.1;
    if (!collectNotePitchShiftSpans(before, moved, timeline).empty())
        return false;

    // 拓扑变化（数量不同）不产生 span。
    auto fewer = after;
    fewer.pop_back();
    if (!collectNotePitchShiftSpans(before, fewer, timeline).empty())
        return false;

    // 微小 delta（拖拽经过零点的浮点噪声）不产生 span。
    auto tiny = before;
    tiny[0].pitchOffset = 5.0e-4f;
    if (!collectNotePitchShiftSpans(before, tiny, timeline).empty())
        return false;

    return true;
}

bool checkShiftInsideNoteBody()
{
    // 音符帧体 [0, 43)（0.5 秒 / 11.6ms ≈ 43 帧），+12 半音 → 频率翻倍。
    const auto timeline = makeTimeline(200);
    auto before = std::vector<Note>{ makeNote(0.0, 0.5, 220.0f, 0.0f) };
    auto after = before;
    after[0].pitchOffset = 12.0f;
    const auto spans = collectNotePitchShiftSpans(before, after, timeline);
    if (spans.size() != 1)
        return false;

    const std::vector<float> f0(43, 100.0f);
    const auto segments = std::vector<PitchCorrectionSegment>{
        makeManualSegment(0, 43, f0, PitchCorrectionSegment::Source::HandDraw),
    };
    const auto shifted = shiftManualCorrectionSegments(segments, spans);
    if (shifted.size() != 1)
        return false;
    const auto& piece = shifted[0];
    if (piece.startFrame != 0 || piece.endFrame != 43 || piece.f0Data.size() != 43)
        return false;
    for (std::size_t i = 0; i < piece.f0Data.size(); ++i) {
        if (!near(piece.f0Data[i], 200.0f))
            return false;
        if (piece.baseF0Data.size() != piece.f0Data.size() || !near(piece.baseF0Data[i], 200.0f))
            return false;
    }
    return true;
}

bool checkShiftSplitsCrossingSegment()
{
    // 手工段 [0, 86) 跨过两个音符：第一个音符 [0, 43) +12 半音，第二个音符区间不动。
    const auto timeline = makeTimeline(200);
    auto before = std::vector<Note>{
        makeNote(0.0, 0.5, 220.0f, 0.0f),
        makeNote(0.5, 1.0, 330.0f, 0.0f),
    };
    auto after = before;
    after[0].pitchOffset = 12.0f;
    const auto spans = collectNotePitchShiftSpans(before, after, timeline);
    if (spans.size() != 1)
        return false;
    const int boundary = spans[0].endFrameExclusive;
    if (boundary <= 0 || boundary >= 86)
        return false;

    const std::vector<float> f0(86, 100.0f);
    const auto segments = std::vector<PitchCorrectionSegment>{
        makeManualSegment(0, 86, f0, PitchCorrectionSegment::Source::LineAnchor),
    };
    const auto shifted = shiftManualCorrectionSegments(segments, spans);

    // 应切成两段：[0, boundary) 翻倍，[boundary, 86) 原样。
    if (shifted.size() != 2)
        return false;
    const auto& first = shifted[0];
    const auto& second = shifted[1];
    if (first.startFrame != 0 || first.endFrame != boundary
        || second.startFrame != boundary || second.endFrame != 86)
        return false;
    // 边界相邻（undo 重接依赖 endFrame == next.startFrame）。
    if (first.endFrame != second.startFrame)
        return false;
    for (const auto value : first.f0Data)
        if (!near(value, 200.0f))
            return false;
    for (const auto value : second.f0Data)
        if (!near(value, 100.0f))
            return false;
    return true;
}

bool checkShiftPreservesUnvoicedAndNonManual()
{
    const auto timeline = makeTimeline(200);
    auto before = std::vector<Note>{ makeNote(0.0, 0.5, 220.0f, 0.0f) };
    auto after = before;
    after[0].pitchOffset = 6.0f;
    const auto spans = collectNotePitchShiftSpans(before, after, timeline);
    if (spans.size() != 1)
        return false;
    const double ratio = std::pow(2.0, 6.0 / 12.0);

    std::vector<float> f0(43, 100.0f);
    f0[10] = 0.0f;   // 无声帧
    f0[11] = -1.0f;  // 非法值同样不缩放
    const auto manual = makeManualSegment(0, 43, f0, PitchCorrectionSegment::Source::HandDraw);

    PitchCorrectionSegment noteBased;
    noteBased.startFrame = 0;
    noteBased.endFrame = 43;
    noteBased.f0Data = std::vector<float>(43, 150.0f);
    noteBased.source = PitchCorrectionSegment::Source::NoteBased;

    const auto shifted = shiftManualCorrectionSegments({ manual, noteBased }, spans);
    if (shifted.size() != 2)
        return false;
    const auto& outManual = shifted.size() == 1 ? shifted[0] : shifted[0];
    // 手工段单段（span 覆盖全段，delta 恒定 → 无切分）。
    if (outManual.f0Data.size() != 43)
        return false;
    if (!near(outManual.f0Data[0], static_cast<float>(100.0 * ratio), 0.001f))
        return false;
    if (outManual.f0Data[10] != 0.0f || outManual.f0Data[11] != -1.0f)
        return false;

    // NoteBased 段原样通过（由后续重算负责更新）。
    const auto& outNote = shifted.back();
    if (outNote.source != PitchCorrectionSegment::Source::NoteBased || outNote.f0Data[0] != 150.0f)
        return false;
    return true;
}

bool checkShiftEmptySpansPassThrough()
{
    const auto segments = std::vector<PitchCorrectionSegment>{
        makeManualSegment(0, 10, std::vector<float>(10, 100.0f), PitchCorrectionSegment::Source::HandDraw),
    };
    const auto shifted = shiftManualCorrectionSegments(segments, {});
    return shifted.size() == 1 && shifted[0].f0Data[0] == 100.0f;
}

bool checkDescendingShift()
{
    // -12 半音 → 频率减半。
    const auto timeline = makeTimeline(200);
    auto before = std::vector<Note>{ makeNote(0.0, 0.5, 220.0f, 0.0f) };
    auto after = before;
    after[0].pitchOffset = -12.0f;
    const auto spans = collectNotePitchShiftSpans(before, after, timeline);
    if (spans.size() != 1 || !nearD(spans[0].deltaSemitones, -12.0))
        return false;
    const std::vector<float> f0(43, 200.0f);
    const auto segments = std::vector<PitchCorrectionSegment>{
        makeManualSegment(0, 43, f0, PitchCorrectionSegment::Source::LineAnchor),
    };
    const auto shifted = shiftManualCorrectionSegments(segments, spans);
    if (shifted.size() != 1)
        return false;
    for (const auto value : shifted[0].f0Data)
        if (!near(value, 100.0f))
            return false;
    return true;
}

} // namespace

int main()
{
    struct Case { const char* name; bool (*fn)(); };
    const Case cases[] = {
        { "span collection", checkSpanCollection },
        { "shift inside note body", checkShiftInsideNoteBody },
        { "split crossing segment", checkShiftSplitsCrossingSegment },
        { "unvoiced and non-manual passthrough", checkShiftPreservesUnvoicedAndNonManual },
        { "empty spans passthrough", checkShiftEmptySpansPassThrough },
        { "descending shift", checkDescendingShift },
    };
    for (const auto& c : cases) {
        if (!c.fn()) {
            std::fprintf(stderr, "FAIL: %s\n", c.name);
            return 1;
        }
    }
    std::puts("ManualPitchShiftGeometryTests: all cases passed");
    return 0;
}
