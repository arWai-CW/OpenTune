#pragma once
#include "AudioSource.h"
#include "../Utils/SourceWindow.h"
#include "../Content/ContentKey.h"
#include "../Content/ContentState.h"
#include "../Content/EditableContentSnapshot.h"
#include "../Content/NoteIndex.h"
#include "../Content/OriginalF0InputStamp.h"
#include <juce_audio_processors/juce_audio_processors.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace OpenTune {

enum class AudioModificationBirthState
{
    Empty,
    WaitingForSource,
    Materializing,
    Ready,
    Failed
};

struct AudioModification
{
    juce::ARAAudioModification* audioModification{nullptr};
    juce::String persistentId;
    uint64_t wrapperGeneration{0};
    // Per ARA2 spec: AudioSource identity binding is part of content.sourceWindow,
    // not wrapper-level field. Single source of truth for ARA source association.
    ContentKey contentIdentity;
    uint64_t birthRevision{0};
    AudioModificationBirthState birthState{AudioModificationBirthState::Empty};
    // 内容所有权
    std::optional<ContentState> content;
    std::optional<OriginalF0InputStamp> originalF0InputStamp;
    std::optional<bool> referenceHarmony;
    // 跨权限/undo 中断或 F0-only 恢复期间保留 F0 欠账的继续标记；仅完整 birth
    // 进入 Extracting、F0 完成/失败、clearOriginalAnalysis（含内容/形状失效）时清零。
    bool analysisContinuationPending{false};
    // 本輪分析是否由使用者顯式觸發（重新分析 / Read）。sticky：只在
    // commitF0Completion 落地時清除，內部的 continuation re-birth 不清除，
    // 讓編輯器重開後仍能識別「使用者正在等這次分析的進度」並恢復百分比遮罩。
    bool analysisUserInitiated{false};
    bool noteTopologyInitPending{false};
    // document controller rebind recovery：每個 modification 只比對一次備份
    // 分析證據；restore 還原內容時重置，以便以還原後的狀態重新判決。
    bool backupAnalysisEvidenceChecked{false};

    // 身份更新
    void updateIdentity(juce::ARAAudioModification* modification);
    // 绑定父源对象并让存档声明的源的别名跟随 live 别名；源形状尚未就绪时
    // 内容保持缺席，由下一次 source 属性更新重试。
    void attachSource(const AudioSource& source);
    void revokeAnalysisReception() noexcept;
    // 权限/undo 挂起接收：保留“F0 仍欠账”的继续标记，供重新授权后继续分析。
    void suspendAnalysisReception() noexcept;
    void clearOriginalAnalysis();
    /** Restores archived content in place (content replacement): drops caches keyed on the old content. */
    void adoptRestoredContent(ContentState restored);
    void registerNoteTopologyInitialization(bool notesPrimary) noexcept;
    bool hasReadyOriginalF0() const;
    bool isRenderable() const noexcept;

    // 内容辅助
    bool hasContentState() const noexcept { return content.has_value(); }
    std::shared_ptr<const EditableContentSnapshot> snapshotContent() const;

    // 内容生命周期
    ContentKey contentKey() const noexcept;

public:
    // 编辑入口：一次提交同时应用音符/曲线并推高对应 revision；contentRevision 每次提交只 +1。
    void applyContent(std::optional<std::vector<Note>> notes, std::shared_ptr<PitchCurve> curve);
    // 替换唯一音量包络，并同步 Note::outputGainDb 派生值。
    void applyVolumeEnvelope(const AutomationLane& envelope);
    static bool supportsTimeGrid(const TimeGridSnapshot& grid, const SourceWindow& sourceWindow);
    bool applyTimeGrid(std::shared_ptr<const TimeGridSnapshot> grid);
    bool applyPitchShiftState(const PitchShiftEditState& state);
    void applyDetectedKey(const DetectedKey& key);
    void applyOriginalF0(std::shared_ptr<PitchCurve> curve);
    void submitSilentGaps(std::vector<SilentGap> gaps);
    void applyOriginalF0State(OriginalF0State state);
    void applyOriginalF0FailureReason(std::string reason);

    mutable NoteIndexCache noteIndexCache_;
};

} // namespace OpenTune
