#include "Content/ContentEditCommands.h"
#include "Content/EditableContentSnapshot.h"
#include "Services/ImportedClipF0Extraction.h"
#include "Utils/F0Timeline.h"
#include "Utils/TimeGridEdit.h"
#include "Utils/LegacyNoteGenerator.h"
#include <cmath>
#include <iostream>
#include <memory>
#include <random>
#include <utility>
#include <vector>

namespace {

using namespace OpenTune;

bool checkFreshImportedF0Origin()
{
    constexpr double savedOrigin = -0.003;
    PitchCurve savedCurve;
    savedCurve.setOriginSeconds(savedOrigin);

    F0ExtractionService::Result extracted;
    extracted.hopSize = 1;
    extracted.f0SampleRate = 100;
    extracted.f0 = {220.0f, 221.0f};
    extracted.energy = {0.5f, 0.7f};
    const auto fresh = makeImportedClipF0Curve(extracted);
    const auto snapshot = fresh->getSnapshot();
    const auto timeline = F0Timeline::forCurve(*snapshot);
    return timeline.timeAtFrame(0) == 0.0 && timeline.timeAtFrame(1) == 0.01
        && snapshot->getOriginalF0() == extracted.f0
        && snapshot->getOriginalEnergy() == extracted.energy
        && savedCurve.getOriginSeconds() == savedOrigin;
}

bool checkRegeneratedNoteOrigins()
{
    constexpr double origin = 0.003;
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(1);
    curve->setSampleRate(100.0);
    curve->setOriginSeconds(origin);
    curve->setOriginalF0(std::vector<float>(30, 220.0f));
    EditableContentSnapshot snapshot;
    snapshot.pitchCurve = curve->getSnapshot();
    snapshot.originalF0State = OriginalF0State::Ready;
    NoteGeneratorParams params;
    params.policy.minDurationMs = 0.0f;
    params.policy.tailExtendMs = 0.0f;
    const auto patch = ContentEditCommands::planGenerateNotesOnly(snapshot, params);
    return patch && patch->afterNotesInRange.size() == 1
        && std::abs(patch->afterNotesInRange.front().startTime - origin) < 1e-12
        && std::abs(patch->afterNotesInRange.front().endTime - 0.303) < 1e-12;
}

bool checkTransitionUsesNoteOwnershipGrid()
{
    const auto correctedAtOrigin = [](double origin) {
        PitchCurve curve;
        curve.setHopSize(1);
        curve.setSampleRate(100.0);
        curve.setOriginSeconds(origin);
        curve.setOriginalF0(std::vector<float>(30, 220.0f));

        std::vector<Note> notes(3);
        for (int i = 0; i < 3; ++i) {
            notes[i].startTime = TimeCoordinate::framesToSeconds(i * 10, 1, 100.0, origin);
            notes[i].endTime = TimeCoordinate::framesToSeconds((i + 1) * 10, 1, 100.0, origin);
            notes[i].originalPitch = 220.0f;
            notes[i].pitch = 220.0f + 55.0f * i;
        }
        return curve.applyCorrectionToRange(notes, 0, 30, 1.0f, 0.0f)->getCorrectionSegments();
    };

    const auto baseline = correctedAtOrigin(0.0);
    const auto sliced = correctedAtOrigin(-0.006);
    if (baseline.empty() || sliced.size() != baseline.size())
        return false;
    for (size_t segment = 0; segment < baseline.size(); ++segment) {
        const auto& left = baseline[segment];
        const auto& right = sliced[segment];
        if (left.startFrame != right.startFrame || left.endFrame != right.endFrame
            || left.f0Data.size() != right.f0Data.size())
            return false;
        for (size_t frame = 0; frame < left.f0Data.size(); ++frame)
            if (std::abs(left.f0Data[frame] - right.f0Data[frame]) > 1e-4f)
                return false;
    }
    return true;
}

bool checkOutgoingTransitionOverride()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    const auto timeline = F0Timeline::forCurve(curve);
    std::vector<Note> notes(3);
    for (size_t i = 0; i < notes.size(); ++i) {
        notes[i].startTime = i * 0.3;
        notes[i].endTime = (i + 1) * 0.3;
        notes[i].originalPitch = 220.0f;
        notes[i].pitch = 220.0f + i * 110.0f;
    }
    auto longer = notes;
    longer[0].outgoingTransitionSeconds = 0.4;
    auto sharp = notes;
    sharp[0].outgoingTransitionSeconds = 0.0;
    const auto sample = [&](const std::vector<Note>& n, int frame) {
        float result = 0;
        curve.applyCorrectionToRange(n, 0, 100, 1.0f, 0.15f)->forEachEffectiveF0Span(
            frame, frame + 1, 1.0f, [&](int, const float* values, int, float ratio) {
                result = *values * ratio;
            });
        return result;
    };
    const auto ranges = PitchCurve::outgoingTransitionEditRanges(longer, sharp, timeline, 0.15f);
    return sample(longer, 20) > sample(notes, 20)
        && sample(notes, 29) > sample(sharp, 29)
        && ranges.size() == 2 && ranges.front().startFrame == 10
        && ranges.back().startFrame < 60 && ranges.back().endFrameExclusive > 60
        && PitchCurve::outgoingTransitionEditRanges(notes, notes, timeline, 0.15f).empty()
        && PitchCurve::outgoingTransitionEditRanges({}, notes, timeline, 0.15f).empty();
}

bool checkOrdinaryEditRewritesExtendedTransition()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    std::vector<Note> notes(2);
    notes[0].endTime = notes[1].startTime = 0.4;
    notes[1].endTime = 1.0;
    notes[0].pitch = notes[0].originalPitch = notes[1].originalPitch = 220.0f;
    notes[1].pitch = 330.0f;
    notes[0].outgoingTransitionSeconds = 0.4;
    EditableContentSnapshot before;
    before.notes = notes;
    before.pitchCurve = curve.applyCorrectionToRange(notes, 0, 100, 1.0f, 0.15f);
    notes[0].pitch = 275.0f;
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, notes, {{0, 40}}, {{0.0, 0.4}}, NoteGeneratorParams{}, false);
    if (!plan)
        return false;
    const auto sample = [](const auto& snapshot) {
        float result = 0;
        snapshot->forEachEffectiveF0Span(48, 49, 1.0f,
            [&](int, const float* values, int, float ratio) { result = *values * ratio; });
        return result;
    };
    const auto full = curve.applyCorrectionToRange(notes, 0, 100, 1.0f, 0.15f);
    return std::abs(sample(plan->curve) - sample(full)) < 1e-4f
        && std::abs(sample(full) - sample(before.pitchCurve)) > 0.1f;
}

bool checkZeroTransitionBlocksPreviousBlend()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    std::vector<Note> notes(3);
    notes[0].endTime = notes[1].startTime = 0.4;
    notes[1].endTime = notes[2].startTime = 0.45;
    notes[2].endTime = 1.0;
    notes[0].pitch = 220.0f;
    notes[1].pitch = 330.0f;
    notes[2].pitch = 440.0f;
    for (auto& note : notes)
        note.originalPitch = 220.0f;
    notes[0].outgoingTransitionSeconds = 0.4;
    notes[1].outgoingTransitionSeconds = 0.0;
    float frame = 0;
    curve.applyCorrectionToRange(notes, 0, 100, 1.0f, 0.15f)->forEachEffectiveF0Span(
        45, 46, 1.0f, [&](int, const float* values, int, float ratio) { frame = *values * ratio; });
    return std::abs(frame - 440.0f) < 0.01f;
}

bool checkResizeUpdatesSlideClippedByZeroTransition()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    std::vector<Note> notes(3);
    notes[0].endTime = notes[1].startTime = 0.4;
    notes[1].endTime = notes[2].startTime = 0.45;
    notes[2].endTime = 0.8;
    notes[0].pitch = 220.0f;
    notes[1].pitch = 330.0f;
    notes[2].pitch = 440.0f;
    for (auto& note : notes)
        note.originalPitch = 220.0f;
    notes[0].outgoingTransitionSeconds = 0.4;
    notes[1].outgoingTransitionSeconds = 0.0;
    NoteGeneratorParams params;
    EditableContentSnapshot before;
    before.notes = notes;
    before.pitchCurve = curve.applyCorrectionToRange(notes, 0, 100, 1.0f, params.retuneSpeed);
    notes[2].startTime = 0.57;
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, notes, {{45, 80}}, {{0.45, 0.8}}, params, false);
    const auto sample = [](const auto& snapshot) {
        float result = 0;
        snapshot->forEachEffectiveF0Span(42, 43, 1.0f,
            [&](int, const float* values, int, float ratio) { result = *values * ratio; });
        return result;
    };
    const auto full = curve.applyCorrectionToRange(notes, 0, 100, 1.0f, params.retuneSpeed);
    return plan && std::abs(sample(plan->curve) - sample(full)) < 1e-4f
        && std::abs(sample(full) - sample(before.pitchCurve)) > 0.1f;
}

std::vector<float> renderedFrames(const std::shared_ptr<const PitchCurveSnapshot>& snapshot)
{
    std::vector<float> frames(snapshot->size());
    snapshot->forEachEffectiveF0Span(0, static_cast<int>(frames.size()), 1.0f,
        [&](int start, const float* samples, int count, float ratio) {
            for (int i = 0; i < count; ++i)
                frames[static_cast<size_t>(start + i)] = samples[i] * ratio;
        });
    return frames;
}

bool checkRemoteZeroBoundaryInLocalRender()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(220, 220.0f), {}, 1, 100.0);
    std::vector<Note> notes(3);
    notes[0].endTime = notes[1].startTime = 1.0;
    notes[1].endTime = 1.05;
    notes[2].startTime = 1.75;
    notes[2].endTime = 2.2;
    notes[0].pitch = 220.0f;
    notes[1].pitch = 330.0f;
    notes[2].pitch = 440.0f;
    for (auto& note : notes)
        note.originalPitch = 220.0f;
    notes[0].outgoingTransitionSeconds = 0.5;
    notes[1].outgoingTransitionSeconds = 0.0;
    const auto local = renderedFrames(curve.applyCorrectionToRange(notes, 100, 101, 1.0f, 0.15f));
    const auto full = renderedFrames(curve.applyCorrectionToRange(notes, 0, 220, 1.0f, 0.15f));
    return local[100] == full[100];
}

bool checkLocalCorrectionMatchesFullClip()
{
    constexpr int frameCount = 400;
    PitchCurve curve;
    std::vector<float> f0(frameCount, 220.0f);
    for (int i = 0; i < frameCount; ++i)
        f0[static_cast<size_t>(i)] = i % 17 == 0 ? 0.0f : 220.0f + static_cast<float>(i % 9);
    curve.replaceOriginalAnalysis(f0, {}, 1, 100.0);
    std::vector<Note> notes(20);
    for (size_t i = 0; i < notes.size(); ++i) {
        notes[i].startTime = i * 0.2;
        notes[i].endTime = (i + 1) * 0.2;
        notes[i].pitch = 220.0f + static_cast<float>(i) * 8.0f;
        notes[i].originalPitch = 220.0f;
        notes[i].outgoingTransitionSeconds = 0.45;
    }
    const auto timeline = F0Timeline::forCurve(curve);
    const NoteGeneratorParams params;
    const auto renderFull = [&] {
        return curve.applyCorrectionToRange(notes, 0, frameCount, 1.0f, params.retuneSpeed,
                                           params.vibratoDepth, params.vibratoRate);
    };
    EditableContentSnapshot before;
    before.notes = notes;
    before.pitchCurve = renderFull();
    std::mt19937 rng(12345);
    for (int iteration = 0; iteration < 120; ++iteration) {
        const size_t index = 1 + rng() % (notes.size() - 3);
        std::vector<F0FrameRange> ranges;
        if (iteration % 4 == 0) {
            notes[index].pitch = 225.0f + static_cast<float>(rng() % 150);
            const auto distant = index < notes.size() / 2 ? notes.size() - 1 : size_t{0};
            notes[distant].pitch = 230.0f + static_cast<float>(rng() % 150);
            ranges = ContentEditCommands::noteFrameRanges(*before.pitchCurve, notes, {index, distant});
        } else if (iteration % 4 == 1) {
            const auto boundary = timeline.exclusiveFrameAt(notes[index].endTime);
            const auto moved = std::clamp(boundary + static_cast<int>(rng() % 9) - 4,
                timeline.exclusiveFrameAt(notes[index].startTime) + 2,
                timeline.exclusiveFrameAt(notes[index + 1].endTime) - 2);
            notes[index].endTime = notes[index + 1].startTime = timeline.timeAtFrame(moved);
            ranges = ContentEditCommands::noteFrameRanges(*before.pitchCurve, notes, {index, index + 1});
        } else {
            notes[index].outgoingTransitionSeconds = iteration % 4 == 2
                ? 0.05 + 0.01 * (rng() % 46) : 0.0;
            ranges = PitchCurve::outgoingTransitionEditRanges(before.notes, notes, timeline, params.retuneSpeed);
        }
        if (ranges.empty())
            continue;
        const auto plan = ContentEditCommands::planNoteCorrectionInRanges(before, notes, ranges, {}, params, false);
        if (!plan)
            return false;
        const auto local = renderedFrames(plan->curve);
        const auto full = renderedFrames(renderFull());
        const auto mismatch = std::mismatch(local.begin(), local.end(), full.begin());
        if (mismatch.first != local.end()) {
            std::cerr << "Local/full correction differs at edit " << iteration << ", frame "
                      << (mismatch.first - local.begin()) << '\n';
            return false;
        }
        before.notes = notes;
        before.pitchCurve = plan->curve;
    }
    return true;
}

bool checkDisjointRecomputeKeepsSlideTail()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(220, 220.0f), {}, 1, 100.0);
    std::vector<Note> notes(2);
    notes[0].endTime = notes[1].startTime = 1.0;
    notes[1].endTime = 2.2;
    notes[0].pitch = notes[0].originalPitch = notes[1].originalPitch = 220.0f;
    notes[1].pitch = 330.0f;
    notes[0].outgoingTransitionSeconds = 0.5;
    const NoteGeneratorParams params;
    EditableContentSnapshot before;
    before.notes = notes;
    before.pitchCurve = curve.applyCorrectionToRange(notes, 0, 220, 1.0f, params.retuneSpeed);
    notes[1].pitch = 440.0f;
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, notes, {{110, 120}, {161, 162}}, {}, params, false);
    const auto full = renderedFrames(curve.applyCorrectionToRange(notes, 0, 220, 1.0f, params.retuneSpeed));
    return plan && plan->writes.size() == 2 && renderedFrames(plan->curve)[115] == full[115];
}

TimeHandle handle(uint64_t id, double source, double output, HandleKind kind = HandleKind::UserAdded)
{
    TimeHandle result;
    result.id = id;
    result.source_seconds = source;
    result.output_seconds = output;
    result.kind = kind;
    return result;
}

std::shared_ptr<const TimeGridSnapshot> grid(std::vector<TimeHandle> handles)
{
    return TimeGridSnapshot::makeFromHandles(std::move(handles));
}

std::shared_ptr<const TimeGridSnapshot> dragGrid()
{
    return grid({
        handle(10, 0.0, 0.0, HandleKind::ClipStart),
        handle(11, 0.4, 0.4),
        handle(12, 0.8, 0.8),
        handle(13, 1.0, 0.84),
        handle(14, 1.2, 1.2, HandleKind::ClipEnd)
    });
}

std::shared_ptr<const TimeGridSnapshot> warpGrid()
{
    return grid({
        handle(20, 0.0, 0.0, HandleKind::ClipStart),
        handle(21, 1.0, 1.5),
        handle(22, 2.0, 2.0, HandleKind::ClipEnd)
    });
}

bool checkSlicePreservesLocalWarp()
{
    const auto original = warpGrid();
    if (original == nullptr)
        return false;

    const auto sliced = original->sliceToLocalRange(0.5, 1.5);
    if (sliced == nullptr || sliced->handles().size() != 3)
        return false;
    if (std::abs(sliced->totalDurationSeconds() - 1.0) > 1e-12)
        return false;
    // 内部 handle 保持父坐标（0.5, 0.75），局部斜率 1.5 不变；尾段延到总时长守恒。
    const auto& inner = sliced->handles()[1];
    if (std::abs(inner.source_seconds - 0.5) > 1e-12 || std::abs(inner.output_seconds - 0.75) > 1e-12)
        return false;
    if (std::abs(sliced->tauForward(0.25) - 0.375) > 1e-12)
        return false;
    const auto& last = sliced->handles().back();
    return last.kind == HandleKind::ClipEnd
        && std::abs(last.source_seconds - 1.0) < 1e-12
        && std::abs(last.output_seconds - 1.0) < 1e-12;
}

bool checkSliceIdentityAndEmptyWindow()
{
    const auto identity = TimeGridSnapshot::makeIdentity(2.0);
    if (identity == nullptr)
        return false;
    const auto slicedIdentity = identity->sliceToLocalRange(0.5, 1.5);
    if (slicedIdentity == nullptr || slicedIdentity->handles().size() != 2)
        return false;
    if (std::abs(slicedIdentity->totalDurationSeconds() - 1.0) > 1e-12)
        return false;
    if (std::abs(slicedIdentity->tauForward(0.3) - 0.3) > 1e-12)
        return false;

    // 窗口内没有内部 handle：守恒约束下退化为恒等。
    const auto flat = warpGrid()->sliceToLocalRange(0.0, 0.9);
    if (flat == nullptr || flat->handles().size() != 2)
        return false;
    return std::abs(flat->tauForward(0.45) - 0.45) < 1e-12;
}

bool checkSingleHandleClamp()
{
    const auto original = dragGrid();
    bool validationRejected = false;
    const auto result = planTimeGridDrag(
        original, 11, 0.4, 1.0, 11, {}, false, validationRejected);
    return result != nullptr
        && !validationRejected
        && result->handles()[1].output_seconds == 0.77
        && result->handles()[2].output_seconds == 0.8;
}

bool checkSelectedGroupTwoPassClamp()
{
    const auto original = dragGrid();
    bool validationRejected = false;
    const auto result = planTimeGridDrag(
        original, 11, 0.4, 1.0, 11, { 13 }, false, validationRejected);
    if (result == nullptr || validationRejected)
        return false;
    return result->handles()[1].output_seconds == 0.77
        && result->handles()[2].output_seconds == 0.8
        && result->handles()[3].output_seconds == 1.17
        && result->handles()[4].output_seconds == 1.2;
}

bool checkTightGroupRegionAborts()
{
    const auto original = grid({
        handle(20, 0.0, 0.0, HandleKind::ClipStart),
        handle(21, 0.2, 0.2),
        handle(22, 0.4, 0.21),
        handle(23, 0.6, 0.22),
        handle(24, 1.0, 0.6),
        handle(25, 1.2, 1.2, HandleKind::ClipEnd)
    });
    if (original == nullptr)
        return false;
    bool validationRejected = false;
    const auto result = planTimeGridDrag(
        original, 21, 0.2, 0.5, 21, { 22, 23 }, false, validationRejected);
    return result == nullptr && !validationRejected;
}

std::shared_ptr<const TimeGridSnapshot> insertGrid()
{
    return grid({
        handle(31, 0.0, 0.0, HandleKind::ClipStart),
        handle(47, 0.4, 0.3),
        handle(35, 0.8, 0.8),
        handle(39, 1.2, 1.2, HandleKind::ClipEnd)
    });
}

bool checkInsertMappingIdAndKind()
{
    const auto result = planTimeGridInsert(insertGrid(), 0.55);
    if (result.status != TimeGridInsertStatus::Inserted || result.snapshot == nullptr
        || result.insertedHandleId != 48 || result.snapshot->handles().size() != 5)
        return false;
    const auto& inserted = result.snapshot->handles()[2];
    return inserted.id == 48
        && inserted.kind == HandleKind::UserAdded
        && std::abs(inserted.source_seconds - 0.6) < 1e-12
        && inserted.output_seconds == 0.55;
}

bool checkInsertOutputAndSourceGapRejections()
{
    const auto outputGap = planTimeGridInsert(insertGrid(), 0.32);
    const auto sourceGap = planTimeGridInsert(insertGrid(), 0.4);
    return outputGap.status == TimeGridInsertStatus::OutputSpacing
        && outputGap.snapshot == nullptr
        && sourceGap.status == TimeGridInsertStatus::SourceSpacing
        && sourceGap.snapshot == nullptr;
}

bool checkInsertBoundariesRejected()
{
    const auto atStart = planTimeGridInsert(insertGrid(), 0.0);
    const auto atExistingHandle = planTimeGridInsert(insertGrid(), 0.3);
    const auto beyondEnd = planTimeGridInsert(insertGrid(), 1.25);
    return atStart.status == TimeGridInsertStatus::InvalidTime
        && atExistingHandle.status == TimeGridInsertStatus::OutputSpacing
        && beyondEnd.status == TimeGridInsertStatus::SourceSpacing;
}

bool checkDeleteSelectedHandleAndEndpoints()
{
    const auto original = insertGrid();
    const auto deleted = planTimeGridDelete(original, 47);
    const auto clipStart = planTimeGridDelete(original, 31);
    const auto clipEnd = planTimeGridDelete(original, 39);
    const auto missing = planTimeGridDelete(original, 99);
    return deleted.status == TimeGridDeleteStatus::Deleted
        && deleted.snapshot != nullptr
        && deleted.snapshot->handles().size() == 3
        && deleted.snapshot->handles()[1].id == 35
        && clipStart.status == TimeGridDeleteStatus::Endpoint
        && clipStart.snapshot == nullptr
        && clipEnd.status == TimeGridDeleteStatus::Endpoint
        && clipEnd.snapshot == nullptr
        && missing.status == TimeGridDeleteStatus::NotFound
        && missing.snapshot == nullptr;
}

bool checkResetRestoresSourceTimingAndPreservesHandles()
{
    auto handles = insertGrid()->handles();
    handles[1].confidence = Confidence::High;
    handles[2].kind = HandleKind::OnsetVoiced;
    handles[2].output_seconds = 0.9;
    const auto original = grid(std::move(handles));
    const auto reset = planTimeGridReset(original);
    if (reset == nullptr || !reset->isIdentity() || original->isIdentity()
        || reset->handles().size() != original->handles().size())
        return false;

    for (size_t i = 0; i < original->handles().size(); ++i) {
        const auto& before = original->handles()[i];
        const auto& after = reset->handles()[i];
        if (after.id != before.id || after.source_seconds != before.source_seconds
            || after.kind != before.kind || after.confidence != before.confidence)
            return false;
    }
    return reset->totalDurationSeconds() == original->totalDurationSeconds()
        && original->tauForward(0.4) == 0.3
        && reset->tauForward(0.4) == 0.4
        && planTimeGridReset(reset) == nullptr
        && planTimeGridReset(nullptr) == nullptr;
}

bool checkResetOnlyChangesAnchorsWithinClipRange()
{
    const auto original = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.4, 0.46),
        handle(3, 0.8, 1.05),
        handle(4, 1.3, 1.45),
        handle(5, 2.0, 2.0, HandleKind::ClipEnd)
    });
    const auto left = planTimeGridReset(original, juce::Range<double>{0.0, 1.0});
    const auto right = planTimeGridReset(original, juce::Range<double>{1.0, 2.0});
    return left != nullptr && right != nullptr
        && left->handles()[1].output_seconds == 0.4
        && left->handles()[2].output_seconds == 0.8
        && left->handles()[3].output_seconds == 1.45
        && right->handles()[1].output_seconds == 0.46
        && right->handles()[2].output_seconds == 0.8
        && right->handles()[3].output_seconds == 1.3
        && planTimeGridReset(left, juce::Range<double>{0.0, 1.0}) == nullptr;
}

bool checkResetClearsStretchFromLoneCrossBoundaryAnchor()
{
    const auto original = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.8, 1.05),
        handle(3, 2.0, 2.0, HandleKind::ClipEnd)
    });
    const auto left = planTimeGridReset(original, juce::Range<double>{0.0, 1.0});
    const auto right = planTimeGridReset(original, juce::Range<double>{1.0, 2.0});
    return original != nullptr
        && !original->isIdentityInOutputRange(0.0, 1.0)
        && !original->isIdentityInOutputRange(1.0, 2.0)
        && left != nullptr && left->isIdentity()
        && right != nullptr && right->isIdentity();
}

bool checkResetClampsBoundaryStretchAndResetsInterior()
{
    const auto original = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.4, 0.44),
        handle(3, 0.8, 1.03),
        handle(4, 1.0, 1.37),
        handle(5, 2.0, 2.0, HandleKind::ClipEnd)
    });
    const juce::Range<double> clip{0.0, 1.0};
    const auto reset = planTimeGridReset(original, clip);
    return reset != nullptr
        && reset->handles()[1].output_seconds == 0.4
        && std::abs(reset->handles()[2].output_seconds - 0.97) < 1e-12
        && reset->handles()[3].output_seconds == 1.37
        && planTimeGridReset(reset, clip) == nullptr;
}

} // namespace

int main()
{
    const bool remoteBoundary = checkRemoteZeroBoundaryInLocalRender();
    const bool fullClip = checkLocalCorrectionMatchesFullClip();
    const bool disjoint = checkDisjointRecomputeKeepsSlideTail();
    if (!remoteBoundary)
        std::cerr << "Local rendering ignored a distant zero-width clipping boundary\n";
    if (!disjoint)
        std::cerr << "A later disjoint correction range flattened the earlier slide tail\n";
    if (!remoteBoundary || !fullClip || !disjoint)
        return 1;
    std::cout << "Local correction matches a full render frame for frame across 120 seeded edits.\n";
    if (!checkResizeUpdatesSlideClippedByZeroTransition()) {
        std::cerr << "Resizing next to a zero-width transition left the previous slide stale\n";
        return 1;
    }
    std::cout << "Resize updates the preceding slide at a moved zero-width boundary.\n";
    const bool edit = checkOrdinaryEditRewritesExtendedTransition();
    const bool zero = checkZeroTransitionBlocksPreviousBlend();
    if (!edit)
        std::cerr << "Ordinary pitch edit left stale transition on neighbouring note\n";
    if (!zero)
        std::cerr << "Previous blend leaked across a zero-width boundary\n";
    if (!edit || !zero)
        return 1;
    std::cout << "Ordinary pitch edits rewrite extended transitions; zero-width boundaries stop neighbouring blends.\n";
    if (!checkOutgoingTransitionOverride()) {
        std::cerr << "Pitch transition override, Auto, off, or neighbouring write ranges failed\n";
        return 1;
    }
    std::cout << "Pitch transition: Auto, longer and zero-width spans and neighbouring writes.\n";
    if (!checkFreshImportedF0Origin()) {
        std::cerr << "Fresh imported F0 inherited the saved clip origin\n";
        return 1;
    }
    if (!checkRegeneratedNoteOrigins()) {
        std::cerr << "Regenerated notes lost the sliced F0 origin\n";
        return 1;
    }
    if (!checkTransitionUsesNoteOwnershipGrid()) {
        std::cerr << "Pitch transitions shifted relative to note ownership on an offset F0 grid\n";
        return 1;
    }
    if (!checkSingleHandleClamp()) {
        std::cerr << "TimeGrid single-handle clamp failed\n";
        return 1;
    }
    if (!checkSelectedGroupTwoPassClamp()) {
        std::cerr << "TimeGrid selected-group two-pass clamp failed\n";
        return 1;
    }
    if (!checkTightGroupRegionAborts()) {
        std::cerr << "TimeGrid tight group region abort failed\n";
        return 1;
    }
    if (!checkInsertMappingIdAndKind()) {
        std::cerr << "TimeGrid insert mapping/id/kind failed\n";
        return 1;
    }
    if (!checkInsertOutputAndSourceGapRejections()) {
        std::cerr << "TimeGrid insert spacing rejection failed\n";
        return 1;
    }
    if (!checkInsertBoundariesRejected()) {
        std::cerr << "TimeGrid insert boundary rejection failed\n";
        return 1;
    }
    if (!checkSlicePreservesLocalWarp()) {
        std::cerr << "TimeGrid slice local warp failed\n";
        return 1;
    }
    if (!checkSliceIdentityAndEmptyWindow()) {
        std::cerr << "TimeGrid slice identity/empty window failed\n";
        return 1;
    }
    if (!checkDeleteSelectedHandleAndEndpoints()) {
        std::cerr << "TimeGrid selected-handle delete failed\n";
        return 1;
    }
    if (!checkResetRestoresSourceTimingAndPreservesHandles()) {
        std::cerr << "TimeGrid reset failed\n";
        return 1;
    }
    if (!checkResetOnlyChangesAnchorsWithinClipRange()) {
        std::cerr << "TimeGrid clip-scoped reset failed\n";
        return 1;
    }
    if (!checkResetClearsStretchFromLoneCrossBoundaryAnchor()) {
        std::cerr << "TimeGrid cross-boundary anchor reset failed\n";
        return 1;
    }
    if (!checkResetClampsBoundaryStretchAndResetsInterior()) {
        std::cerr << "TimeGrid clip-scoped reset boundary clamp failed\n";
        return 1;
    }
    return 0;
}
