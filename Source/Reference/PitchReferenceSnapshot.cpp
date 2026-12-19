#include "PitchReferenceSnapshot.h"
#include "Content/ContentPatchGeometry.h"
#include "Utils/NoteGenerator.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace OpenTune {
namespace {

constexpr double kReferencePitchCenterWindowSeconds = 0.4;
constexpr double kReferencePitchOffsetJumpThresholdCents = 50.0;
constexpr double kReferencePitchOffsetMedianWindowSeconds = 0.12;
constexpr double kReferencePitchStabilitySlopeWindowSeconds = 0.05;
constexpr double kReferencePitchMaximumStableSlopeCentsPerSecond = 1640.0;
constexpr double kReferencePitchMinimumStableStretchSeconds = 0.08;
constexpr double kReferencePitchChangeToleranceCents = 0.5;
constexpr double kReferencePitchOctaveContinuityCents = 100.0;
constexpr double kPi = 3.14159265358979323846;

bool isVoiced(float hz)
{
    return hz > 0.0f && std::isfinite(hz);
}

double wrapOffsetCents(double cents)
{
    return cents - 1200.0 * std::floor((cents + 600.0) / 1200.0);
}

double canonicalOffsetCents(double cents)
{
    while (cents > 600.0)
        cents -= 1200.0;
    while (cents < -600.0)
        cents += 1200.0;
    if (cents == -600.0)
        return 600.0;
    return cents;
}

bool canSample(const PitchReferenceSnapshot& region)
{
    return region.projection.isValid() && region.timeGrid != nullptr && region.curve != nullptr
        && !region.curve->isEmpty() && region.curve->getHopSize() > 0
        && region.curve->getSampleRate() > 0.0;
}

float effectivePitch(const PitchReferenceSnapshot& region, int frame)
{
    float hz = 0.0f;
    region.curve->forEachEffectiveF0Span(frame, frame + 1, region.originalPitchRatio,
        [&](int, const float* data, int, float gain) { hz = *data * gain; });
    return hz;
}

} // namespace

std::vector<Note> projectStoredPitchReferenceNotes(const PitchReferenceSnapshot& reference,
                                                 const std::vector<Note>& storedNotes)
{
    auto notes = storedNotes;
    if (!canSample(reference) || notes.empty())
        return notes;

    const auto& curve = *reference.curve;
    const auto timeline = F0Timeline::forCurve(curve);
    const auto& segments = curve.getCorrectionSegments();
    if (std::none_of(segments.begin(), segments.end(), [](const auto& segment) {
            return isManualCorrectionSource(segment.source);
        }))
        return notes;

    const auto& projection = reference.projection;
    const auto& grid = *reference.timeGrid;
    const int clipStart = timeline.exclusiveFrameAt(grid.tauInverse(projection.contentStartSeconds));
    const int clipEnd = timeline.exclusiveFrameAt(
        grid.tauInverse(projection.contentStartSeconds + projection.contentDurationSeconds));

    std::vector<float> manualPitches;
    for (auto& note : notes) {
        auto body = noteFrameBody(note, timeline);
        body.startFrame = std::max(body.startFrame, clipStart);
        body.endFrameExclusive = std::min(body.endFrameExclusive, clipEnd);
        if (body.isEmpty())
            continue;
        auto segment = std::lower_bound(segments.begin(), segments.end(), body.startFrame,
            [](const auto& candidate, int frame) { return candidate.endFrame <= frame; });
        manualPitches.clear();
        for (; segment != segments.end() && segment->startFrame < body.endFrameExclusive; ++segment) {
            if (!isManualCorrectionSource(segment->source))
                continue;
            const int first = std::max(body.startFrame, segment->startFrame);
            const int end = std::min(body.endFrameExclusive, segment->endFrame);
            for (int frame = first; frame < end; ++frame) {
                const auto offset = static_cast<size_t>(frame - segment->startFrame);
                if (offset < segment->f0Data.size() && isVoiced(segment->f0Data[offset]))
                    manualPitches.push_back(segment->f0Data[offset]);
            }
        }
        if (!manualPitches.empty()) {
            const auto median = manualPitches.begin() + manualPitches.size() / 2;
            std::nth_element(manualPitches.begin(), median, manualPitches.end());
            note.pitch = *median;
            note.pitchOffset = 0.0f;
        }
    }
    return notes;
}

std::vector<Note> segmentPitchReferenceNotes(const PitchCurveSnapshot& curve, float originalPitchRatio)
{
    const auto count = static_cast<int>(curve.size());
    if (originalPitchRatio == 1.0f && !curve.hasCorrectionLayer())
        return NoteGenerator::generate(curve, 0, count);

    std::vector<float> effectivePitch(curve.size());
    curve.forEachEffectiveF0Span(0, count, originalPitchRatio,
        [&](int start, const float* values, int length, float ratio) {
            std::transform(values, values + length, effectivePitch.begin() + start,
                [ratio](float hz) { return hz * ratio; });
        });
    const PitchCurveSnapshot effectiveCurve(
        std::make_shared<const std::vector<float>>(std::move(effectivePitch)),
        curve.getOriginalEnergyRef(),
        {}, curve.getHopSize(), curve.getSampleRate(), 0, {}, curve.getOriginSeconds());
    return NoteGenerator::generate(effectiveCurve, 0, count);
}

PitchReferenceCorrection planPitchReferenceCorrection(
    const PitchReferenceSnapshot& target,
    const std::vector<PitchReferenceSnapshot>& references,
    const std::vector<F0FrameRange>& ranges)
{
    PitchReferenceCorrection result;
    if (!canSample(target))
        return result;

    struct ReferenceRegion
    {
        const PitchReferenceSnapshot& snapshot;
        F0Timeline timeline;
    };
    std::vector<ReferenceRegion> overlapping;
    const auto& placement = target.projection;
    for (const auto& reference : references) {
        const auto& refPlacement = reference.projection;
        if (!reference.leadPitchPending && canSample(reference) && halfOpenRangesOverlap(
                placement.timelineStartSeconds, placement.timelineEndSeconds(),
                refPlacement.timelineStartSeconds, refPlacement.timelineEndSeconds())) {
            overlapping.push_back({reference, F0Timeline::forCurve(*reference.curve)});
        }
    }
    if (overlapping.empty())
        return result;
    result.hasClipOverlap = true;

    const auto pitchAtTimelineTime = [&](double time) {
        for (const auto& [ref, timeline] : overlapping) {
            const auto& p = ref.projection;
            if (time < p.timelineStartSeconds || time >= p.timelineEndSeconds())
                continue;
            const double source = ref.timeGrid->tauInverse(p.projectTimelineTimeToContent(time));
            if (!(source >= timeline.originSeconds() && source < timeline.timeAtFrame(timeline.endFrameExclusive())))
                continue;
            const int frame = std::min(timeline.nearestFrameBoundary(source), timeline.endFrameExclusive() - 1);
            if (const float hz = effectivePitch(ref, frame); isVoiced(hz))
                return hz;
        }
        return 0.0f;
    };

    const F0Timeline timeline{target.curve->getHopSize(), target.curve->getSampleRate(),
                              static_cast<int>(target.curve->size())};
    const double frameSeconds = timeline.timeAtFrame(1);
    int centerWindowFrames = std::max(1, static_cast<int>(std::lround(
        kReferencePitchCenterWindowSeconds / frameSeconds)));
    if (centerWindowFrames % 2 == 0)
        ++centerWindowFrames;
    const int centerWindowRadius = centerWindowFrames / 2;
    const int stabilitySlopeRadiusFrames = std::max(1, static_cast<int>(std::ceil(
        kReferencePitchStabilitySlopeWindowSeconds / (2.0 * frameSeconds))));
    const int minimumStableStretchFrames = std::max(1, static_cast<int>(std::ceil(
        kReferencePitchMinimumStableStretchSeconds / frameSeconds)));
    int medianWindowFrames = std::max(1, static_cast<int>(std::lround(
        kReferencePitchOffsetMedianWindowSeconds / frameSeconds)));
    if (medianWindowFrames % 2 == 0)
        ++medianWindowFrames;
    const int medianWindowRadius = medianWindowFrames / 2;
    const auto& originalF0 = target.curve->getOriginalF0();

    struct RunFrame
    {
        float baseHz;
        float referenceHz;
        float offsetCents;
    };

    for (const auto& range : ranges) {
        std::vector<RunFrame> run;
        int runStartFrame = 0;
        const auto finishRun = [&] {
            if (run.empty())
                return;
            const int count = static_cast<int>(run.size());
            std::vector<bool> stableCandidate(static_cast<size_t>(count), false);
            for (int i = stabilitySlopeRadiusFrames;
                 i + stabilitySlopeRadiusFrames < count; ++i) {
                const auto slopeCentsPerSecond = [&](float leftHz, float rightHz) {
                    return std::abs(1200.0 * std::log2(
                        static_cast<double>(rightHz) / leftHz))
                        / (2.0 * stabilitySlopeRadiusFrames * frameSeconds);
                };
                const auto& left = run[static_cast<size_t>(i - stabilitySlopeRadiusFrames)];
                const auto& right = run[static_cast<size_t>(i + stabilitySlopeRadiusFrames)];
                stableCandidate[static_cast<size_t>(i)] =
                    slopeCentsPerSecond(left.baseHz, right.baseHz)
                        <= kReferencePitchMaximumStableSlopeCentsPerSecond
                    && slopeCentsPerSecond(left.referenceHz, right.referenceHz)
                        <= kReferencePitchMaximumStableSlopeCentsPerSecond;
            }

            std::vector<std::pair<int, int>> stableStretches;
            for (int i = 0; i < count;) {
                if (!stableCandidate[static_cast<size_t>(i)]) {
                    ++i;
                    continue;
                }
                const int start = i;
                while (i < count && stableCandidate[static_cast<size_t>(i)])
                    ++i;
                if (i - start >= minimumStableStretchFrames)
                    stableStretches.emplace_back(start, i);
            }

            std::vector<int> noteBoundaries;
            for (const auto& note : target.notes) {
                const int noteStart = timeline.nearestFrameBoundary(note.startTime) - runStartFrame;
                const int noteEnd = timeline.nearestFrameBoundary(note.endTime) - runStartFrame;
                if (noteStart > 0 && noteStart < count)
                    noteBoundaries.push_back(noteStart);
                if (noteEnd > 0 && noteEnd < count)
                    noteBoundaries.push_back(noteEnd);
            }
            std::sort(noteBoundaries.begin(), noteBoundaries.end());
            noteBoundaries.erase(std::unique(noteBoundaries.begin(), noteBoundaries.end()),
                                 noteBoundaries.end());

            std::vector<float> filteredOffsets(static_cast<size_t>(count), 0.0f);
            std::vector<float> stableStretchOffsets(static_cast<size_t>(count), 0.0f);
            std::vector<float> medianWindow;
            medianWindow.reserve(static_cast<size_t>(medianWindowFrames));
            for (const auto& [stretchStart, stretchEnd] : stableStretches) {
                for (int i = stretchStart; i < stretchEnd; ++i)
                    stableStretchOffsets[static_cast<size_t>(i)] = run[static_cast<size_t>(i)].offsetCents;
                for (int i = stretchStart + 1; i < stretchEnd; ++i) {
                    auto& offsetCents = stableStretchOffsets[static_cast<size_t>(i)];
                    const float previousOffsetCents = stableStretchOffsets[static_cast<size_t>(i - 1)];
                    while (offsetCents - previousOffsetCents > 600.0f)
                        offsetCents -= 1200.0f;
                    while (offsetCents - previousOffsetCents < -600.0f)
                        offsetCents += 1200.0f;
                }

                medianWindow.clear();
                for (int i = stretchStart; i < stretchEnd; ++i)
                    medianWindow.push_back(stableStretchOffsets[static_cast<size_t>(i)]);
                std::sort(medianWindow.begin(), medianWindow.end());
                const size_t stretchMiddle = medianWindow.size() / 2;
                double stretchMedian = medianWindow[stretchMiddle];
                if (medianWindow.size() % 2 == 0)
                    stretchMedian = 0.5 * (medianWindow[stretchMiddle - 1] + medianWindow[stretchMiddle]);
                const float stretchShift = static_cast<float>(
                    canonicalOffsetCents(stretchMedian) - stretchMedian);
                for (int i = stretchStart; i < stretchEnd; ++i)
                    stableStretchOffsets[static_cast<size_t>(i)] += stretchShift;

                for (int i = stretchStart; i < stretchEnd; ++i) {
                    const int radius = std::min(medianWindowRadius,
                        std::min(i - stretchStart, stretchEnd - 1 - i));
                    medianWindow.clear();
                    for (int j = i - radius; j <= i + radius; ++j)
                        medianWindow.push_back(stableStretchOffsets[static_cast<size_t>(j)]);
                    std::sort(medianWindow.begin(), medianWindow.end());
                    const size_t middle = medianWindow.size() / 2;
                    float median = medianWindow[middle];
                    if (medianWindow.size() % 2 == 0)
                        median = (medianWindow[middle - 1] + medianWindow[middle]) * 0.5f;
                    filteredOffsets[static_cast<size_t>(i)] = median;
                }
            }

            struct StableOffset
            {
                int frame;
                float cents;
                int smoothingSegment;
            };
            std::vector<StableOffset> stableOffsets;
            int smoothingSegment = 0;
            double previousStretchMedian = 0.0;
            for (size_t stretchIndex = 0; stretchIndex < stableStretches.size(); ++stretchIndex) {
                const auto [stretchStart, stretchEnd] = stableStretches[stretchIndex];
                medianWindow.clear();
                for (int frame = stretchStart; frame < stretchEnd; ++frame)
                    medianWindow.push_back(filteredOffsets[static_cast<size_t>(frame)]);
                std::sort(medianWindow.begin(), medianWindow.end());
                const size_t middle = medianWindow.size() / 2;
                double stretchMedian = medianWindow[middle];
                if (medianWindow.size() % 2 == 0)
                    stretchMedian = 0.5 * (medianWindow[middle - 1] + medianWindow[middle]);
                if (stretchIndex > 0) {
                    const int previousEnd = stableStretches[stretchIndex - 1].second;
                    const bool noteBoundary = std::any_of(noteBoundaries.begin(), noteBoundaries.end(),
                        [previousEnd, stretchStart](int boundary) {
                            return boundary > previousEnd - 1 && boundary <= stretchStart;
                        });
                    const double previousOffset = filteredOffsets[static_cast<size_t>(previousEnd - 1)];
                    const double nextOffset = filteredOffsets[static_cast<size_t>(stretchStart)];
                    const double wrappedJump = wrapOffsetCents(nextOffset - previousOffset);
                    const double stretchShift = std::round(
                        (previousStretchMedian - stretchMedian) / 1200.0) * 1200.0;
                    const double wrappedMedianJump = wrapOffsetCents(
                        stretchMedian - previousStretchMedian);
                    const bool canShift = std::abs(wrappedMedianJump)
                            <= kReferencePitchOctaveContinuityCents
                        && std::abs(stretchMedian + stretchShift) <= 700.0;
                    if (canShift) {
                        for (int frame = stretchStart; frame < stretchEnd; ++frame)
                            filteredOffsets[static_cast<size_t>(frame)] += static_cast<float>(stretchShift);
                        stretchMedian += stretchShift;
                    }
                    const bool shiftRefused = std::abs(wrappedJump)
                        <= kReferencePitchOffsetJumpThresholdCents && !canShift;
                    if (noteBoundary
                        || std::abs(wrappedJump) > kReferencePitchOffsetJumpThresholdCents
                        || shiftRefused)
                        ++smoothingSegment;
                }
                previousStretchMedian = stretchMedian;
                for (int frame = stretchStart; frame < stretchEnd; ++frame) {
                    if (frame > stretchStart
                        && std::binary_search(noteBoundaries.begin(), noteBoundaries.end(), frame))
                        ++smoothingSegment;
                    stableOffsets.push_back({frame, filteredOffsets[static_cast<size_t>(frame)],
                                             smoothingSegment});
                }
            }

            std::vector<float> smoothedOffsets(static_cast<size_t>(count), 0.0f);
            if (stableOffsets.empty()) {
                double minimumCost = std::numeric_limits<double>::infinity();
                double referenceOffset = run.front().offsetCents;
                for (const auto& candidate : run) {
                    double cost = 0.0;
                    for (const auto& frame : run)
                        cost += std::abs(wrapOffsetCents(
                            frame.offsetCents - candidate.offsetCents));
                    if (cost < minimumCost) {
                        minimumCost = cost;
                        referenceOffset = candidate.offsetCents;
                    }
                }
                medianWindow.clear();
                for (const auto& frame : run)
                    medianWindow.push_back(static_cast<float>(
                        referenceOffset + wrapOffsetCents(frame.offsetCents - referenceOffset)));
                std::sort(medianWindow.begin(), medianWindow.end());
                const size_t middle = medianWindow.size() / 2;
                float median = medianWindow[middle];
                if (medianWindow.size() % 2 == 0)
                    median = (medianWindow[middle - 1] + medianWindow[middle]) * 0.5f;
                median = static_cast<float>(canonicalOffsetCents(median));
                std::fill(smoothedOffsets.begin(), smoothedOffsets.end(), median);
            } else {
                std::vector<float> stableSmoothedOffsets(stableOffsets.size());
                for (size_t i = 0; i < stableOffsets.size(); ++i) {
                    double weightedOffsetSum = 0.0;
                    double weightSum = 0.0;
                    for (size_t j = i; j > 0;) {
                        --j;
                        if (stableOffsets[i].smoothingSegment != stableOffsets[j].smoothingSegment
                            || stableOffsets[i].frame - stableOffsets[j].frame > centerWindowRadius)
                            break;
                        const int lag = stableOffsets[i].frame - stableOffsets[j].frame;
                        const double weight = centerWindowRadius == 0 ? 1.0
                            : 0.5 * (1.0 + std::cos(kPi * lag / centerWindowRadius));
                        weightedOffsetSum += stableOffsets[j].cents * weight;
                        weightSum += weight;
                    }
                    for (size_t j = i; j < stableOffsets.size(); ++j) {
                        if (stableOffsets[i].smoothingSegment != stableOffsets[j].smoothingSegment
                            || stableOffsets[j].frame - stableOffsets[i].frame > centerWindowRadius)
                            break;
                        const int lag = stableOffsets[j].frame - stableOffsets[i].frame;
                        const double weight = centerWindowRadius == 0 ? 1.0
                            : 0.5 * (1.0 + std::cos(kPi * lag / centerWindowRadius));
                        weightedOffsetSum += stableOffsets[j].cents * weight;
                        weightSum += weight;
                    }
                    stableSmoothedOffsets[i] = static_cast<float>(weightedOffsetSum / weightSum);
                }

                for (int frame = 0; frame < count; ++frame) {
                    const auto right = std::upper_bound(stableOffsets.begin(), stableOffsets.end(), frame,
                        [](int value, const StableOffset& offset) { return value < offset.frame; });
                    if (right == stableOffsets.begin()) {
                        smoothedOffsets[static_cast<size_t>(frame)] = stableSmoothedOffsets.front();
                    } else if (right == stableOffsets.end()) {
                        smoothedOffsets[static_cast<size_t>(frame)] = stableSmoothedOffsets.back();
                    } else {
                        const size_t rightIndex = static_cast<size_t>(right - stableOffsets.begin());
                        const size_t leftIndex = rightIndex - 1;
                        const int leftFrame = stableOffsets[leftIndex].frame;
                        const int rightFrame = stableOffsets[rightIndex].frame;
                        const double fraction = static_cast<double>(frame - leftFrame)
                            / (rightFrame - leftFrame);
                        smoothedOffsets[static_cast<size_t>(frame)] = static_cast<float>(
                            stableSmoothedOffsets[leftIndex]
                            + fraction * (stableSmoothedOffsets[rightIndex]
                                - stableSmoothedOffsets[leftIndex]));
                    }
                }
            }

            PitchCorrectionSegment segment{runStartFrame, runStartFrame + count, {},
                                           PitchCorrectionSegment::Source::HandDraw};
            segment.f0Data.reserve(run.size());
            bool changed = false;
            for (int i = 0; i < count; ++i) {
                const float correctedHz = static_cast<float>(run[static_cast<size_t>(i)].baseHz
                    * std::exp2(smoothedOffsets[static_cast<size_t>(i)] / 1200.0));
                segment.f0Data.push_back(correctedHz);
                const float currentHz = effectivePitch(target, runStartFrame + i);
                if (!isVoiced(currentHz) || std::abs(1200.0 * std::log2(
                        static_cast<double>(correctedHz) / currentHz)) > kReferencePitchChangeToleranceCents)
                    changed = true;
            }
            if (changed)
                result.segments.push_back(std::move(segment));
            run.clear();
        };
        for (int frame = std::max(0, range.startFrame);
             frame < std::min(range.endFrameExclusive, timeline.endFrameExclusive()); ++frame) {
            float referenceHz = 0.0f;
            const float baseHz = originalF0[static_cast<size_t>(frame)] * target.originalPitchRatio;
            if (isVoiced(baseHz)) {
                const double time = placement.projectContentTimeToTimeline(
                    target.timeGrid->tauForward(timeline.timeAtFrame(frame)));
                if (time >= placement.timelineStartSeconds && time < placement.timelineEndSeconds())
                    referenceHz = pitchAtTimelineTime(time);
            }
            if (!isVoiced(referenceHz)) {
                finishRun();
                continue;
            }
            result.hasVoicedOverlap = true;
            if (run.empty())
                runStartFrame = frame;
            double offsetCents = 1200.0 * std::log2(
                static_cast<double>(referenceHz) / baseHz);
            offsetCents -= 1200.0 * std::round(offsetCents / 1200.0);
            run.push_back({baseHz, referenceHz, static_cast<float>(offsetCents)});
        }
        finishRun();
    }
    return result;
}

// ── 移動式跟參考軌修音 ─────────────────────────────────────────────
//
// 引擎的音符內部重建數學（見 PitchCurve.cpp applyCorrectionToRanges）：
//   dev(t)  = midi(rotate(f0(t))) - anchorMidi        殘差，rot 為音符級自動旋轉
//   d(t)    = computeZeroPhaseDrift(未旋轉 dev, ~500ms Hann 窗)  低頻漂移分量
//   m(t)    = dev(t) - d(t)                            調製分量（顫音與高頻波動）
//   out(t)  = targetMidi + (1-c)·(s·d(t) + m(t))
// 其中 targetMidi = midi(pitch) + o，o = pitchOffset 半音，c = retuneSpeed，
// s = pitchDriftScale。targetMidi 偏移 o 等價於常數平移，因此：
//   out(t)  = midi(pitch) + o + (1-c)·s·d(t) + (1-c)·m(t)
// 對參考軌 r(t)（半音）最小化 Σ(out - r)²，三參數皆為線性最小二乘，
// 以座標下降迭代並投影到安全箱 [0,1]×[0,2]×±12 半音。
//
// 簡化假設（與引擎略有出入，不影響音符主體的擬合品質）：
//  - 不建模音符邊界 transition 區間與 gap 段（僅在音符內部有聲幀優化）
//  - 不建模 flexTuneCents 的旁通行為與顫音疊加正弦（vibratoDepth 獨立於
//    retune，對擬合為固定加性噪聲）
//  - humanize 對 retune 的逐幀縮減不進入最小二乘（人聲化為使用者主觀控制）
namespace {

// midi 為 12·log2(hz) 的相對半音值：只有差值有意義，與調音基準無關。
double relativeMidi(float hz)
{
    return 12.0 * std::log2(static_cast<double>(hz));
}

template <typename ReferencePitch, typename TimelineTime>
double moveTuneReferenceLag(const std::vector<float>& originalF0, int start, int end,
                            double frameSeconds, ReferencePitch referencePitch,
                            TimelineTime timelineTime)
{
    constexpr double maxLagSeconds = 0.05;
    constexpr double contextSeconds = 0.08;
    constexpr double minimumGain = 0.10;
    const int maxLag = static_cast<int>(std::floor(maxLagSeconds / frameSeconds + 1e-9));
    if (maxLag == 0)
        return 0.0;

    const int context = static_cast<int>(std::lround(contextSeconds / frameSeconds));
    start = std::max(0, start - context);
    end = std::min(static_cast<int>(originalF0.size()), end + context);
    std::vector<std::pair<double, float>> sourceFrames;
    sourceFrames.reserve(static_cast<size_t>(end - start));
    for (int frame = start; frame < end; ++frame)
        if (const double time = timelineTime(frame); std::isfinite(time))
            sourceFrames.emplace_back(time, originalF0[static_cast<size_t>(frame)]);

    std::vector<double> offsets;
    offsets.reserve(sourceFrames.size());
    const auto score = [&](int lag, size_t minPairs) {
        offsets.clear();
        int missing = 0;
        for (const auto& [time, source] : sourceFrames) {
            const float ref = referencePitch(time + lag * frameSeconds);
            if (isVoiced(source) && isVoiced(ref))
                offsets.push_back(wrapOffsetCents(100.0 * (relativeMidi(ref) - relativeMidi(source))) / 100.0);
            else if (isVoiced(source) != isVoiced(ref))
                ++missing;
        }
        if (offsets.size() < minPairs)
            return std::numeric_limits<double>::infinity();

        const auto middle = offsets.begin() + offsets.size() / 2;
        std::nth_element(offsets.begin(), middle, offsets.end());
        const double center = *middle;
        double cost = 0.0;
        for (const double value : offsets)
            cost += std::min(2.0, std::abs(wrapOffsetCents(100.0 * (value - center))) / 100.0);
        return (cost + 0.5 * missing) / (offsets.size() + missing);
    };

    const double baseline = score(0, 8);
    if (!std::isfinite(baseline))
        return 0.0;
    const size_t minPairs = std::max<size_t>(8, (3 * offsets.size() + 3) / 4);
    int best = 0;
    double bestCost = baseline - minimumGain;
    for (int distance = 1; distance <= maxLag; ++distance)
        for (const int lag : {-distance, distance})
            if (const double cost = score(lag, minPairs); cost < bestCost) {
                best = lag;
                bestCost = cost;
            }
    return best * frameSeconds;
}

// 與 PitchCurve.cpp 相同的零相位 Hann FIR 低頻漂移分量（鏡像邊界、NaN 跳過）。
std::vector<float> moveTuneZeroPhaseDrift(const std::vector<float>& deviations, int windowFrames)
{
    const int n = static_cast<int>(deviations.size());
    if (n <= 0 || windowFrames <= 1)
        return deviations;
    const int win = (windowFrames % 2 == 0) ? windowFrames + 1 : windowFrames;
    const int halfWin = win / 2;
    std::vector<float> hanning(static_cast<size_t>(win));
    for (int k = 0; k < win; ++k)
        hanning[static_cast<size_t>(k)] = 0.5f * (1.0f - std::cos(2.0f * 3.14159265f * k / (win - 1)));
    std::vector<float> drift(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        float sum = 0.0f;
        float weightSum = 0.0f;
        for (int k = -halfWin; k <= halfWin; ++k) {
            int idx = i + k;
            if (idx < 0) idx = -idx;
            if (idx >= n) idx = 2 * n - idx - 2;
            idx = std::max(0, std::min(n - 1, idx));
            const float dev = deviations[static_cast<size_t>(idx)];
            if (std::isnan(dev))
                continue;
            const float w = hanning[static_cast<size_t>(k + halfWin)];
            sum += dev * w;
            weightSum += w;
        }
        drift[static_cast<size_t>(i)] = weightSum > 0.0f ? sum / weightSum : 0.0f;
    }
    return drift;
}

// 與 PitchCurve.cpp NoteCorrectionInfo 相同的音符級自動旋轉角（弧度）。
float moveTuneRotationRad(const std::vector<float>& voicedTimes,
                          const std::vector<float>& voicedMidis)
{
    constexpr float radToDeg = 57.29577951308232f;
    constexpr float slopeAt45DegSemitonesPerSecond = 7.0f;
    if (voicedTimes.size() < 6)
        return 0.0f;
    const size_t n = voicedTimes.size();
    const size_t segCount = std::max<size_t>(3, n / 5);
    std::vector<float> earlyMidis(voicedMidis.begin(), voicedMidis.begin() + segCount);
    std::vector<float> lateMidis(voicedMidis.end() - segCount, voicedMidis.end());
    std::sort(earlyMidis.begin(), earlyMidis.end());
    std::sort(lateMidis.begin(), lateMidis.end());
    const float earlyMidi = earlyMidis[earlyMidis.size() / 2];
    const float lateMidi = lateMidis[lateMidis.size() / 2];
    const float earlyTime = voicedTimes[segCount / 2];
    const float lateTime = voicedTimes[n - segCount + (segCount / 2)];
    const float deltaTime = lateTime - earlyTime;
    if (deltaTime <= 0.0001f)
        return 0.0f;
    const float slope = (lateMidi - earlyMidi) / deltaTime;
    const float signedAngleRad = std::atan(slope / slopeAt45DegSemitonesPerSecond);
    const float absAngleDeg = std::abs(signedAngleRad * radToDeg);
    if (absAngleDeg >= 10.0f && absAngleDeg <= 30.0f)
        return -signedAngleRad;
    return 0.0f;
}

double moveTuneMeanSq(const std::vector<double>& deviation,
                      const std::vector<double>& drift,
                      const std::vector<double>& reference,
                      double offset, double driftScale, double retune)
{
    if (reference.empty())
        return 0.0;
    double total = 0.0;
    for (size_t i = 0; i < reference.size(); ++i) {
        const double out = offset + (1.0 - retune) * (driftScale * drift[i] + (deviation[i] - drift[i]));
        const double diff = out - reference[i];
        total += diff * diff;
    }
    return total / static_cast<double>(reference.size());
}

} // namespace

PitchReferenceNoteCorrection planPitchReferenceNoteCorrection(
    const PitchReferenceSnapshot& target,
    const std::vector<PitchReferenceSnapshot>& references,
    const std::vector<F0FrameRange>& ranges,
    float retuneSpeedDefault,
    const std::vector<int>& selectedNoteIndices)
{
    PitchReferenceNoteCorrection result;
    result.notes = target.notes;
    if (!canSample(target))
        return result;

    struct ReferenceRegion
    {
        const PitchReferenceSnapshot& snapshot;
        F0Timeline timeline;
    };
    std::vector<ReferenceRegion> overlapping;
    const auto& placement = target.projection;
    for (const auto& reference : references) {
        const auto& refPlacement = reference.projection;
        if (!reference.leadPitchPending && canSample(reference) && halfOpenRangesOverlap(
                placement.timelineStartSeconds, placement.timelineEndSeconds(),
                refPlacement.timelineStartSeconds, refPlacement.timelineEndSeconds())) {
            overlapping.push_back({reference, F0Timeline::forCurve(*reference.curve)});
        }
    }
    if (overlapping.empty())
        return result;
    result.hasClipOverlap = true;

    // 時間線時間 → 參考軌 F0：沿用強硬模式的 tauInverse 投影與逐 region 覆蓋順序。
    const auto pitchAtTimelineTime = [&](double time) {
        for (const auto& [ref, timeline] : overlapping) {
            const auto& p = ref.projection;
            if (time < p.timelineStartSeconds || time >= p.timelineEndSeconds())
                continue;
            const double source = ref.timeGrid->tauInverse(p.projectTimelineTimeToContent(time));
            if (!(source >= timeline.originSeconds() && source < timeline.timeAtFrame(timeline.endFrameExclusive())))
                continue;
            const int frame = std::min(timeline.nearestFrameBoundary(source), timeline.endFrameExclusive() - 1);
            if (const float hz = effectivePitch(ref, frame); isVoiced(hz))
                return hz;
        }
        return 0.0f;
    };

    const F0Timeline timeline{target.curve->getHopSize(), target.curve->getSampleRate(),
                              static_cast<int>(target.curve->size())};
    const auto& originalF0 = target.curve->getOriginalF0();
    const int maxFrame = timeline.endFrameExclusive();
    const double frameSeconds = timeline.secondsPerFrame();
    const auto timelineTimeAtFrame = [&](int frame) {
        return placement.projectContentTimeToTimeline(
            target.timeGrid->tauForward(timeline.timeAtFrame(frame)));
    };
    // 與引擎相同的 ~500ms 漂移窗。
    const int driftWindowFrames = std::max(5, static_cast<int>(std::lround(
        TimeCoordinate::stepsForSeconds(0.5,
            TimeCoordinate::framesPerSecondFor(target.curve->getHopSize(), target.curve->getSampleRate())))));

    const bool noSelection = ranges.empty() && selectedNoteIndices.empty();
    const auto frameInRanges = [&](int frame) {
        for (const auto& range : ranges) {
            if (frame >= range.startFrame && frame < range.endFrameExclusive)
                return true;
        }
        return false;
    };

    double previousShift = 0.0;
    bool hasPreviousShift = false;

    // 依時間順序處理音符：八度連續性參考前一個已修音符的最終平移。
    std::vector<size_t> order(target.notes.size());
    for (size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return target.notes[a].startTime < target.notes[b].startTime;
    });

    for (const size_t noteIndex : order) {
        const bool noteSelected = std::find(selectedNoteIndices.begin(), selectedNoteIndices.end(),
                                            static_cast<int>(noteIndex)) != selectedNoteIndices.end();
        if (!noSelection && !noteSelected && ranges.empty())
            continue;
        const auto& note = target.notes[noteIndex];
        const float anchorPitch = note.originalPitch > 0.0f ? note.originalPitch : note.pitch;
        if (anchorPitch <= 0.0f || note.endTime <= note.startTime)
            continue;
        const int noteStart = std::clamp(timeline.frameAtOrBefore(note.startTime), 0, maxFrame);
        const int noteEnd = std::clamp(timeline.exclusiveFrameAt(note.endTime), 0, maxFrame);
        if (noteEnd <= noteStart)
            continue;

        // 逐幀收集：基頻 midi（未旋轉/旋轉）、參考軌 midi（八度選擇後）、時間。
        const int count = noteEnd - noteStart;
        std::vector<double> timeSeconds(static_cast<size_t>(count), 0.0);
        std::vector<double> devRaw(static_cast<size_t>(count), std::numeric_limits<double>::quiet_NaN());
        const double anchorMidi = relativeMidi(anchorPitch);
        const double timeCenter = 0.5 * (note.startTime + note.endTime);
        for (int f = noteStart; f < noteEnd; ++f) {
            const int local = f - noteStart;
            const double time = timeline.timeAtFrame(f);
            timeSeconds[static_cast<size_t>(local)] = time;
            const float rawF0 = originalF0[static_cast<size_t>(f)];
            const float f0 = rawF0 > 0.0f ? rawF0 * target.originalPitchRatio : rawF0;
            if (f0 > 0.0f)
                devRaw[static_cast<size_t>(local)] = relativeMidi(f0) - anchorMidi;
        }
        const auto sampleReference = [&](double lag, std::vector<float>& pitches) {
            int pairs = 0;
            for (int f = noteStart; f < noteEnd; ++f) {
                const auto i = static_cast<size_t>(f - noteStart);
                if (std::isnan(devRaw[i]) || (!noSelection && !frameInRanges(f)
                    && !(noteSelected && effectivePitch(target, f) > 0.0f)))
                    continue;
                const double time = timelineTimeAtFrame(f);
                if (time >= placement.timelineStartSeconds && time < placement.timelineEndSeconds()) {
                    pitches[i] = pitchAtTimelineTime(time + lag);
                    if (isVoiced(pitches[i]))
                        ++pairs;
                }
            }
            return pairs;
        };
        std::vector<float> refHz(static_cast<size_t>(count), 0.0f);
        const int alignedPairs = sampleReference(0.0, refHz);
        if (alignedPairs == 0)
            continue;
        result.hasVoicedOverlap = true;
        // Compare contour shape, not absolute tuning, before trusting a shifted reference.
        const double lag = moveTuneReferenceLag(originalF0, noteStart, noteEnd, frameSeconds,
            pitchAtTimelineTime, [&](int frame) {
                const double time = timelineTimeAtFrame(frame);
                return time >= placement.timelineStartSeconds && time < placement.timelineEndSeconds()
                    ? time : std::numeric_limits<double>::quiet_NaN();
            });
        if (lag != 0.0) {
            std::vector<float> shifted(refHz.size(), 0.0f);
            if (sampleReference(lag, shifted) >= std::max(4, (3 * alignedPairs + 3) / 4))
                refHz = std::move(shifted);
        }

        // 音符級自動旋轉：與引擎相同，以未旋轉 midi 序列估計。
        std::vector<float> voicedTimes;
        std::vector<float> voicedMidis;
        for (int local = 0; local < count; ++local) {
            if (!std::isnan(devRaw[static_cast<size_t>(local)])) {
                voicedTimes.push_back(static_cast<float>(timeSeconds[static_cast<size_t>(local)]));
                voicedMidis.push_back(static_cast<float>(anchorMidi + devRaw[static_cast<size_t>(local)]));
            }
        }
        const float rotationRad = moveTuneRotationRad(voicedTimes, voicedMidis);
        const float rotCos = std::cos(rotationRad);
        const float rotSin = std::sin(rotationRad);

        // 漂移分量：引擎對未旋轉 dev 做 FIR；殘差 dev 用旋轉後值。
        std::vector<float> devInput(static_cast<size_t>(count));
        for (int local = 0; local < count; ++local)
            devInput[static_cast<size_t>(local)] = std::isnan(devRaw[static_cast<size_t>(local)])
                ? std::numeric_limits<float>::quiet_NaN()
                : static_cast<float>(devRaw[static_cast<size_t>(local)]);
        const auto driftAll = moveTuneZeroPhaseDrift(devInput, driftWindowFrames);

        std::vector<double> devRot(static_cast<size_t>(count), 0.0);
        for (int local = 0; local < count; ++local) {
            if (rotationRad != 0.0f) {
                const float x = static_cast<float>(timeSeconds[static_cast<size_t>(local)] - timeCenter);
                const float y = static_cast<float>(devRaw[static_cast<size_t>(local)]);
                devRot[static_cast<size_t>(local)] = x * rotSin + y * rotCos;
            } else {
                devRot[static_cast<size_t>(local)] = devRaw[static_cast<size_t>(local)];
            }
        }

        // 八度防呆：把參考 midi 與音符中心音高的差異逐幀包回 ±6 半音
        //（mod 12 最近音級），避免 F0 追蹤的八度錯誤污染擬合；與強硬模式
        // 的 canonicalOffsetCents ±600c 相同精神。
        const double centerMidi = relativeMidi(note.pitch) + note.pitchOffset;
        const auto canonicalize = [](double semitones) {
            // 包回 [-6, +6) 半音。
            double wrapped = std::fmod(semitones + 6.0, 12.0);
            if (wrapped < 0.0)
                wrapped += 12.0;
            return wrapped - 6.0;
        };
        std::vector<double> dev, drift, ref;
        for (int local = 0; local < count; ++local) {
            if (refHz[static_cast<size_t>(local)] <= 0.0f || std::isnan(devRaw[static_cast<size_t>(local)]))
                continue;
            const double refMidi = relativeMidi(refHz[static_cast<size_t>(local)]);
            dev.push_back(devRot[static_cast<size_t>(local)]);
            drift.push_back(driftAll[static_cast<size_t>(local)]);
            ref.push_back(canonicalize(refMidi - centerMidi));
        }
        if (ref.size() < 4)
            continue;

        // 參考軌的漂移/調製分解：在 canonical 化後的 ref 序列上跑同一支
        // 零相位 Hann FIR（以 ref 均值為基準）。refDrift/refMod 分別代表
        // 參考軌的低頻走勢與高頻波動（顫音）。分量式擬合的理由：
        // 兩次演唱的顫音相位不會對齊，若直接對原始 ref 做逐幀最小二乘，
        // 不相干的參考顫音會把調製量壓向零（誤殺歌手顫音）；因此漂移用
        // 逐幀 LS（低頻走勢在對齊演唱間確實相關），調製用能量比擬合。
        double refMean = 0.0;
        for (const double r : ref)
            refMean += r;
        refMean /= static_cast<double>(ref.size());
        std::vector<float> refDevInput(ref.size());
        for (size_t i = 0; i < ref.size(); ++i)
            refDevInput[i] = static_cast<float>(ref[i] - refMean);
        const auto refDriftAll = moveTuneZeroPhaseDrift(refDevInput, driftWindowFrames);

        const double baselineRetune = std::clamp(
            note.retuneSpeed >= 0.0f ? static_cast<double>(note.retuneSpeed)
                                     : static_cast<double>(retuneSpeedDefault), 0.0, 1.0);
        const double k0 = 1.0 - baselineRetune;

        // 漂移分量：p = (1-c)·s 為引擎對漂移序列的最終增益，對 ref 漂移做
        // 逐幀最小二乘 p̂ = ⟨d, rd⟩ / ⟨d, d⟩。目標無漂移內容時（⟨d,d⟩≈0）
        // 漂移增益無從估計也無聽感影響，保持原值（最小介入）。
        double sdd = 0.0, sdrd = 0.0;
        double smm = 0.0, srmm = 0.0;
        for (size_t i = 0; i < ref.size(); ++i) {
            const double d = drift[i];
            const double m = dev[i] - drift[i];
            const double rd = static_cast<double>(refDriftAll[i]);
            const double rm = (ref[i] - refMean) - rd;
            sdd += d * d;
            sdrd += d * rd;
            smm += m * m;
            srmm += rm * rm;
        }
        const bool hasDriftContent = sdd > 1.0e-6;
        const double p = hasDriftContent ? sdrd / sdd : k0 * static_cast<double>(note.pitchDriftScale);

        // 調製分量：k = 1-c 為引擎對調製序列的保留比例。以能量比
        // k̂ = rms(rm) / rms(m) 擬合：對相位不敏感，兩次演唱顫音相位
        // 隨機時仍能正確反映幅度差異；clamp 到 [0,1] 因引擎只能衰減。
        // 目標無調製內容時 k 無聽感影響，保持原值（最小介入）。
        double k = k0;
        if (smm > 1.0e-6)
            k = std::clamp(std::sqrt(srmm / smm), 0.0, 1.0);

        // 映射回引擎參數：retune = 1 - k，driftScale = p / k。
        // k→0 且 p→0（純漂移 + 平坦參考）：輸出已平，driftScale 無聽感影響，
        // 但為符合「平滑參考應降漂移」的最小殘差精神，將其壓向 0；
        // k→0 而 p 非零屬病態（壓平後無法表達漂移），保守保持原值。
        double retune = std::clamp(1.0 - k, 0.0, 1.0);
        double driftScale = static_cast<double>(note.pitchDriftScale);
        if (hasDriftContent) {
            if (k > 1.0e-4)
                driftScale = std::clamp(p / k, 0.0, 2.0);
            else if (std::abs(p) < 1.0e-3)
                driftScale = 0.0;
        }

        // 中心偏移：扣除漂移與調製貢獻後的均值差。
        double residual = 0.0;
        for (size_t i = 0; i < ref.size(); ++i)
            residual += ref[i] - (p * drift[i] + k * (dev[i] - drift[i]));
        double offset = residual / static_cast<double>(ref.size());
        offset = std::clamp(offset, -12.0, 12.0);

        // 八度連續性：shift ± 12k 在音級上等價，挑與前一個已修音符平移量
        // 最接近者（第一個音符則挑絕對值最小者），避免相鄰音符無端跳八度。
        // 由於 ref 已逐幀包回 ±6 半音，shift 通常已落在小範圍，此處僅作
        // 邊界情形的穩定化；最終平移 clamp 在 ±12 半音內防極端失真。
        double shift = offset;
        double appliedOctave = 0.0;
        {
            const double anchor = hasPreviousShift ? previousShift : 0.0;
            double bestShift = shift;
            double bestOctave = 0.0;
            double bestCost = std::abs(shift - anchor);
            for (const double octave : {-24.0, -12.0, 12.0, 24.0}) {
                const double candidate = offset + octave;
                if (candidate < -12.0 || candidate > 12.0)
                    continue;
                const double cost = std::abs(candidate - anchor);
                if (cost < bestCost - 1.0e-9) {
                    bestCost = cost;
                    bestShift = candidate;
                    bestOctave = octave;
                }
            }
            shift = bestShift;
            appliedOctave = bestOctave;
        }
        // ref 已逐幀包回 ±6 半音，評估最終誤差時扣除八度連續性施加的整八度偏移，
        // 避免 ±12 半音平移被誤判為誤差暴增而跳過整個音符。
        const double finalCost = moveTuneMeanSq(
            dev, drift, ref, shift - appliedOctave, driftScale, retune);
        const double baselineCost = moveTuneMeanSq(dev, drift, ref, 0.0,
            static_cast<double>(note.pitchDriftScale), baselineRetune);
        // 無實質改善或無變化：保持原音符不動。
        const bool improved = finalCost < baselineCost * 0.999 - 1.0e-9
            || (baselineCost - finalCost) > 0.0005;
        const float newRetune = static_cast<float>(retune);
        const float newDriftScale = static_cast<float>(driftScale);
        const float newPitchOffset = static_cast<float>(note.pitchOffset + shift);
        const bool changed = std::abs(newPitchOffset - note.pitchOffset) > 1.0e-3f
            || std::abs(newRetune - static_cast<float>(baselineRetune)) > 1.0e-3f
            || std::abs(newDriftScale - note.pitchDriftScale) > 1.0e-3f;
        if (!changed || !improved)
            continue;

        auto& edited = result.notes[noteIndex];
        edited.pitchOffset = newPitchOffset;
        edited.retuneSpeed = newRetune;
        edited.pitchDriftScale = newDriftScale;
        edited.dirty = true;

        MoveTuneNotePlan plan;
        plan.noteIndex = noteIndex;
        plan.pitchOffset = newPitchOffset;
        plan.retuneSpeed = newRetune;
        plan.pitchDriftScale = newDriftScale;
        plan.deltaSemitones = newPitchOffset - note.pitchOffset;
        plan.frames = {noteStart, noteEnd};
        plan.changed = true;
        result.plans.push_back(std::move(plan));
        previousShift = shift;
        hasPreviousShift = true;
    }
    return result;
}

} // namespace OpenTune
