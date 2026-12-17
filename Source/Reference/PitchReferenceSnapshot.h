#pragma once

#include "Utils/ContentTimelineProjection.h"
#include "Utils/Note.h"
#include "Utils/PitchCurve.h"
#include "Utils/TimeGrid.h"

namespace OpenTune {

struct PitchReferenceSnapshot
{
    ContentTimelineProjection projection;
    std::shared_ptr<const TimeGridSnapshot> timeGrid;
    std::shared_ptr<const PitchCurveSnapshot> curve;
    float originalPitchRatio = 1.0f;
    std::vector<Note> notes;
    bool leadPitchPending = false;

    static bool hasUsableLeadPitch(const std::shared_ptr<const PitchCurveSnapshot>& isolatedPitch)
    {
        return isolatedPitch != nullptr && !isolatedPitch->isEmpty();
    }

    void useIsolatedLeadPitch(const std::shared_ptr<const PitchCurveSnapshot>& isolatedPitch)
    {
        leadPitchPending = !hasUsableLeadPitch(isolatedPitch);
        curve = leadPitchPending ? nullptr : isolatedPitch;
    }

    bool operator==(const PitchReferenceSnapshot& other) const noexcept
    {
        if (!(timeGrid == other.timeGrid && curve == other.curve
            && originalPitchRatio == other.originalPitchRatio
            && leadPitchPending == other.leadPitchPending
            && projection.timelineStartSeconds == other.projection.timelineStartSeconds
            && projection.timelineDurationSeconds == other.projection.timelineDurationSeconds
            && projection.contentStartSeconds == other.projection.contentStartSeconds
            && projection.contentDurationSeconds == other.projection.contentDurationSeconds)
            || notes.size() != other.notes.size())
            return false;
        for (size_t i = 0; i < notes.size(); ++i) {
            if (notes[i].startTime != other.notes[i].startTime
                || notes[i].endTime != other.notes[i].endTime
                || notes[i].pitch != other.notes[i].pitch
                || notes[i].pitchOffset != other.notes[i].pitchOffset)
                return false;
        }
        return true;
    }
};

std::vector<Note> projectStoredPitchReferenceNotes(const PitchReferenceSnapshot& reference,
                                                 const std::vector<Note>& storedNotes);
std::vector<Note> segmentPitchReferenceNotes(const PitchCurveSnapshot& curve, float originalPitchRatio);

struct PitchReferenceCorrection
{
    std::vector<PitchCorrectionSegment> segments;
    bool hasClipOverlap = false;
    bool hasVoicedOverlap = false;
};

PitchReferenceCorrection planPitchReferenceCorrection(
    const PitchReferenceSnapshot& target,
    const std::vector<PitchReferenceSnapshot>& references,
    const std::vector<F0FrameRange>& ranges);

// ── 移動式跟參考軌修音（Move Tune） ─────────────────────────────────
// 不畫死線，而是對每個與參考軌有聲重疊的音符，以最小二乘最佳化三個音符級
// 參數，讓 NoteBased 重建曲線盡量逼近參考軌線條：
//   pitchOffset      — 移動音高（半音），對齊中心音高，保留歌手音色
//   retuneSpeed      — 音高調製（ToolId::PitchModulation 修改的欄位）：
//                      applyCorrectionToRanges 中 mixRetune 的強度，
//                      殘差 (dev) 以 (1 - retuneSpeed) 縮放，壓平/保留顫音
//   pitchDriftScale  — 音高飄移（ToolId::PitchDrift 修改的欄位）：
//                      只縮放 Hann FIR 零相位低頻漂移分量 d(t)
struct MoveTuneNotePlan
{
    size_t noteIndex = 0;            // target.notes 內的索引
    float pitchOffset = 0.0f;        // 最佳化後的音高偏移（半音）
    float retuneSpeed = 0.0f;        // 最佳化後的調製量 [0,1]（已解析為顯式值）
    float pitchDriftScale = 1.0f;    // 最佳化後的漂移縮放 [0,2]
    float deltaSemitones = 0.0f;     // pitchOffset 相對原值的變化，供整合層平移既有手畫段
    F0FrameRange frames{};           // 音符幀體（target 曲線幀域）
    bool changed = false;            // 參數相對原值是否有實質變化
};

struct PitchReferenceNoteCorrection
{
    std::vector<Note> notes;              // 全量音符（未中最佳化的音符保持原值）
    std::vector<MoveTuneNotePlan> plans;  // 只有實際變化的音符
    bool hasClipOverlap = false;
    bool hasVoicedOverlap = false;
};

// 對 selection 範圍（幀域，空 = 整曲）內每個與參考軌有聲重疊的音符做
// 移動式修音規劃。retuneSpeedDefault 是全域 Retune Speed 旋鈕值，用於解析
// note.retuneSpeed < 0（跟隨全域）的基線。
PitchReferenceNoteCorrection planPitchReferenceNoteCorrection(
    const PitchReferenceSnapshot& target,
    const std::vector<PitchReferenceSnapshot>& references,
    const std::vector<F0FrameRange>& ranges,
    float retuneSpeedDefault,
    const std::vector<int>& selectedNoteIndices = {});

} // namespace OpenTune
