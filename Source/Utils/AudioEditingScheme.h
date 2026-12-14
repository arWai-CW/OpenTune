#pragma once

#include <algorithm>
#include <vector>

namespace OpenTune::AudioEditingScheme {

enum class Scheme
{
    CorrectedF0Primary = 0,
    NotesPrimary = 1,
    // 混合模式：OpenDyne 音符工具与画线类工具同时可用，音符升降时
    // 落在音符区间内的手绘/线锚修正段跟着一起升降。
    Mix = 2
};

struct FrameRange
{
    int startFrame = 0;
    int endFrameExclusive = 0;

    bool isValid() const noexcept
    {
        return endFrameExclusive > startFrame;
    }
};

enum class ParameterTarget
{
    None = 0,
    SelectedNotes,
    FrameSelection
};

enum class ParameterId
{
    RetuneSpeed = 0,
    VibratoDepth,
    VibratoRate,
    NoteSplit,
    FlexTune,
    Humanize
};

struct ParameterTargetContext
{
    bool hasSelectedNotes = false;
    bool hasFrameSelection = false;
};

enum class AutoTuneTarget
{
    None = 0,
    SelectedNotes,
    FrameSelection,
    WholeClip
};

struct AutoTuneTargetContext
{
    int totalFrameCount = 0;
    FrameRange selectedNotesRange;
    FrameRange selectionAreaRange;
    FrameRange f0SelectionRange;
};

struct AutoTuneDecision
{
    AutoTuneTarget target = AutoTuneTarget::None;
    FrameRange range;
};

enum class ParameterEditStatus
{
    NoTarget = 0,
    Applied,
    Failed
};

struct ParameterEditResult
{
    ParameterEditStatus status = ParameterEditStatus::NoTarget;
    bool changed = false;
};

// 音符工具面活跃（音符编辑、Pitch Grid、SNAP、OpenDyne 快捷键域）：
// OpenDyne 与 Mix 都成立——Mix 保留了旧「OpenDyne + mix 开关」的全部音符行为。
inline bool usesNotesPrimaryScheme(Scheme scheme) noexcept
{
    return scheme == Scheme::NotesPrimary || scheme == Scheme::Mix;
}

// 画线类工具（DrawNote / LineAnchor）可用：OpenTune 恒可用，Mix 作为一等公民可用，
// 纯 OpenDyne 隐藏。mixEnabled 参数已随混合模式独立为平级模式而废除。
inline bool allowsTuneDrawingTools(Scheme scheme) noexcept
{
    return scheme == Scheme::CorrectedF0Primary || scheme == Scheme::Mix;
}

// 混合模式独有的行为开关：音符 pitchOffset 变化时，落在音符区间内的手绘/线锚
// 修正段跟着一起升降。未来「移动式参考轨修音」复用同一组平移原语，但不经过此开关。
inline bool followsManualSegmentsWithNotePitch(Scheme scheme) noexcept
{
    return scheme == Scheme::Mix;
}

inline bool isEditableVoicedFrame(float frequencyHz) noexcept
{
    return frequencyHz > 0.0f;
}

inline FrameRange clampFrameRange(FrameRange range, int totalFrameCount) noexcept
{
    range.startFrame = std::clamp(range.startFrame, 0, totalFrameCount);
    range.endFrameExclusive = std::clamp(range.endFrameExclusive, 0, totalFrameCount);
    if (range.endFrameExclusive < range.startFrame) {
        range.endFrameExclusive = range.startFrame;
    }
    return range;
}

inline bool canEditFrame(Scheme scheme, const std::vector<float>& originalF0, int frameIndex) noexcept
{
    static_cast<void>(scheme);
    if (frameIndex < 0 || frameIndex >= static_cast<int>(originalF0.size())) {
        return false;
    }

    // A frame without extracted OriginalF0 is UV in both editing schemes. It
    // must not receive a new CorrectedF0 segment after an erase operation.
    return isEditableVoicedFrame(originalF0[static_cast<std::size_t>(frameIndex)]);
}

inline FrameRange trimFrameRangeToEditableBounds(Scheme scheme,
                                                 const std::vector<float>& originalF0,
                                                 FrameRange requestedRange) noexcept
{
    auto trimmedRange = clampFrameRange(requestedRange, static_cast<int>(originalF0.size()));
    if (!trimmedRange.isValid() || !usesNotesPrimaryScheme(scheme)) {
        return trimmedRange;
    }

    while (trimmedRange.startFrame < trimmedRange.endFrameExclusive
           && !canEditFrame(scheme, originalF0, trimmedRange.startFrame)) {
        ++trimmedRange.startFrame;
    }

    while (trimmedRange.endFrameExclusive > trimmedRange.startFrame
           && !canEditFrame(scheme, originalF0, trimmedRange.endFrameExclusive - 1)) {
        --trimmedRange.endFrameExclusive;
    }

    return trimmedRange;
}

inline bool shouldSelectNotesForEditedFrameRange(Scheme scheme) noexcept
{
    return usesNotesPrimaryScheme(scheme);
}

inline bool allowsLineAnchorSegmentSelection(Scheme scheme) noexcept
{
    return !usesNotesPrimaryScheme(scheme);
}

inline ParameterTarget resolveParameterTarget(const ParameterTargetContext& context) noexcept
{
    if (context.hasSelectedNotes) {
        return ParameterTarget::SelectedNotes;
    }

    if (context.hasFrameSelection) {
        return ParameterTarget::FrameSelection;
    }

    return ParameterTarget::None;
}

inline AutoTuneDecision resolveAutoTuneRange(const AutoTuneTargetContext& context) noexcept
{
    auto tryResolve = [](AutoTuneTarget target, const FrameRange& range) -> AutoTuneDecision {
        if (!range.isValid()) return AutoTuneDecision{};
        return AutoTuneDecision{target, range};
    };

    if (auto d = tryResolve(AutoTuneTarget::FrameSelection, context.selectionAreaRange); d.target != AutoTuneTarget::None)
        return d;

    if (auto d = tryResolve(AutoTuneTarget::FrameSelection, context.f0SelectionRange); d.target != AutoTuneTarget::None)
        return d;

    if (auto d = tryResolve(AutoTuneTarget::SelectedNotes, context.selectedNotesRange); d.target != AutoTuneTarget::None)
        return d;

    if (context.totalFrameCount <= 0)
        return AutoTuneDecision{};

    return AutoTuneDecision{AutoTuneTarget::WholeClip, FrameRange{0, context.totalFrameCount}};
}

} // namespace OpenTune::AudioEditingScheme
