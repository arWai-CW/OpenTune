#include "TimeGridEdit.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

namespace OpenTune {

namespace {

struct DragGap {
    double minimum;
    double maximum;
};

DragGap dragGap(const TimeHandle& left, const TimeHandle& right, bool snapDisabled)
{
    if (left.kind == HandleKind::NoteBoundary || right.kind == HandleKind::NoteBoundary) {
        const double span = right.source_seconds - left.source_seconds;
        return {span * TimeGridSnapshot::kMinStretchRatio, span * TimeGridSnapshot::kMaxStretchRatio};
    }
    return {snapDisabled ? 0.0 : TimeGridSnapshot::kMinOutputSpacingSeconds,
            std::numeric_limits<double>::infinity()};
}

}

std::shared_ptr<const TimeGridSnapshot> planTimeGridDrag(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    uint64_t draggedHandleId,
    double dragStartOutputSeconds,
    double newOutputSeconds,
    uint64_t selectedHandleId,
    const std::vector<uint64_t>& additionalSelectedIds,
    bool snapDisabled,
    bool& validationRejected)
{
    validationRejected = false;
    if (original == nullptr)
        return nullptr;

    const auto& originalHandles = original->handles();
    int draggedIndex = -1;
    for (int i = 0; i < static_cast<int>(originalHandles.size()); ++i) {
        if (originalHandles[static_cast<size_t>(i)].id == draggedHandleId) {
            draggedIndex = i;
            break;
        }
    }
    if (draggedIndex <= 0 || draggedIndex >= static_cast<int>(originalHandles.size()) - 1)
        return nullptr;

    const auto isSelected = [selectedHandleId, &additionalSelectedIds](uint64_t id) {
        return id != 0 && (id == selectedHandleId
            || std::find(additionalSelectedIds.begin(), additionalSelectedIds.end(), id)
                != additionalSelectedIds.end());
    };
    const bool draggedHandleSelected = isSelected(draggedHandleId);
    const bool isGroupDrag = !additionalSelectedIds.empty() && draggedHandleSelected;
    const auto moves = [&](size_t index) {
        return !originalHandles[index].isEndpoint()
            && (isGroupDrag ? isSelected(originalHandles[index].id)
                            : index == static_cast<size_t>(draggedIndex));
    };
    const auto gapAt = [&](size_t right) {
        return dragGap(originalHandles[right - 1], originalHandles[right], snapDisabled);
    };
    auto newHandles = originalHandles;
    for (size_t i = 1; i + 1 < originalHandles.size();) {
        if (!moves(i)) {
            ++i;
            continue;
        }
        const size_t first = i++;
        while (i + 1 < originalHandles.size() && moves(i)) {
            const auto gap = gapAt(i);
            const double existing = originalHandles[i].output_seconds - originalHandles[i - 1].output_seconds;
            if (existing < gap.minimum - 1e-9 || existing > gap.maximum + 1e-9)
                return nullptr;
            ++i;
        }
        const auto leftGap = gapAt(first);
        const auto rightGap = gapAt(i);
        const double left = originalHandles[first - 1].output_seconds;
        const double right = originalHandles[i].output_seconds;
        const double start = originalHandles[first].output_seconds;
        const double end = originalHandles[i - 1].output_seconds;
        const double lower = std::max(left + leftGap.minimum - start, right - rightGap.maximum - end);
        const double upper = std::min(left + leftGap.maximum - start, right - rightGap.minimum - end);
        if (lower > upper)
            return nullptr;
        const double delta = juce::jlimit(lower, upper, newOutputSeconds - dragStartOutputSeconds);
        for (size_t j = first; j < i; ++j)
            newHandles[j].output_seconds += delta;
    }

    auto snapshot = TimeGridSnapshot::makeFromHandles(std::move(newHandles));
    validationRejected = snapshot == nullptr;
    return snapshot;
}

std::shared_ptr<const TimeGridSnapshot> planTimeGridMoves(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    const std::vector<TimeGridHandleMove>& moves)
{
    if (original == nullptr)
        return nullptr;
    const auto& handles = original->handles();
    std::vector<double> outputs;
    outputs.reserve(handles.size());
    for (const auto& handle : handles)
        outputs.push_back(handle.output_seconds);

    std::vector<std::pair<std::size_t, double>> requested;
    for (const auto& move : moves)
        for (std::size_t i = 1; i + 1 < handles.size(); ++i)
            if (handles[i].id == move.handleId) {
                requested.emplace_back(i, move.outputSeconds);
                break;
            }
    if (requested.empty())
        return nullptr;

    if (requested.size() == 1) {
        const auto [index, output] = requested.front();
        bool validationRejected = false;
        const auto moved = planTimeGridDrag(
            original, handles[index].id, handles[index].output_seconds, output,
            handles[index].id, {}, false, validationRejected);
        if (moved == nullptr)
            return nullptr;
        for (std::size_t i = 0; i < handles.size(); ++i)
            if (moved->handles()[i].output_seconds != outputs[i])
                return moved;
        return nullptr;
    }

    auto targets = outputs;
    for (const auto& [index, output] : requested)
        targets[index] = output;
    auto limited = targets;
    for (const auto& [index, output] : requested) {
        juce::ignoreUnused(output);
        const double lower = targets[index - 1] + TimeGridSnapshot::kMinOutputSpacingSeconds;
        const double upper = targets[index + 1] - TimeGridSnapshot::kMinOutputSpacingSeconds;
        if (lower <= upper)
            limited[index] = juce::jlimit(lower, upper, targets[index]);
    }
    for (std::size_t i = 1; i + 1 < limited.size(); ++i) {
        const double lower = limited[i - 1] + TimeGridSnapshot::kMinOutputSpacingSeconds;
        const double upper = limited[i + 1] - TimeGridSnapshot::kMinOutputSpacingSeconds;
        if (lower > upper)
            return nullptr;
        limited[i] = juce::jlimit(lower, upper, limited[i]);
    }

    std::vector<TimeHandle> next(handles.begin(), handles.end());
    bool changed = false;
    for (std::size_t i = 0; i < next.size(); ++i) {
        changed = changed || limited[i] != outputs[i];
        next[i].output_seconds = limited[i];
    }
    return changed ? TimeGridSnapshot::makeFromHandles(std::move(next)) : nullptr;
}

std::shared_ptr<const TimeGridSnapshot> planTimeGridReset(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    std::optional<juce::Range<double>> clipRange)
{
    if (original == nullptr || original->isIdentity())
        return nullptr;

    auto handles = original->handles();
    if (!clipRange) {
        for (auto& handle : handles)
            handle.output_seconds = handle.source_seconds;
        return TimeGridSnapshot::makeFromHandles(std::move(handles));
    }

    const auto isInClip = [&](const TimeHandle& handle) {
        return !handle.isEndpoint() && (clipRange->contains(handle.source_seconds)
                                       || clipRange->contains(handle.output_seconds));
    };
    bool changed = false;
    for (size_t i = 1; i + 1 < handles.size();) {
        if (!isInClip(handles[i])) {
            ++i;
            continue;
        }
        const auto first = i;
        do {
            ++i;
        } while (isInClip(handles[i]));

        const auto& left = handles[first - 1];
        const auto& right = handles[i];
        for (auto j = first; j < i; ++j) {
            auto& handle = handles[j];
            const auto fromLeft = handle.source_seconds - left.source_seconds;
            const auto toRight = right.source_seconds - handle.source_seconds;
            const auto lower = std::max(left.output_seconds + TimeGridSnapshot::kMinStretchRatio * fromLeft,
                                        right.output_seconds - TimeGridSnapshot::kMaxStretchRatio * toRight);
            const auto upper = std::min(left.output_seconds + TimeGridSnapshot::kMaxStretchRatio * fromLeft,
                                        right.output_seconds - TimeGridSnapshot::kMinStretchRatio * toRight);
            const auto output = std::min(upper, std::max(lower, handle.source_seconds));
            changed |= output != handle.output_seconds;
            handle.output_seconds = output;
        }
    }

    if (!changed)
        return nullptr;

    if (std::adjacent_find(handles.begin(), handles.end(),
            [](const auto& left, const auto& right) {
                return !TimeGridSnapshot::supportsStretchRatio(
                    right.source_seconds - left.source_seconds,
                    right.output_seconds - left.output_seconds);
            }) != handles.end())
        return nullptr;

    return TimeGridSnapshot::makeFromHandles(std::move(handles));
}

std::shared_ptr<const TimeGridSnapshot> planNoteBoundaryReset(
    const std::shared_ptr<const TimeGridSnapshot>& original, const std::vector<double>& noteEdges,
    const std::vector<double>& retainedEdges)
{
    if (original == nullptr || noteEdges.empty())
        return nullptr;

    auto handles = original->handles();
    const auto removed = std::remove_if(handles.begin(), handles.end(), [&](const auto& handle) {
        const auto atEdge = [&](double edge) { return std::abs(handle.source_seconds - edge) <= 1e-9; };
        return handle.kind == HandleKind::NoteBoundary && std::any_of(noteEdges.begin(), noteEdges.end(), atEdge)
            && std::none_of(retainedEdges.begin(), retainedEdges.end(), atEdge);
    });
    if (removed == handles.end())
        return nullptr;
    handles.erase(removed, handles.end());
    return TimeGridSnapshot::makeFromHandles(std::move(handles));
}

TimeGridInsertResult planTimeGridInsert(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    double clickedOutputSeconds)
{
    TimeGridInsertResult result;
    if (clickedOutputSeconds <= 0.0) {
        result.status = TimeGridInsertStatus::InvalidTime;
        return result;
    }
    if (original == nullptr) {
        result.status = TimeGridInsertStatus::InvalidGrid;
        return result;
    }

    const auto& handles = original->handles();
    if (handles.size() < 2) {
        result.status = TimeGridInsertStatus::InvalidGrid;
        return result;
    }

    const double clickedSourceSeconds = original->tauInverse(clickedOutputSeconds);
    for (const auto& handle : handles) {
        if (std::abs(handle.output_seconds - clickedOutputSeconds)
            < TimeGridSnapshot::kMinOutputSpacingSeconds) {
            result.status = TimeGridInsertStatus::OutputSpacing;
            return result;
        }
        const TimeHandle candidate{0, clickedSourceSeconds, clickedOutputSeconds, HandleKind::UserAdded};
        const bool sourceSpacingValid = handle.source_seconds < clickedSourceSeconds
            ? TimeGridSnapshot::hasMinimumSourceSpacing(handle, candidate)
            : TimeGridSnapshot::hasMinimumSourceSpacing(candidate, handle);
        if (!sourceSpacingValid) {
            result.status = TimeGridInsertStatus::SourceSpacing;
            return result;
        }
    }

    size_t insertIndex = handles.size();
    for (size_t i = 0; i + 1 < handles.size(); ++i) {
        if (handles[i].output_seconds < clickedOutputSeconds
            && clickedOutputSeconds < handles[i + 1].output_seconds) {
            insertIndex = i + 1;
            break;
        }
    }
    if (insertIndex == handles.size()) {
        result.status = TimeGridInsertStatus::OutsideRange;
        return result;
    }

    std::vector<TimeHandle> newHandles(handles.begin(), handles.end());
    uint64_t maxId = 0;
    for (const auto& handle : newHandles)
        maxId = std::max(maxId, handle.id);

    TimeHandle insertedHandle;
    insertedHandle.id = maxId + 1;
    insertedHandle.source_seconds = clickedSourceSeconds;
    insertedHandle.output_seconds = clickedOutputSeconds;
    insertedHandle.kind = HandleKind::UserAdded;
    newHandles.insert(newHandles.begin() + static_cast<std::ptrdiff_t>(insertIndex), insertedHandle);

    result.snapshot = TimeGridSnapshot::makeFromHandles(std::move(newHandles));
    if (result.snapshot == nullptr) {
        result.status = TimeGridInsertStatus::ValidationRejected;
        return result;
    }

    result.status = TimeGridInsertStatus::Inserted;
    result.insertedHandleId = insertedHandle.id;
    return result;
}

NoteBoundaryDragPlan planNoteBoundaryDrag(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    double edgeSourceSeconds, double leftPinSourceSeconds, double rightPinSourceSeconds)
{
    if (!original || original->empty() || !std::isfinite(leftPinSourceSeconds)
        || !std::isfinite(rightPinSourceSeconds)
        || leftPinSourceSeconds < 0.0 || rightPinSourceSeconds > original->totalDurationSeconds()
        || !(leftPinSourceSeconds < edgeSourceSeconds && edgeSourceSeconds < rightPinSourceSeconds))
        return {};

    auto handles = original->handles();
    uint64_t nextId = 0;
    for (const auto& handle : handles)
        nextId = std::max(nextId, handle.id);

    const auto pin = [&](double source) -> uint64_t {
        constexpr double tolerance = 1e-9;
        auto at = std::lower_bound(handles.begin(), handles.end(), source,
            [](const TimeHandle& handle, double seconds) { return handle.source_seconds < seconds; });
        if (at != handles.end() && std::abs(at->source_seconds - source) <= tolerance)
            return at->id;
        if (at != handles.begin() && std::abs((at - 1)->source_seconds - source) <= tolerance)
            return (at - 1)->id;
        if (at == handles.begin() || at == handles.end() || nextId == UINT64_MAX)
            return 0;
        const TimeHandle inserted{++nextId, source, original->tauForward(source), HandleKind::NoteBoundary};
        if (!TimeGridSnapshot::hasMinimumSourceSpacing(*(at - 1), inserted)
            || !TimeGridSnapshot::hasMinimumSourceSpacing(inserted, *at))
            return 0;
        handles.insert(at, inserted);
        return inserted.id;
    };

    // An existing closer handle already bounds the affected region.
    const bool hasLeftPin = std::any_of(handles.begin(), handles.end(), [&](const auto& handle) {
        return handle.source_seconds >= leftPinSourceSeconds && handle.source_seconds < edgeSourceSeconds - 1e-9;
    });
    const bool hasRightPin = std::any_of(handles.begin(), handles.end(), [&](const auto& handle) {
        return handle.source_seconds <= rightPinSourceSeconds && handle.source_seconds > edgeSourceSeconds + 1e-9;
    });
    if ((!hasLeftPin && pin(leftPinSourceSeconds) == 0)
        || (!hasRightPin && pin(rightPinSourceSeconds) == 0))
        return {};
    const auto id = pin(edgeSourceSeconds);
    if (id == 0)
        return {};
    auto grid = TimeGridSnapshot::makeFromHandles(std::move(handles));
    return grid ? NoteBoundaryDragPlan{std::move(grid), id, original->tauForward(edgeSourceSeconds)}
                : NoteBoundaryDragPlan{};
}

TimeGridDeleteResult planTimeGridDelete(
    const std::shared_ptr<const TimeGridSnapshot>& original,
    uint64_t selectedHandleId)
{
    TimeGridDeleteResult result;
    if (original == nullptr)
        return result;

    const auto& handles = original->handles();
    int targetIndex = -1;
    for (int i = 0; i < static_cast<int>(handles.size()); ++i) {
        if (handles[static_cast<size_t>(i)].id == selectedHandleId) {
            targetIndex = i;
            break;
        }
    }
    if (targetIndex == -1)
        return result;
    if (targetIndex <= 0 || targetIndex >= static_cast<int>(handles.size()) - 1
        || handles[static_cast<size_t>(targetIndex)].isEndpoint()) {
        result.status = TimeGridDeleteStatus::Endpoint;
        return result;
    }

    std::vector<TimeHandle> newHandles(handles.begin(), handles.end());
    newHandles.erase(newHandles.begin() + targetIndex);
    result.snapshot = TimeGridSnapshot::makeFromHandles(std::move(newHandles));
    if (result.snapshot == nullptr) {
        result.status = TimeGridDeleteStatus::ValidationRejected;
        return result;
    }

    result.status = TimeGridDeleteStatus::Deleted;
    return result;
}

} // namespace OpenTune
