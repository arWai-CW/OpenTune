#pragma once

#include "TimeGrid.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace OpenTune {

class PitchCurveSnapshot;

struct TimeGridHandleMove {
    std::uint64_t handleId = 0;
    double outputSeconds = 0.0;
};

std::shared_ptr<const TimeGridSnapshot> planTimeGridDrag(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    uint64_t draggedHandleId,
    double dragStartOutputSeconds,
    double newOutputSeconds,
    uint64_t selectedHandleId,
    const std::vector<uint64_t>& additionalSelectedIds,
    bool snapDisabled,
    bool& validationRejected,
    const PitchCurveSnapshot* pitch = nullptr);

std::shared_ptr<const TimeGridSnapshot> planTimeGridMoves(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    const std::vector<TimeGridHandleMove>& moves,
    const PitchCurveSnapshot* pitch = nullptr);

std::shared_ptr<const TimeGridSnapshot> planTimeGridMoveFromTrim(
    const std::shared_ptr<const TimeGridSnapshot>& original, std::uint64_t handleId,
    double trimSourceSeconds, double targetSecondsFromTrim, const PitchCurveSnapshot* pitch = nullptr);

std::shared_ptr<const TimeGridSnapshot> planTimeGridReset(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    std::optional<juce::Range<double>> clipRange = std::nullopt);

std::shared_ptr<const TimeGridSnapshot> planNoteBoundaryReset(
    const std::shared_ptr<const TimeGridSnapshot>& original, const std::vector<double>& noteEdges,
    const std::vector<double>& retainedEdges);

enum class TimeGridInsertStatus {
    Inserted,
    InvalidTime,
    InvalidGrid,
    OutputSpacing,
    SourceSpacing,
    OutsideRange,
    ValidationRejected
};

struct TimeGridInsertResult {
    TimeGridInsertStatus status{TimeGridInsertStatus::InvalidGrid};
    std::shared_ptr<const TimeGridSnapshot> snapshot;
    uint64_t insertedHandleId{0};
};

TimeGridInsertResult planTimeGridInsert(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    double clickedOutputSeconds);

struct NoteBoundaryDragPlan {
    std::shared_ptr<const TimeGridSnapshot> grid;
    uint64_t handleId = 0;
    double outputSeconds = 0.0;
};

NoteBoundaryDragPlan planNoteBoundaryDrag(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    double edgeSourceSeconds, double leftPinSourceSeconds, double rightPinSourceSeconds);

enum class TimeGridDeleteStatus {
    Deleted,
    NotFound,
    Endpoint,
    ValidationRejected
};

struct TimeGridDeleteResult {
    TimeGridDeleteStatus status{TimeGridDeleteStatus::NotFound};
    std::shared_ptr<const TimeGridSnapshot> snapshot;
};

TimeGridDeleteResult planTimeGridDelete(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    uint64_t selectedHandleId);

struct TimeGridDeleteManyResult {
    TimeGridDeleteStatus status{TimeGridDeleteStatus::NotFound};
    std::shared_ptr<const TimeGridSnapshot> snapshot;
    std::vector<uint64_t> deletedHandleIds;
};

// 批量刪除規劃：一次性移除所有匹配的非端點 handle，
// 並透過 makeFromHandles 驗證所有 TimeGrid 不變量。
// 端點與未知 ID 會被跳過；若沒有任何可刪除的 handle，
// status 視情況回傳 Endpoint（有命中端點）或 NotFound。
TimeGridDeleteManyResult planTimeGridDeleteMany(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    const std::vector<uint64_t>& handleIds);

std::shared_ptr<const TimeGridSnapshot> planTimeGridDeleteAll(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    std::optional<juce::Range<double>> clipRange = std::nullopt);

} // namespace OpenTune
