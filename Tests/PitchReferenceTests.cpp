#include "Reference/PitchReferenceSnapshot.h"
#include "Reference/ReferenceHarmony.h"
#include "Reference/ReferenceLeadRange.h"
#include "UI/PianoRoll/PianoRollTimeMap.h"
#include "Utils/EditorUiSync.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>

namespace {
using namespace OpenTune;

bool testReferenceHarmonyRequiresRepeatedCompetingPeaks()
{
    constexpr int frames = 220;
    constexpr int bins = 360;
    std::vector<float> activations(frames * bins, 0.0f);
    for (int t = 0; t < frames; ++t)
    {
        activations[t * bins + 150] = 0.8f;
        activations[t * bins + 155] = 0.3f;
        activations[t * bins + 210] = 0.5f;
        activations[t * bins + 179] = 0.10f;
    }
    const auto detected = [&] { return ReferenceHarmony::detect(activations.data(), frames, 0.006f); };
    if (detected())
        return false;
    for (int t = 0; t < 6; ++t)
    {
        activations[t * bins + 179] = 0.3f;
        activations[(120 + t) * bins + 179] = 0.3f;
    }
    if (detected())
        return false;
    for (int t = 6; t < 12; ++t)
        activations[(120 + t) * bins + 179] = 0.3f;
    return detected();
}

bool testSoloTrimDoesNotInheritWholeSourceHarmony()
{
    using ReferenceLeadIsolation::resolveUsedRange;
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 1.0, 2.0, HandleKind::UserAdded},
        {3, 3.0, 3.0, HandleKind::ClipEnd},
    });
    if (!grid)
        return false;
    const auto full = resolveUsedRange({0.0, 3.0, 0.0, 3.0}, *grid, 5.0, 8.0, 100.0, 480, 320);
    const auto solo = resolveUsedRange({4.0, 2.0, 0.0, 2.0}, *grid, 5.0, 8.0, 100.0, 480, 320);
    if (!full || !solo || !full->coversOriginalAnalysis || solo->coversOriginalAnalysis
        || solo->start != 20 || solo->length != 100)
        return false;

    constexpr int bins = 360;
    std::vector<float> activations(320 * bins, 0.0f);
    for (int i = 20; i < 320; ++i)
    {
        activations[i * bins + 150] = 0.8f;
        if (i >= 120)
            activations[i * bins + 179] = 0.3f;
    }
    const auto detects = [&](const auto& range) {
        return ReferenceHarmony::detect(activations.data() + range.start * bins, range.length, 0.006f);
    };
    return detects(*full) && !detects(*solo);
}

bool testSharedContentUsesSeparateCacheEntriesForDifferentTrims()
{
    using namespace ReferenceLeadIsolation;
    const auto grid = TimeGridSnapshot::makeIdentity(3.0);
    const auto left = resolveUsedRange({0.0, 1.0, 0.0, 1.0}, *grid, 5.0, 8.0, 100.0, 500, 300);
    const auto right = resolveUsedRange({1.0, 1.0, 1.0, 1.0}, *grid, 5.0, 8.0, 100.0, 500, 300);
    const auto moved = resolveUsedRange({9.0, 1.0, 1.0, 1.0}, *grid, 5.0, 8.0, 100.0, 500, 300);
    if (!left || !right || !moved || right->pitchOriginSeconds != 1.0)
        return false;
    const ContentKey content{DomainKind::ARAAudioModification, 1};
    const std::map<CacheKey, bool> cache{{left->cacheKey(content), false}, {right->cacheKey(content), true}};
    return cache.size() == 2 && !cache.at(left->cacheKey(content)) && cache.at(moved->cacheKey(content));
}

double pitchErrorCents(float actual, float expected)
{
    if (actual <= 0.0f || expected <= 0.0f)
        return 1.0e9;
    return std::abs(1200.0 * std::log2(static_cast<double>(actual) / expected));
}

bool nearPitch(float actual, float expected, double toleranceCents = 0.5)
{
    return pitchErrorCents(actual, expected) <= toleranceCents;
}

bool segmentNearPitch(const PitchCorrectionSegment& segment, const std::vector<float>& expected,
                      double toleranceCents = 0.5)
{
    if (segment.f0Data.size() != expected.size())
        return false;
    for (size_t i = 0; i < expected.size(); ++i) {
        if (!nearPitch(segment.f0Data[i], expected[i], toleranceCents))
            return false;
    }
    return true;
}

bool testTrimmedReferenceUsesWarpAndPlacement()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 1.0, 1.5, HandleKind::UserAdded},
        {3, 3.0, 3.0, HandleKind::ClipEnd},
    });
    if (!grid)
        return false;
    const PitchReferenceSnapshot reference{{10.0, 2.0, 0.5, 2.0}, grid, nullptr};
    ViewMapper view;
    view.visibleStartSeconds = 10.0;
    view.pixelsPerSecond = 100.0;
    view.contentStartX = 40;
    const PianoRollTimeMap map(reference.projection, *reference.timeGrid, view);
    return map.sourceToX(1.0) == 140 && std::abs(map.xToSource(140) - 1.0) < 1.0e-9;
}

bool testEffectivePitchAndChangeDetection()
{
    const auto curve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>{100.0f, 110.0f, 0.0f, 120.0f}, std::vector<float>{},
        std::vector<PitchCorrectionSegment>{{1, 2, {180.0f}}}, 160, 16000.0);
    const PitchReferenceSnapshot reference{{2.0, 1.0, 0.0, 1.0}, nullptr, curve, 2.0f};
    std::vector<float> effective;
    curve->forEachEffectiveF0Span(0, 10, reference.originalPitchRatio,
        [&](int, const float* data, int count, float gain) {
            for (int i = 0; i < count; ++i)
                effective.push_back(data[i] * gain);
        });
    auto next = reference;
    if (!(reference == next) || effective != std::vector<float>{200.0f, 180.0f, 0.0f, 240.0f})
        return false;

    next.projection.timelineStartSeconds += 1.0;
    if (reference == next)
        return false;
    next = reference;
    next.curve = std::make_shared<const PitchCurveSnapshot>(*curve);
    if (reference == next)
        return false;
    next = reference;
    next.originalPitchRatio = 1.0f;
    return !(reference == next);
}

auto makeCurve(std::vector<float> original, std::vector<PitchCorrectionSegment> segments = {},
               int hopSize = 1, double sampleRate = 4.0)
{
    return std::make_shared<const PitchCurveSnapshot>(std::move(original), std::vector<float>{},
                                                      std::move(segments), hopSize, sampleRate);
}

bool testReferenceBlobSegmentationUsesEffectivePitchAndOrigin()
{
    const double origin = 1.25;
    const auto curve = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(30, 220.0f), std::vector<float>{},
        std::vector<PitchCorrectionSegment>{{10, 20, std::vector<float>(10, 330.0f)},
                                            {20, 30, std::vector<float>(10, 0.0f)}},
        160, 16000.0, 0, std::vector<F0FrameRange>{}, origin);
    PitchReferenceSnapshot reference{{0.0, 1.0, 1.0, 1.0}, TimeGridSnapshot::makeIdentity(2.0),
                                     curve, 2.0f};
    reference.notes = segmentPitchReferenceNotes(*curve, reference.originalPitchRatio);
    if (reference.notes.size() != 2 || !nearPitch(reference.notes[0].getAdjustedPitch(), 440.0f)
        || !nearPitch(reference.notes[1].getAdjustedPitch(), 330.0f)
        || std::abs(reference.notes[0].startTime - origin) > 1.0e-9
        || std::abs(reference.notes[1].startTime - (origin + 0.1)) > 1.0e-9
        || reference.notes[1].endTime >= origin + 0.3)
        return false;

    auto edited = reference;
    edited.notes[0].pitchOffset += 1.0f;
    return !(reference == edited);
}

bool testReferenceBlobsPreserveStoredTopologyForManualPitchCorrections()
{
    std::vector<float> original(90, 220.0f);
    std::fill(original.begin() + 30, original.begin() + 60, 440.0f);
    Note corrected;
    corrected.endTime = 0.3;
    corrected.pitch = 220.0f;
    corrected.pitchOffset = 1.0f;
    Note unaffected;
    unaffected.startTime = 0.6;
    unaffected.endTime = 0.9;
    unaffected.pitch = 220.0f;
    unaffected.pitchOffset = -1.0f;
    const std::vector<Note> stored{corrected, unaffected};
    using Source = PitchCorrectionSegment::Source;
    const auto curveWith = [&](Source source) {
        return makeCurve(original, {{10, 20, std::vector<float>(10, 330.0f), source}}, 160, 16000.0);
    };
    const auto grid = TimeGridSnapshot::makeIdentity(0.9);
    for (const auto source : {Source::HandDraw, Source::LineAnchor}) {
        const PitchReferenceSnapshot reference{{0.0, 0.9, 0.0, 0.9}, grid, curveWith(source)};
        const auto notes = projectStoredPitchReferenceNotes(reference, stored);
        if (notes.size() != 2 || !nearPitch(notes[0].getAdjustedPitch(), 330.0f)
            || notes[0].startTime != corrected.startTime || notes[0].endTime != corrected.endTime
            || notes[1].startTime != unaffected.startTime || notes[1].endTime != unaffected.endTime
            || notes[1].pitch != unaffected.pitch || notes[1].pitchOffset != unaffected.pitchOffset
            || !projectStoredPitchReferenceNotes(reference, {}).empty())
            return false;
    }
    const PitchReferenceSnapshot reference{{0.0, 0.9, 0.0, 0.9}, grid, curveWith(Source::NoteBased)};
    const auto noteBased = projectStoredPitchReferenceNotes(reference, stored);
    return noteBased.size() == 2 && noteBased[0].pitch == corrected.pitch
        && noteBased[0].pitchOffset == corrected.pitchOffset;
}

bool testReferenceBlobPitchIgnoresManualFramesOutsideWarpedTrim()
{
    const auto grid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.2, 0.4, HandleKind::UserAdded},
        {3, 0.4, 0.5, HandleKind::UserAdded},
        {4, 0.9, 0.9, HandleKind::ClipEnd},
    });
    if (!grid)
        return false;

    std::vector<float> correction(15, 330.0f);
    std::fill(correction.begin() + 10, correction.end(), 440.0f);
    const auto curve = makeCurve(std::vector<float>(90, 220.0f),
        {{10, 25, correction, PitchCorrectionSegment::Source::HandDraw}}, 160, 16000.0);
    Note note;
    note.endTime = 0.6;
    note.pitch = 220.0f;
    const std::vector<Note> stored{note};
    PitchReferenceSnapshot reference{{4.0, 0.5, 0.4, 0.5}, grid, curve};
    const auto partiallyCropped = projectStoredPitchReferenceNotes(reference, stored);
    if (partiallyCropped.size() != 1 || !nearPitch(partiallyCropped[0].getAdjustedPitch(), 440.0f))
        return false;

    reference.projection = {4.0, 0.4, 0.5, 0.4};
    const auto fullyCropped = projectStoredPitchReferenceNotes(reference, stored);
    return fullyCropped.size() == 1 && nearPitch(fullyCropped[0].getAdjustedPitch(), note.pitch);
}

bool testTuneUsesCroppedReferencePitchOrigin()
{
    const auto targetGrid = TimeGridSnapshot::makeIdentity(1.0);
    const auto referenceGrid = TimeGridSnapshot::makeIdentity(2.0);
    const PitchReferenceSnapshot target{{0.0, 1.0, 0.0, 1.0}, targetGrid, makeCurve({200, 200, 200, 200})};
    const auto isolated = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>{225, 225, 225, 225}, std::vector<float>{}, std::vector<PitchCorrectionSegment>{},
        1, 4.0, 0, std::vector<F0FrameRange>{}, 1.0);
    const PitchReferenceSnapshot reference{{0.0, 1.0, 1.0, 1.0}, referenceGrid, isolated};
    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, 4}});
    return plan.hasVoicedOverlap && plan.segments.size() == 1
        && segmentNearPitch(plan.segments.front(), {225, 225, 225, 225}, 0.1);
}

bool testTuneSkipsReferenceWhileLeadPitchIsPending()
{
    const auto grid = TimeGridSnapshot::makeIdentity(1.0);
    const PitchReferenceSnapshot target{{0.0, 1.0, 0.0, 1.0}, grid, makeCurve({200, 200, 200, 200})};
    const PitchReferenceSnapshot original{
        {0.0, 1.0, 0.0, 1.0}, grid, makeCurve({225, 225, 225, 225})};
    auto pending = original;
    pending.useIsolatedLeadPitch(makeCurve({}));
    const auto blocked = planPitchReferenceCorrection(target, {pending}, {{0, 4}});
    auto mixedWhilePending = original;
    mixedWhilePending.leadPitchPending = true;
    const auto mixedBlocked = planPitchReferenceCorrection(target, {mixedWhilePending}, {{0, 4}});
    const auto fallback = planPitchReferenceCorrection(target, {original}, {{0, 4}});

    auto ready = original;
    ready.useIsolatedLeadPitch(makeCurve({250, 250, 250, 250}));
    const auto completed = planPitchReferenceCorrection(target, {pending, ready}, {{0, 4}});
    return pending.leadPitchPending && pending.curve == nullptr
        && !ready.leadPitchPending
        && blocked.segments.empty() && !blocked.hasVoicedOverlap
        && mixedBlocked.segments.empty() && !mixedBlocked.hasVoicedOverlap
        && fallback.segments.size() == 1
        && segmentNearPitch(fallback.segments.front(), {225, 225, 225, 225}, 0.1)
        && completed.segments.size() == 1
        && segmentNearPitch(completed.segments.front(), {250, 250, 250, 250}, 0.1);
}

bool testReferenceFirstSelectionStillFocusesTheSelectedTarget()
{
    const auto grid = TimeGridSnapshot::makeIdentity(1.0);
    const PitchReferenceSnapshot earlier{{0.0, 1.0, 0.0, 1.0}, grid, makeCurve({200, 200, 200, 200})};
    const PitchReferenceSnapshot target{{2.0, 1.0, 0.0, 1.0}, grid, makeCurve({200, 200, 200, 200})};
    const PitchReferenceSnapshot guide{{2.0, 1.0, 0.0, 1.0}, grid, makeCurve({225, 225, 225, 225})};
    const std::vector assigned{&earlier, &target};
    const auto scope = resolveEditorPlaybackScope(assigned, {&guide, &target});
    if (scope != std::vector{&target, &earlier}
        || resolveEditorPlaybackScope(assigned, {&guide}) != assigned
        || resolveEditorPlaybackScope<PitchReferenceSnapshot const>({}, {&target}) != std::vector{&target})
        return false;

    const auto plan = planPitchReferenceCorrection(*scope.front(), {guide}, {{0, 4}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || !segmentNearPitch(plan.segments[0], {225, 225, 225, 225}, 0.1))
        return false;

    auto corrected = target;
    corrected.curve = makeCurve({200, 200, 200, 200}, plan.segments);
    const auto repeated = planPitchReferenceCorrection(corrected, {guide}, {{0, 4}});
    return repeated.hasVoicedOverlap && repeated.segments.empty();
}

bool testTuneMatchesChromaticPitchAcrossTrimAndWarp()
{
    const auto targetGrid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 1.0, 2.0, HandleKind::UserAdded},
        {3, 4.0, 4.0, HandleKind::ClipEnd},
    });
    const auto referenceGrid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 1.0, 2.0, HandleKind::UserAdded},
        {3, 3.0, 3.0, HandleKind::ClipEnd},
    });
    const float cSharp4 = 277.18263f;
    const float eFlat4 = 311.12698f;
    const PitchReferenceSnapshot target{{10.0, 2.0, 1.0, 2.0}, targetGrid,
        makeCurve({260, 260, 260, 260, 260, 260, 260, 260}, {}, 2)};
    const std::vector<PitchReferenceSnapshot> references{
        {{10.0, 1.25, 1.0, 1.25}, referenceGrid,
         makeCurve({180, 170, cSharp4 / 2.0f, 210, 100, 190}, {{4, 5, {eFlat4}}}), 2.0f},
    };
    const auto plan = planPitchReferenceCorrection(target, references, {{1, 2}, {2, 3}});
    return plan.hasVoicedOverlap && plan.segments.size() == 2
        && plan.segments[0].startFrame == 1 && plan.segments[0].endFrame == 2
        && segmentNearPitch(plan.segments[0], {cSharp4}, 0.1)
        && plan.segments[1].startFrame == 2 && plan.segments[1].endFrame == 3
        && segmentNearPitch(plan.segments[1], {eFlat4}, 0.1)
        && target.curve->getCorrectionSegments().empty()
        && references[0].curve->getCorrectionSegments()[0].f0Data == std::vector<float>{eFlat4};
}

bool testTuneSkipsUnselectedAndUnvoicedFrames()
{
    const auto grid = TimeGridSnapshot::makeIdentity(2.0);
    const PitchReferenceSnapshot target{{0.0, 2.0, 0.0, 2.0}, grid,
        makeCurve({200, 200, 200, 200, 200, 200, 0, 200}, {{1, 7, {201, 202, 203, 204, 205, 206}}})};
    const std::vector<PitchReferenceSnapshot> references{
        {{0.0, 1.0, 0.0, 1.0}, grid, makeCurve({300, 0, 302, 303, 999})},
        {{1.0, 1.0, 0.0, 1.0}, grid, makeCurve({304, 305, 306, 307})},
    };
    const auto plan = planPitchReferenceCorrection(target, references, {{0, 2}, {3, 8}});
    return plan.hasVoicedOverlap && plan.segments.size() == 3
        && plan.segments[0].startFrame == 0 && plan.segments[0].endFrame == 1
        && segmentNearPitch(plan.segments[0], {150}, 0.1)
        && plan.segments[1].startFrame == 3 && plan.segments[1].endFrame == 6
        && segmentNearPitch(plan.segments[1], {152.0f, 152.0f, 152.0f}, 0.1)
        && plan.segments[2].startFrame == 7 && plan.segments[2].endFrame == 8
        && segmentNearPitch(plan.segments[2], {153.5f}, 0.1);
}

bool testConstantTargetMovesPitchCenterWithoutChangingRegister()
{
    const auto grid = TimeGridSnapshot::makeIdentity(1.0);
    const PitchReferenceSnapshot target{{0.0, 1.0, 0.0, 1.0}, grid, makeCurve({200, 200, 200, 200})};
    const PitchReferenceSnapshot reference{{0.0, 1.0, 0.0, 1.0}, grid, makeCurve({220, 220, 220, 220})};
    const PitchReferenceSnapshot octaveReference{{0.0, 1.0, 0.0, 1.0}, grid, makeCurve({410, 410, 410, 410})};
    const PitchReferenceSnapshot exactOctave{{0.0, 1.0, 0.0, 1.0}, grid, makeCurve({400, 400, 400, 400})};

    const auto musical = planPitchReferenceCorrection(target, {reference}, {{0, 4}});
    if (!musical.hasVoicedOverlap || musical.segments.size() != 1
        || !segmentNearPitch(musical.segments[0], {220, 220, 220, 220}, 0.1))
        return false;

    const auto octave = planPitchReferenceCorrection(target, {octaveReference}, {{0, 4}});
    if (!octave.hasVoicedOverlap || octave.segments.size() != 1
        || !segmentNearPitch(octave.segments[0], {205, 205, 205, 205}, 0.1))
        return false;

    const auto alreadyPitchClass = planPitchReferenceCorrection(target, {exactOctave}, {{0, 4}});
    return alreadyPitchClass.hasVoicedOverlap && alreadyPitchClass.segments.empty();
}

bool testRunStartHoldsNearestStableOffset()
{
    constexpr int frameCount = 80;
    constexpr int rangeStartFrame = 20;
    constexpr int changeFrame = 23;
    constexpr double frameSeconds = 0.01;
    constexpr double baseHz = 200.0;
    const float firstReferenceHz = 220.0f;
    const float secondReferenceHz = static_cast<float>(firstReferenceHz * std::exp2(100.0 / 1200.0));

    std::vector<float> referenceF0(frameCount);
    for (int i = 0; i < frameCount; ++i)
        referenceF0[static_cast<size_t>(i)] = i < changeFrame ? firstReferenceHz : secondReferenceHz;
    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::vector<float>(frameCount, static_cast<float>(baseHz)), {}, 1, 100.0)};
    target.notes = {{0.0, duration, static_cast<float>(baseHz)}};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{rangeStartFrame, frameCount}});
    constexpr int outputFrameCount = frameCount - rangeStartFrame;
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].startFrame != rangeStartFrame || plan.segments[0].endFrame != frameCount
        || plan.segments[0].f0Data.size() != static_cast<size_t>(outputFrameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    return nearPitch(corrected[0], secondReferenceHz, 2.0)
        && nearPitch(corrected[1], secondReferenceHz, 2.0)
        && nearPitch(corrected[2], secondReferenceHz, 2.0)
        && nearPitch(corrected[changeFrame + 10 - rangeStartFrame], secondReferenceHz, 2.0)
        && nearPitch(corrected[outputFrameCount - 1], secondReferenceHz, 2.0);
}

bool testOrnamentBriefReturnDoesNotHideSustainedReferenceStep()
{
    constexpr int frameCount = 90;
    constexpr int ornamentStartFrame = 20;
    constexpr int ornamentEndFrame = 26;
    constexpr int stepFrame = 34;
    constexpr double frameSeconds = 0.01;
    constexpr double baseHz = 200.0;
    const float firstReferenceHz = 220.0f;
    const float ornamentHz = static_cast<float>(firstReferenceHz * std::exp2(150.0 / 1200.0));
    const float secondReferenceHz = static_cast<float>(firstReferenceHz * std::exp2(100.0 / 1200.0));

    std::vector<float> referenceF0(frameCount, firstReferenceHz);
    for (int i = ornamentStartFrame; i < ornamentEndFrame; ++i)
        referenceF0[static_cast<size_t>(i)] = ornamentHz;
    for (int i = stepFrame; i < frameCount; ++i)
        referenceF0[static_cast<size_t>(i)] = secondReferenceHz;
    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::vector<float>(frameCount, static_cast<float>(baseHz)), {}, 1, 100.0)};
    target.notes = {{0.0, duration, static_cast<float>(baseHz)}};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].startFrame != 0 || plan.segments[0].endFrame != frameCount
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    double previousOffsetCents = -std::numeric_limits<double>::infinity();
    for (const float hz : corrected) {
        const double offsetCents = 1200.0 * std::log2(hz / baseHz);
        if (offsetCents + 0.01 < previousOffsetCents)
            return false;
        previousOffsetCents = offsetCents;
    }
    return nearPitch(corrected[2], firstReferenceHz, 1.0)
        && nearPitch(corrected[stepFrame + 10], secondReferenceHz, 2.0)
        && nearPitch(corrected[frameCount - 1], secondReferenceHz, 2.0);
}

bool testNoteBoundaryReferenceOvershootIsNotAnAnchor()
{
    constexpr int frameCount = 100;
    constexpr int boundaryFrame = 40;
    constexpr int overshootEndFrame = 45;
    constexpr double frameSeconds = 0.01;
    constexpr double baseHz = 200.0;
    const float firstReferenceHz = 220.0f;
    const float secondReferenceHz = static_cast<float>(firstReferenceHz * std::exp2(100.0 / 1200.0));
    const float overshootHz = static_cast<float>(secondReferenceHz * std::exp2(120.0 / 1200.0));

    std::vector<float> referenceF0(frameCount);
    for (int i = 0; i < frameCount; ++i) {
        referenceF0[static_cast<size_t>(i)] = i < boundaryFrame ? firstReferenceHz
            : i < overshootEndFrame ? overshootHz : secondReferenceHz;
    }
    const double duration = frameCount * frameSeconds;
    const double boundarySeconds = boundaryFrame * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::vector<float>(frameCount, static_cast<float>(baseHz)), {}, 1, 100.0)};
    target.notes = {
        {0.0, boundarySeconds, static_cast<float>(baseHz)},
        {boundarySeconds, duration, static_cast<float>(baseHz)},
    };
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].startFrame != 0 || plan.segments[0].endFrame != frameCount
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const double firstOffsetCents = 1200.0 * std::log2(firstReferenceHz / baseHz);
    const double secondOffsetCents = 1200.0 * std::log2(secondReferenceHz / baseHz);
    const auto& corrected = plan.segments[0].f0Data;
    for (int i = boundaryFrame; i < overshootEndFrame; ++i) {
        const double outputOffsetCents = 1200.0 * std::log2(corrected[i] / baseHz);
        if (outputOffsetCents < firstOffsetCents - 2.0 || outputOffsetCents > secondOffsetCents + 2.0)
            return false;
    }
    return nearPitch(corrected[10], firstReferenceHz, 2.0)
        && nearPitch(corrected[frameCount - 10], secondReferenceHz, 2.0)
        && nearPitch(corrected[frameCount - 1], secondReferenceHz, 2.0);
}

bool testShortLeadingReferenceNoteDoesNotBecomeStableAnchor()
{
    constexpr int frameCount = 60;
    constexpr int boundaryFrame = 8;
    constexpr double frameSeconds = 0.01;
    constexpr double baseHz = 200.0;
    const float firstReferenceHz = 220.0f;
    const float secondReferenceHz = static_cast<float>(firstReferenceHz * std::exp2(100.0 / 1200.0));

    std::vector<float> referenceF0(frameCount);
    for (int i = 0; i < frameCount; ++i)
        referenceF0[static_cast<size_t>(i)] = i < boundaryFrame ? firstReferenceHz : secondReferenceHz;
    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::vector<float>(frameCount, static_cast<float>(baseHz)), {}, 1, 100.0)};
    target.notes = {{0.0, duration, static_cast<float>(baseHz)}};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].startFrame != 0 || plan.segments[0].endFrame != frameCount
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    return nearPitch(corrected[2], secondReferenceHz, 2.0)
        && nearPitch(corrected[boundaryFrame - 2], secondReferenceHz, 2.0)
        && nearPitch(corrected[boundaryFrame + 10], secondReferenceHz, 2.0)
        && nearPitch(corrected[frameCount - 1], secondReferenceHz, 2.0);
}

bool testShortReferenceOrnamentDoesNotBecomeTargetOrnament()
{
    constexpr int frameCount = 100;
    constexpr int ornamentStartFrame = 45;
    constexpr int ornamentEndFrame = 51;
    constexpr double frameSeconds = 0.01;
    constexpr double baseHz = 200.0;
    constexpr double referenceHz = 220.0;
    const float ornamentHz = static_cast<float>(referenceHz * std::exp2(150.0 / 1200.0));

    std::vector<float> referenceF0(frameCount, static_cast<float>(referenceHz));
    for (int i = ornamentStartFrame; i < ornamentEndFrame; ++i)
        referenceF0[static_cast<size_t>(i)] = ornamentHz;
    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::vector<float>(frameCount, static_cast<float>(baseHz)), {}, 1, 100.0)};
    target.notes = {{0.0, duration, static_cast<float>(baseHz)}};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].startFrame != 0 || plan.segments[0].endFrame != frameCount
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    double maximumDeviationCents = 0.0;
    for (const float hz : plan.segments[0].f0Data)
        maximumDeviationCents = std::max(maximumDeviationCents,
                                         pitchErrorCents(hz, static_cast<float>(referenceHz)));
    return nearPitch(plan.segments[0].f0Data[10], static_cast<float>(referenceHz), 1.0)
        && nearPitch(plan.segments[0].f0Data[89], static_cast<float>(referenceHz), 1.0)
        && maximumDeviationCents < 40.0;
}

bool testLegatoRunKeepsTargetShape()
{
    constexpr int noteCount = 6;
    constexpr int framesPerNote = 9;
    constexpr int frameCount = noteCount * framesPerNote;
    constexpr double frameSeconds = 0.01;
    const std::vector<float> targetNotes{200.0f, 240.0f, 180.0f, 300.0f, 220.0f, 280.0f};
    std::vector<float> referenceNotes;
    referenceNotes.reserve(noteCount);
    for (const float hz : targetNotes)
        referenceNotes.push_back(static_cast<float>(hz * std::exp2(80.0 / 1200.0)));
    const std::vector<int> onsetShifts{2, 3, 2, 3, 2, 3};
    std::vector<float> targetF0;
    targetF0.reserve(frameCount);
    std::vector<Note> targetNotesForSnapshot;
    for (int noteIndex = 0; noteIndex < noteCount; ++noteIndex) {
        const int start = noteIndex * framesPerNote;
        const int end = start + framesPerNote;
        targetNotesForSnapshot.push_back({start * frameSeconds, end * frameSeconds,
                                          targetNotes[static_cast<size_t>(noteIndex)]});
        targetF0.insert(targetF0.end(), framesPerNote, targetNotes[static_cast<size_t>(noteIndex)]);
    }
    std::vector<float> referenceF0(frameCount, referenceNotes.back());
    for (int noteIndex = 0; noteIndex < noteCount; ++noteIndex) {
        const int start = noteIndex * framesPerNote + onsetShifts[static_cast<size_t>(noteIndex)];
        const int end = noteIndex + 1 == noteCount ? frameCount
            : (noteIndex + 1) * framesPerNote + onsetShifts[static_cast<size_t>(noteIndex + 1)];
        for (int frame = start; frame < end; ++frame)
            referenceF0[static_cast<size_t>(frame)] = referenceNotes[static_cast<size_t>(noteIndex)];
    }
    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(targetF0), {}, 1, 100.0)};
    target.notes = std::move(targetNotesForSnapshot);
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].startFrame != 0 || plan.segments[0].endFrame != frameCount
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    double minimumOutputOffsetCents = std::numeric_limits<double>::infinity();
    double maximumOutputOffsetCents = -std::numeric_limits<double>::infinity();
    double minimumReferenceOffsetCents = std::numeric_limits<double>::infinity();
    double maximumReferenceOffsetCents = -std::numeric_limits<double>::infinity();
    const auto& corrected = plan.segments[0].f0Data;
    for (int i = 0; i < frameCount; ++i) {
        const double outputOffsetCents = 1200.0 * std::log2(
            static_cast<double>(corrected[static_cast<size_t>(i)]) / target.curve->getOriginalF0()[static_cast<size_t>(i)]);
        minimumOutputOffsetCents = std::min(minimumOutputOffsetCents, outputOffsetCents);
        maximumOutputOffsetCents = std::max(maximumOutputOffsetCents, outputOffsetCents);
    }
    for (int i = 0; i < frameCount; ++i) {
        const double referenceOffsetCents = 1200.0 * std::log2(
            static_cast<double>(reference.curve->getOriginalF0()[static_cast<size_t>(i)])
                / target.curve->getOriginalF0()[static_cast<size_t>(i)]);
        minimumReferenceOffsetCents = std::min(minimumReferenceOffsetCents, referenceOffsetCents);
        maximumReferenceOffsetCents = std::max(maximumReferenceOffsetCents, referenceOffsetCents);
    }
    return maximumOutputOffsetCents - minimumOutputOffsetCents < 2.0
        && maximumReferenceOffsetCents - minimumReferenceOffsetCents > 100.0;
}

bool testRunOffsetInterpolatesBetweenStablePassages()
{
    constexpr int stableFrames = 100;
    constexpr int noteCount = 6;
    constexpr int framesPerNote = 9;
    constexpr int runFrames = noteCount * framesPerNote;
    constexpr int runStartFrame = stableFrames;
    constexpr int runEndFrame = runStartFrame + runFrames;
    constexpr int frameCount = runEndFrame + stableFrames;
    constexpr double frameSeconds = 0.01;
    constexpr float beforeHz = 200.0f;
    constexpr float afterHz = 230.0f;
    const float beforeReferenceHz = static_cast<float>(beforeHz * std::exp2(30.0 / 1200.0));
    const float afterReferenceHz = static_cast<float>(afterHz * std::exp2(-20.0 / 1200.0));
    const std::vector<float> runNotes{280.0f, 190.0f, 300.0f, 210.0f, 270.0f, 200.0f};
    const std::vector<int> onsetShifts{2, 3, 2, 3, 2, 3};

    std::vector<float> targetF0(frameCount, beforeHz);
    std::vector<float> referenceF0(frameCount, beforeReferenceHz);
    std::vector<Note> targetNotes;
    targetNotes.push_back({0.0, runStartFrame * frameSeconds, beforeHz});
    for (int noteIndex = 0; noteIndex < noteCount; ++noteIndex) {
        const int start = runStartFrame + noteIndex * framesPerNote;
        const int end = start + framesPerNote;
        targetNotes.push_back({start * frameSeconds, end * frameSeconds,
                               runNotes[static_cast<size_t>(noteIndex)]});
        std::fill(targetF0.begin() + start, targetF0.begin() + end,
                  runNotes[static_cast<size_t>(noteIndex)]);
    }
    targetNotes.push_back({runEndFrame * frameSeconds, frameCount * frameSeconds, afterHz});
    std::fill(targetF0.begin() + runEndFrame, targetF0.end(), afterHz);
    std::fill(referenceF0.begin() + runStartFrame, referenceF0.begin() + runEndFrame,
              runNotes.back());
    for (int noteIndex = 0; noteIndex < noteCount; ++noteIndex) {
        const int start = runStartFrame + noteIndex * framesPerNote
            + onsetShifts[static_cast<size_t>(noteIndex)];
        const int end = noteIndex + 1 == noteCount ? runEndFrame
            : runStartFrame + (noteIndex + 1) * framesPerNote
                + onsetShifts[static_cast<size_t>(noteIndex + 1)];
        for (int frame = start; frame < end; ++frame)
            referenceF0[static_cast<size_t>(frame)] = runNotes[static_cast<size_t>(noteIndex)];
    }
    std::fill(referenceF0.begin() + runEndFrame, referenceF0.end(), afterReferenceHz);

    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(targetF0), {}, 1, 100.0)};
    target.notes = std::move(targetNotes);
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].startFrame != 0 || plan.segments[0].endFrame != frameCount
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    if (!nearPitch(corrected[40], beforeReferenceHz, 2.0)
        || !nearPitch(corrected[frameCount - 40], afterReferenceHz, 2.0))
        return false;
    double previousOffsetCents = std::numeric_limits<double>::infinity();
    for (int frame = runStartFrame; frame < runEndFrame; ++frame) {
        const double offsetCents = 1200.0 * std::log2(
            static_cast<double>(corrected[static_cast<size_t>(frame)])
                / target.curve->getOriginalF0()[static_cast<size_t>(frame)]);
        if (offsetCents > previousOffsetCents + 0.05
            || offsetCents > 30.0 + 2.0 || offsetCents < -20.0 - 2.0)
            return false;
        previousOffsetCents = offsetCents;
    }
    return true;
}

bool testReferenceOffsetRampUnwrapsAcrossTritone()
{
    constexpr int frameCount = 101;
    constexpr double frameSeconds = 0.01;
    constexpr float targetHz = 200.0f;
    constexpr double firstOffsetCents = 580.0;
    constexpr double lastOffsetCents = 620.0;
    std::vector<float> targetF0(frameCount, targetHz);
    std::vector<float> referenceF0;
    referenceF0.reserve(frameCount);
    for (int frame = 0; frame < frameCount; ++frame) {
        const double fraction = static_cast<double>(frame) / (frameCount - 1);
        const double offsetCents = firstOffsetCents + fraction * (lastOffsetCents - firstOffsetCents);
        referenceF0.push_back(static_cast<float>(targetHz * std::exp2(offsetCents / 1200.0)));
    }

    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(targetF0), {}, 1, 100.0)};
    target.notes.push_back({0.0, duration, targetHz});
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(referenceF0, {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    for (int frame = 0; frame < frameCount; ++frame) {
        const double toleranceCents = frame < 20 || frame >= frameCount - 20 ? 5.0 : 2.0;
        if (!nearPitch(corrected[static_cast<size_t>(frame)],
                referenceF0[static_cast<size_t>(frame)], toleranceCents))
            return false;
    }
    return true;
}

bool testSustainedOffsetRampPastSevenHundredHasNoOctaveDrop()
{
    constexpr int frameCount = 101;
    constexpr double frameSeconds = 0.01;
    constexpr float targetHz = 200.0f;
    constexpr double firstOffsetCents = 650.0;
    constexpr double lastOffsetCents = 760.0;
    std::vector<float> targetF0(frameCount, targetHz);
    std::vector<float> referenceF0;
    referenceF0.reserve(frameCount);
    for (int frame = 0; frame < frameCount; ++frame) {
        const double fraction = static_cast<double>(frame) / (frameCount - 1);
        const double offsetCents = firstOffsetCents
            + fraction * (lastOffsetCents - firstOffsetCents);
        referenceF0.push_back(static_cast<float>(
            targetHz * std::exp2(offsetCents / 1200.0)));
    }

    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(targetF0, {}, 1, 100.0)};
    target.notes.push_back({0.0, duration, targetHz});
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};
    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    for (int frame = 1; frame < frameCount; ++frame) {
        const double outputChangeCents = 1200.0 * std::log2(
            static_cast<double>(corrected[static_cast<size_t>(frame)])
                / corrected[static_cast<size_t>(frame - 1)]);
        const double targetChangeCents = 1200.0 * std::log2(
            static_cast<double>(targetF0[static_cast<size_t>(frame)])
                / targetF0[static_cast<size_t>(frame - 1)]);
        if (std::abs(outputChangeCents - targetChangeCents) > 20.0)
            return false;
    }
    return true;
}

bool testStableStretchKeepsUpperOffsetBranchAcrossFallingTritone()
{
    constexpr int frameCount = 101;
    constexpr double frameSeconds = 0.01;
    constexpr float targetHz = 200.0f;
    constexpr double firstOffsetCents = 615.0;
    constexpr double lastOffsetCents = 585.0;
    std::vector<float> targetF0(frameCount, targetHz);
    std::vector<float> referenceF0;
    referenceF0.reserve(frameCount);
    for (int frame = 0; frame < frameCount; ++frame) {
        const double fraction = static_cast<double>(frame) / (frameCount - 1);
        const double offsetCents = firstOffsetCents
            + fraction * (lastOffsetCents - firstOffsetCents);
        referenceF0.push_back(static_cast<float>(
            targetHz * std::exp2(offsetCents / 1200.0)));
    }

    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(targetF0, {}, 1, 100.0)};
    target.notes.push_back({0.0, duration, targetHz});
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(referenceF0, {}, 1, 100.0)};
    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    for (int frame = 0; frame < frameCount; ++frame) {
        const double toleranceCents = frame < 20 || frame >= frameCount - 20 ? 5.0 : 2.0;
        if (!nearPitch(corrected[static_cast<size_t>(frame)],
                referenceF0[static_cast<size_t>(frame)], toleranceCents))
            return false;
    }
    return true;
}

bool testReferenceOnsetGlideDoesNotSetStableOffsetBranch()
{
    constexpr int frameCount = 120;
    constexpr int glideFrames = 7;
    constexpr double frameSeconds = 0.01;
    constexpr float targetHz = 200.0f;
    constexpr double glideStartOffsetCents = 500.0;
    constexpr double glideEndOffsetCents = 700.0;
    constexpr double stableReferenceOffsetCents = 700.0;
    constexpr double stableFoldedOffsetCents = -500.0;
    std::vector<float> targetF0(frameCount, targetHz);
    std::vector<float> referenceF0;
    referenceF0.reserve(frameCount);
    for (int frame = 0; frame < frameCount; ++frame) {
        double offsetCents = stableReferenceOffsetCents;
        if (frame < glideFrames) {
            const double fraction = static_cast<double>(frame) / (glideFrames - 1);
            offsetCents = glideStartOffsetCents
                + fraction * (glideEndOffsetCents - glideStartOffsetCents);
        }
        referenceF0.push_back(static_cast<float>(targetHz * std::exp2(offsetCents / 1200.0)));
    }

    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(targetF0), {}, 1, 100.0)};
    target.notes.push_back({0.0, duration, targetHz});
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const float expectedStableHz = static_cast<float>(
        targetHz * std::exp2(stableFoldedOffsetCents / 1200.0));
    const auto& corrected = plan.segments[0].f0Data;
    return nearPitch(corrected[30], expectedStableHz, 2.0)
        && nearPitch(corrected[60], expectedStableHz, 2.0)
        && nearPitch(corrected[100], expectedStableHz, 2.0);
}

bool synchronizedNoteChangeKeepsOffsetContinuous(
    double beforeOffsetCents, double afterOffsetCents)
{
    constexpr int frameCount = 120;
    constexpr int boundaryFrame = frameCount / 2;
    constexpr double frameSeconds = 0.01;
    constexpr float beforeHz = 200.0f;
    const float afterHz = static_cast<float>(beforeHz * std::exp2(200.0 / 1200.0));
    std::vector<float> targetF0(frameCount, beforeHz);
    std::fill(targetF0.begin() + boundaryFrame, targetF0.end(), afterHz);
    std::vector<float> referenceF0;
    referenceF0.reserve(frameCount);
    for (int frame = 0; frame < frameCount; ++frame) {
        const float baseHz = targetF0[static_cast<size_t>(frame)];
        const double offsetCents = frame < boundaryFrame ? beforeOffsetCents : afterOffsetCents;
        referenceF0.push_back(static_cast<float>(baseHz * std::exp2(offsetCents / 1200.0)));
    }

    const double duration = frameCount * frameSeconds;
    const double boundaryTime = boundaryFrame * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(targetF0, {}, 1, 100.0)};
    target.notes = {{0.0, boundaryTime, beforeHz}, {boundaryTime, duration, afterHz}};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    const auto foldedDifference = [](double cents) {
        return cents - 1200.0 * std::floor((cents + 600.0) / 1200.0);
    };
    const double expectedAfterOffsetCents = foldedDifference(afterOffsetCents);
    for (int frame = 0; frame < frameCount; ++frame) {
        if (frame >= 20 && frame < boundaryFrame - 20) {
            const double correctionCents = 1200.0 * std::log2(
                static_cast<double>(corrected[static_cast<size_t>(frame)])
                    / targetF0[static_cast<size_t>(frame)]);
            if (std::abs(foldedDifference(correctionCents - beforeOffsetCents)) > 5.0)
                return false;
        } else if (frame >= boundaryFrame + 20 && frame < frameCount - 20) {
            const double correctionCents = 1200.0 * std::log2(
                static_cast<double>(corrected[static_cast<size_t>(frame)])
                    / targetF0[static_cast<size_t>(frame)]);
            if (std::abs(foldedDifference(correctionCents - expectedAfterOffsetCents)) > 5.0)
                return false;
        }
        if (frame > 0) {
            const double outputChangeCents = 1200.0 * std::log2(
                static_cast<double>(corrected[static_cast<size_t>(frame)])
                    / corrected[static_cast<size_t>(frame - 1)]);
            const double targetChangeCents = 1200.0 * std::log2(
                static_cast<double>(targetF0[static_cast<size_t>(frame)])
                    / targetF0[static_cast<size_t>(frame - 1)]);
            if (std::abs(outputChangeCents - targetChangeCents) >= 20.0)
                return false;
        }
    }
    return true;
}

bool testSynchronizedNoteChangeKeepsOffsetContinuous()
{
    return synchronizedNoteChangeKeepsOffsetContinuous(595.0, 595.0)
        && synchronizedNoteChangeKeepsOffsetContinuous(595.0, 605.0)
        && synchronizedNoteChangeKeepsOffsetContinuous(605.0, 605.0);
}

bool testStableReferenceNoteOffsetsDoNotDriftOctaves()
{
    constexpr int noteCount = 4;
    constexpr int stableFrames = 40;
    constexpr int transitionFrames = 10;
    constexpr int frameCount = noteCount * stableFrames + (noteCount - 1) * transitionFrames;
    constexpr double frameSeconds = 0.01;
    constexpr float targetHz = 200.0f;
    const std::vector<double> noteOffsetsCents{500.0, -500.0, 500.0, -500.0};
    std::vector<float> targetF0(frameCount, targetHz);
    std::vector<float> referenceF0;
    referenceF0.reserve(frameCount);

    int frame = 0;
    for (int note = 0; note < noteCount; ++note) {
        const double noteOffsetCents = noteOffsetsCents[static_cast<size_t>(note)];
        for (int i = 0; i < stableFrames; ++i, ++frame)
            referenceF0.push_back(static_cast<float>(
                targetHz * std::exp2(noteOffsetCents / 1200.0)));
        if (note + 1 < noteCount) {
            const double nextOffsetCents = noteOffsetsCents[static_cast<size_t>(note + 1)];
            for (int i = 1; i <= transitionFrames; ++i, ++frame) {
                const double fraction = static_cast<double>(i) / transitionFrames;
                const double offsetCents = noteOffsetCents
                    + fraction * (nextOffsetCents - noteOffsetCents);
                referenceF0.push_back(static_cast<float>(
                    targetHz * std::exp2(offsetCents / 1200.0)));
            }
        }
    }

    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(targetF0), {}, 1, 100.0)};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    for (int note = 0; note < noteCount; ++note) {
        const int noteStart = note * (stableFrames + transitionFrames);
        const float expectedHz = static_cast<float>(
            targetHz * std::exp2(noteOffsetsCents[static_cast<size_t>(note)] / 1200.0));
        for (int frameInNote : {noteStart + 10, noteStart + 20, noteStart + 30}) {
            if (!nearPitch(corrected[static_cast<size_t>(frameInNote)], expectedHz, 2.0))
                return false;
        }
    }
    return true;
}

bool testVibratoPhaseDoesNotRefuseStableStretchAlignment()
{
    constexpr int stableFrames = 60;
    constexpr int transitionFrames = 10;
    constexpr int secondNoteStart = stableFrames + transitionFrames;
    constexpr int frameCount = 2 * stableFrames + transitionFrames;
    constexpr double frameSeconds = 0.01;
    constexpr double vibratoDepthCents = 50.0;
    constexpr double vibratoHz = 5.0;
    constexpr double firstOffsetCents = 590.0;
    constexpr double secondOffsetCents = 605.0;
    constexpr double secondBaseOffsetCents = 400.0;
    constexpr float targetHz = 200.0f;
    const double pi = std::acos(-1.0);
    const double angularSpeed = 2.0 * pi * vibratoHz * frameSeconds;
    constexpr int firstStableEnd = 58;
    constexpr int secondStableStart = 70;
    const double firstPhase = pi / 2.0 - angularSpeed * firstStableEnd;
    const double secondPhase = -pi / 2.0 - angularSpeed * secondStableStart;

    std::vector<float> targetF0;
    std::vector<float> referenceF0;
    std::vector<double> targetVibratoCents;
    targetF0.reserve(frameCount);
    referenceF0.reserve(frameCount);
    targetVibratoCents.reserve(frameCount);
    for (int frame = 0; frame < frameCount; ++frame) {
        double baseOffsetCents = 0.0;
        double offsetCents = firstOffsetCents;
        double phase = firstPhase;
        if (frame < stableFrames) {
            baseOffsetCents = 0.0;
        } else if (frame < secondNoteStart) {
            const double fraction = static_cast<double>(frame - stableFrames + 1)
                / transitionFrames;
            baseOffsetCents = fraction * secondBaseOffsetCents;
            offsetCents = firstOffsetCents + fraction * (secondOffsetCents - firstOffsetCents);
            phase = firstPhase + fraction * (secondPhase - firstPhase);
        } else {
            baseOffsetCents = secondBaseOffsetCents;
            offsetCents = secondOffsetCents;
            phase = secondPhase;
        }

        const double vibratoCents = vibratoDepthCents
            * std::sin(angularSpeed * frame + phase);
        targetVibratoCents.push_back(vibratoCents);
        targetF0.push_back(static_cast<float>(targetHz
            * std::exp2((baseOffsetCents + vibratoCents) / 1200.0)));
        referenceF0.push_back(static_cast<float>(targetHz
            * std::exp2((baseOffsetCents + offsetCents) / 1200.0)));
    }

    const auto wrapCents = [](double cents) {
        return cents - 1200.0 * std::floor((cents + 600.0) / 1200.0);
    };
    const double previousEndOffset = firstOffsetCents
        - targetVibratoCents[static_cast<size_t>(firstStableEnd)];
    const double nextStartOffset = wrapCents(secondOffsetCents
        - targetVibratoCents[static_cast<size_t>(secondStableStart)]);
    if (std::abs(wrapCents(nextStartOffset - previousEndOffset)) <= 100.0)
        return false;

    const double duration = frameCount * frameSeconds;
    const double boundaryTime = secondNoteStart * frameSeconds;
    const float secondBaseHz = static_cast<float>(
        targetHz * std::exp2(secondBaseOffsetCents / 1200.0));
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(targetF0), {}, 1, 100.0)};
    target.notes = {{0.0, boundaryTime, targetHz}, {boundaryTime, duration, secondBaseHz}};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};
    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    const auto& corrected = plan.segments[0].f0Data;
    const auto& targetBaseF0 = target.curve->getOriginalF0();
    std::vector<double> secondNoteOffsets;
    for (int frame = stableFrames + transitionFrames + 10;
         frame < frameCount - 10; ++frame) {
        secondNoteOffsets.push_back(1200.0 * std::log2(
            static_cast<double>(corrected[static_cast<size_t>(frame)])
                / targetBaseF0[static_cast<size_t>(frame)]));
    }
    std::sort(secondNoteOffsets.begin(), secondNoteOffsets.end());
    if (secondNoteOffsets.empty()
        || std::abs(secondNoteOffsets[secondNoteOffsets.size() / 2] - secondOffsetCents) > 10.0)
        return false;

    for (int frame = stableFrames; frame < secondNoteStart; ++frame) {
        const double fraction = static_cast<double>(frame - stableFrames + 1)
            / transitionFrames;
        const double expectedOffset = firstOffsetCents
            + fraction * (secondOffsetCents - firstOffsetCents);
        const double outputOffset = 1200.0 * std::log2(
            static_cast<double>(corrected[static_cast<size_t>(frame)])
                / targetBaseF0[static_cast<size_t>(frame)]);
        if (std::abs(outputOffset - expectedOffset) > 100.0)
            return false;
    }
    return true;
}

bool testChainedOffsetAlignmentStaysWithinRegister()
{
    const auto phraseStaysWithinRegister = [](
        const std::vector<double>& offsetsCents,
        const std::vector<int>& transitionFrames,
        double targetStepCents) {
        constexpr int stableFrames = 40;
        constexpr double frameSeconds = 0.01;
        constexpr float targetHz = 200.0f;
        int frameCount = static_cast<int>(offsetsCents.size()) * stableFrames;
        for (const int frames : transitionFrames)
            frameCount += frames;
        std::vector<float> targetF0;
        std::vector<float> referenceF0;
        std::vector<int> noteStarts;
        targetF0.reserve(static_cast<size_t>(frameCount));
        referenceF0.reserve(static_cast<size_t>(frameCount));
        noteStarts.reserve(offsetsCents.size());

        int frame = 0;
        for (size_t note = 0; note < offsetsCents.size(); ++note) {
            const double noteBaseHz = targetHz * std::exp2(note * targetStepCents / 1200.0);
            noteStarts.push_back(frame);
            for (int i = 0; i < stableFrames; ++i, ++frame) {
                targetF0.push_back(static_cast<float>(noteBaseHz));
                referenceF0.push_back(static_cast<float>(
                    noteBaseHz * std::exp2(offsetsCents[note] / 1200.0)));
            }
            if (note + 1 < offsetsCents.size()) {
                const int noteTransitionFrames = transitionFrames[note];
                const double nextBaseHz = targetHz
                    * std::exp2((note + 1) * targetStepCents / 1200.0);
                for (int i = 1; i <= noteTransitionFrames; ++i, ++frame) {
                    const double fraction = static_cast<double>(i) / noteTransitionFrames;
                    const double baseHz = noteBaseHz + fraction * (nextBaseHz - noteBaseHz);
                    const double offsetCents = offsetsCents[note]
                        + fraction * (offsetsCents[note + 1] - offsetsCents[note]);
                    targetF0.push_back(static_cast<float>(baseHz));
                    referenceF0.push_back(static_cast<float>(
                        baseHz * std::exp2(offsetCents / 1200.0)));
                }
            }
        }

        const double duration = frameCount * frameSeconds;
        const auto grid = TimeGridSnapshot::makeIdentity(duration);
        PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
            makeCurve(std::move(targetF0), {}, 1, 100.0)};
        const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
            makeCurve(std::move(referenceF0), {}, 1, 100.0)};
        const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
        if (!plan.hasVoicedOverlap || plan.segments.size() != 1
            || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
            return false;

        const auto& corrected = plan.segments[0].f0Data;
        const auto& targetBaseF0 = target.curve->getOriginalF0();
        for (int frame = 0; frame < frameCount; ++frame) {
            const double outputOffsetCents = 1200.0 * std::log2(
                static_cast<double>(corrected[static_cast<size_t>(frame)])
                    / targetBaseF0[static_cast<size_t>(frame)]);
            if (std::abs(outputOffsetCents) > 800.0)
                return false;
            if (frame > 0) {
                const double outputChangeCents = 1200.0 * std::log2(
                    static_cast<double>(corrected[static_cast<size_t>(frame)])
                        / corrected[static_cast<size_t>(frame - 1)]);
                const double targetChangeCents = 1200.0 * std::log2(
                    static_cast<double>(targetBaseF0[static_cast<size_t>(frame)])
                        / targetBaseF0[static_cast<size_t>(frame - 1)]);
                if (std::abs(outputChangeCents - targetChangeCents) > 20.0)
                    return false;
            }
        }
        const size_t finalNoteFrame = static_cast<size_t>(noteStarts.back() + 20);
        return nearPitch(corrected[finalNoteFrame], targetBaseF0[finalNoteFrame], 2.0);
    };

    return phraseStaysWithinRegister({440.0, 520.0, 600.0, 680.0, 760.0, 0.0},
            {10, 10, 10, 10, 45}, 0.0)
        && phraseStaysWithinRegister(
            {440.0, 480.0, 520.0, 560.0, 600.0, 640.0, 680.0, 720.0, 0.0},
            {2, 2, 2, 2, 2, 2, 2, 40}, 200.0);
}

bool testNoAnchorFallbackUsesCircularMedian()
{
    constexpr float targetHz = 200.0f;
    constexpr double frameSeconds = 0.01;
    const std::vector<double> offsetsCents{
        0.0, 0.0, 0.0, 590.0, 590.0, -590.0, -590.0, 590.0, 590.0, -590.0, -590.0};
    std::vector<float> targetF0(offsetsCents.size(), targetHz);
    std::vector<float> referenceF0;
    referenceF0.reserve(offsetsCents.size());
    for (const double offsetCents : offsetsCents)
        referenceF0.push_back(static_cast<float>(
            targetHz * std::exp2(offsetCents / 1200.0)));

    const double duration = offsetsCents.size() * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(targetF0), {}, 1, 100.0)};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(referenceF0), {}, 1, 100.0)};
    const auto plan = planPitchReferenceCorrection(
        target, {reference}, {{0, static_cast<int>(offsetsCents.size())}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].f0Data.size() != offsetsCents.size())
        return false;

    const double outputOffsetCents = 1200.0 * std::log2(
        static_cast<double>(plan.segments[0].f0Data.front()) / targetHz);
    return std::abs(std::abs(outputOffsetCents) - 590.0) <= 5.0;
}

bool vibratoRateIsPreserved(double vibratoRateHz)
{
    constexpr int frameCount = 200;
    constexpr double meanHz = 200.0;
    constexpr double referenceHz = 220.0;
    constexpr double vibratoCents = 30.0;
    constexpr double pi = 3.14159265358979323846;
    constexpr double frameSeconds = 0.01;

    std::vector<float> targetF0;
    targetF0.reserve(frameCount);
    for (int i = 0; i < frameCount; ++i) {
        const double phase = 2.0 * pi * vibratoRateHz * i * frameSeconds;
        targetF0.push_back(static_cast<float>(meanHz
            * std::exp2(vibratoCents * std::sin(phase) / 1200.0)));
    }
    const std::vector<float> referenceF0(frameCount, static_cast<float>(referenceHz));
    const double duration = frameCount * frameSeconds;
    const auto grid = TimeGridSnapshot::makeIdentity(duration);
    const PitchReferenceSnapshot target{{0.0, duration, 0.0, duration}, grid,
        makeCurve(std::move(targetF0), {}, 1, 100.0)};
    const PitchReferenceSnapshot reference{{0.0, duration, 0.0, duration}, grid,
        makeCurve(referenceF0, {}, 1, 100.0)};

    const auto plan = planPitchReferenceCorrection(target, {reference}, {{0, frameCount}});
    if (!plan.hasVoicedOverlap || plan.segments.size() != 1
        || plan.segments[0].startFrame != 0 || plan.segments[0].endFrame != frameCount
        || plan.segments[0].f0Data.size() != static_cast<size_t>(frameCount))
        return false;

    constexpr int begin = 40;
    constexpr int end = 160;
    double inputMean = 0.0;
    double outputMean = 0.0;
    const auto& targetOriginal = target.curve->getOriginalF0();
    const auto& corrected = plan.segments[0].f0Data;
    for (int i = begin; i < end; ++i) {
        inputMean += 1200.0 * std::log2(static_cast<double>(targetOriginal[i]) / meanHz);
        outputMean += 1200.0 * std::log2(static_cast<double>(corrected[i]) / referenceHz);
    }
    inputMean /= static_cast<double>(end - begin);
    outputMean /= static_cast<double>(end - begin);
    if (std::abs(outputMean) > 0.25)
        return false;

    double inputEnergy = 0.0;
    double correlation = 0.0;
    for (int i = begin; i < end; ++i) {
        const double inputDeviation = 1200.0 * std::log2(static_cast<double>(targetOriginal[i]) / meanHz) - inputMean;
        const double outputDeviation = 1200.0 * std::log2(static_cast<double>(corrected[i]) / referenceHz) - outputMean;
        inputEnergy += inputDeviation * inputDeviation;
        correlation += inputDeviation * outputDeviation;
    }
    if (inputEnergy <= 0.0)
        return false;
    const double amplitudeRatio = correlation / inputEnergy;
    return amplitudeRatio >= 0.95 && amplitudeRatio <= 1.05;
}

bool testVibratoIsPreservedWhileCenterFollowsReference()
{
    return vibratoRateIsPreserved(5.0) && vibratoRateIsPreserved(7.0);
}

bool testTuneNoOpWithoutVoicedOverlapOrPitchChanges()
{
    const auto grid = TimeGridSnapshot::makeIdentity(1.0);
    const PitchReferenceSnapshot target{{1.0, 1.0, 0.0, 1.0}, grid, makeCurve({150, 150, 0, 150}), 2.0f};
    const PitchReferenceSnapshot adjacent{{2.0, 1.0, 0.0, 1.0}, grid, makeCurve({500, 500, 500, 500})};
    const PitchReferenceSnapshot matched{{1.0, 1.0, 0.0, 1.0}, grid, makeCurve({300, 0, 400, 300})};
    const PitchReferenceSnapshot unvoiced{{1.0, 1.0, 0.0, 1.0}, grid, makeCurve({0, 0, 0, 0})};
    const auto none = planPitchReferenceCorrection(target, {}, {{0, 4}});
    const auto noOverlap = planPitchReferenceCorrection(target, {adjacent}, {{0, 4}});
    const auto noVoicedOverlap = planPitchReferenceCorrection(target, {unvoiced}, {{0, 4}});
    const auto equal = planPitchReferenceCorrection(target, {matched}, {{0, 4}});
    return !none.hasClipOverlap && !none.hasVoicedOverlap && none.segments.empty()
        && !noOverlap.hasClipOverlap && !noOverlap.hasVoicedOverlap && noOverlap.segments.empty()
        && noVoicedOverlap.hasClipOverlap && !noVoicedOverlap.hasVoicedOverlap && noVoicedOverlap.segments.empty()
        && equal.hasClipOverlap && equal.hasVoicedOverlap && equal.segments.empty();
}

// ── 移動式跟參考軌修音（planPitchReferenceNoteCorrection） ──────────
// 測試曲線一律 hopSize=1、sampleRate=4（0.25 秒/幀），內容與時間線一對一。
// 音符 start/endTime 以秒計（內容域），幀 f 的中心時間為 f·0.25 秒。

Note makeMoveTuneNote(double startSeconds, double endSeconds, float pitch,
                      float originalPitch, float pitchOffset = 0.0f,
                      float retuneSpeed = 1.0f, float driftScale = 1.0f)
{
    Note note;
    note.startTime = startSeconds;
    note.endTime = endSeconds;
    note.pitch = pitch;
    note.originalPitch = originalPitch;
    note.pitchOffset = pitchOffset;
    note.retuneSpeed = retuneSpeed;
    note.pitchDriftScale = driftScale;
    return note;
}

// 目標音符整體偏低時，pitchOffset 應被平移到參考軌的音高中心。
bool testMoveTuneAlignsPitchOffsetToReference()
{
    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    // 20 幀常數 200 Hz；音符覆幀 2..6（0.5–1.5 秒），pitch 即為中心音高。
    auto target = PitchReferenceSnapshot{{0.0, 5.0, 0.0, 5.0}, grid,
        makeCurve(std::vector<float>(20, 200.0f))};
    target.notes.push_back(makeMoveTuneNote(0.5, 1.5, 200.0f, 200.0f));
    // 參考軌常數 220 Hz ≈ 目標上方 1.65 半音（同音級，無八度問題）。
    const PitchReferenceSnapshot reference{{0.0, 5.0, 0.0, 5.0}, grid,
        makeCurve(std::vector<float>(20, 220.0f))};

    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {}, 1.0f);
    if (!result.hasClipOverlap || !result.hasVoicedOverlap || result.plans.size() != 1)
        return false;
    const auto& plan = result.plans[0];
    const double expected = 12.0 * std::log2(220.0 / 200.0);
    return plan.changed && std::abs(plan.pitchOffset - expected) < 0.05
        && plan.deltaSemitones > 1.5f
        && result.notes[plan.noteIndex].pitchOffset == plan.pitchOffset;
}

bool testMoveTuneUsesTrimmedLeadPitchOnlyWhenReady()
{
    const auto targetGrid = TimeGridSnapshot::makeIdentity(1.0);
    const auto referenceGrid = TimeGridSnapshot::makeIdentity(6.0);
    auto target = PitchReferenceSnapshot{{0.0, 1.0, 0.0, 1.0}, targetGrid, makeCurve({200, 200, 200, 200})};
    target.notes.push_back(makeMoveTuneNote(0.0, 1.0, 200.0f, 200.0f));
    const PitchReferenceSnapshot pending{
        {0.0, 1.0, 5.0, 1.0}, referenceGrid, makeCurve(std::vector<float>(24, 180.0f)), 1.0f, {}, true};
    const auto isolated = std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>{220, 220, 220, 220}, std::vector<float>{}, std::vector<PitchCorrectionSegment>{},
        1, 4.0, 0, std::vector<F0FrameRange>{}, 5.0);
    const PitchReferenceSnapshot ready{{0.0, 1.0, 5.0, 1.0}, referenceGrid, isolated};

    const auto blocked = planPitchReferenceNoteCorrection(target, {pending}, {}, 1.0f);
    const auto completed = planPitchReferenceNoteCorrection(target, {pending, ready}, {}, 1.0f);
    const double expected = 12.0 * std::log2(220.0 / 200.0);
    return !blocked.hasClipOverlap && !blocked.hasVoicedOverlap && blocked.plans.empty()
        && completed.hasClipOverlap && completed.hasVoicedOverlap && completed.plans.size() == 1
        && std::abs(completed.plans.front().pitchOffset - expected) < 0.05;
}

bool testMoveTuneCompensatesForSmallReferenceLag()
{
    const auto grid = TimeGridSnapshot::makeIdentity(0.5);
    const auto makeFineCurve = [](std::vector<float> f0) {
        PitchCurve curve;
        curve.setHopSize(1);
        curve.setSampleRate(100.0);
        curve.setOriginalF0(std::move(f0));
        return curve.getSnapshot();
    };
    std::vector<float> f0(50, 300.0f);
    std::fill(f0.begin() + 15, f0.begin() + 30, 200.0f);
    std::fill(f0.begin() + 30, f0.end(), 150.0f);
    auto target = PitchReferenceSnapshot{{0.0, 0.5, 0.0, 0.5}, grid, makeFineCurve(f0)};
    target.notes.push_back(makeMoveTuneNote(0.15, 0.30, 200.0f, 200.0f));
    for (auto& hz : f0)
        hz *= 1.05f;
    const auto refCurve = makeFineCurve(f0);
    const double expected = 12.0 * std::log2(1.05);
    for (const double delay : {-0.05, 0.0, 0.05}) {
        const PitchReferenceSnapshot ref{{delay, 0.5, 0.0, 0.5}, grid, refCurve};
        const auto result = planPitchReferenceNoteCorrection(target, {ref}, {}, 1.0f);
        if (result.plans.size() != 1 || std::abs(result.plans[0].pitchOffset - expected) > 0.05)
            return false;
    }
    return true;
}

// 已對齊時不應產生任何變化（誤差已在容差內，無實質改善）。
bool testMoveTuneNoOpWhenAlreadyAligned()
{
    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    auto target = PitchReferenceSnapshot{{0.0, 5.0, 0.0, 5.0}, grid,
        makeCurve(std::vector<float>(20, 200.0f))};
    target.notes.push_back(makeMoveTuneNote(0.5, 1.5, 200.0f, 200.0f));
    const PitchReferenceSnapshot reference{{0.0, 5.0, 0.0, 5.0}, grid,
        makeCurve(std::vector<float>(20, 200.0f))};

    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {}, 1.0f);
    return result.hasClipOverlap && result.hasVoicedOverlap && result.plans.empty()
        && result.notes[0].pitchOffset == 0.0f
        && result.notes[0].pitchDriftScale == 1.0f;
}

// 參考軌平滑無飄移時，pitchDriftScale 應被自動壓低（低頻走勢被壓平）。
bool testMoveTuneReducesDriftScaleForSmoothReference()
{
    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    std::vector<float> targetF0(20, 200.0f);
    // 音符幀 2..17（0.5–4.5 秒）：線性下飄約 3 半音。
    for (int f = 2; f <= 17; ++f) {
        const double phase = static_cast<double>(f - 2) / 15.0;
        targetF0[static_cast<size_t>(f)] = static_cast<float>(200.0 * std::pow(2.0, -3.0 * phase / 12.0));
    }
    auto target = PitchReferenceSnapshot{{0.0, 5.0, 0.0, 5.0}, grid, makeCurve(targetF0)};
    // pitch 設為音符中段的實際頻率：dev 反映走勢而非常數偏移。
    target.notes.push_back(makeMoveTuneNote(0.5, 4.5, 174.0f, 174.0f, 0.0f, 0.0f, 1.0f));
    // 參考軌常數 174 Hz（無飄移）。
    const PitchReferenceSnapshot reference{{0.0, 5.0, 0.0, 5.0}, grid,
        makeCurve(std::vector<float>(20, 174.0f))};

    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {}, 0.0f);
    if (!result.hasVoicedOverlap || result.plans.size() != 1)
        return false;
    const auto& plan = result.plans[0];
    return plan.changed && plan.pitchDriftScale < 0.9f
        && result.notes[plan.noteIndex].pitchDriftScale == plan.pitchDriftScale;
}

// 參考軌有較大走勢時，pitchDriftScale 應被放大以逼近參考線條。
bool testMoveTuneBoostsDriftScaleForDriftingReference()
{
    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    std::vector<float> targetF0(20, 200.0f);
    std::vector<float> referenceF0(20, 200.0f);
    // 目標緩慢下飄 1 半音，參考下飄 2 半音：最佳 s ≈ 2。
    for (int f = 2; f <= 17; ++f) {
        const double phase = static_cast<double>(f - 2) / 15.0;
        targetF0[static_cast<size_t>(f)] = static_cast<float>(200.0 * std::pow(2.0, -1.0 * phase / 12.0));
        referenceF0[static_cast<size_t>(f)] = static_cast<float>(200.0 * std::pow(2.0, -2.0 * phase / 12.0));
    }
    auto target = PitchReferenceSnapshot{{0.0, 5.0, 0.0, 5.0}, grid, makeCurve(targetF0)};
    target.notes.push_back(makeMoveTuneNote(0.5, 4.5, 196.0f, 196.0f, 0.0f, 0.0f, 1.0f));
    const PitchReferenceSnapshot reference{{0.0, 5.0, 0.0, 5.0}, grid, makeCurve(referenceF0)};

    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {}, 0.0f);
    if (!result.hasVoicedOverlap || result.plans.size() != 1)
        return false;
    return result.plans[0].pitchDriftScale > 1.2f;
}

// 目標有顫音而參考平滑時，音高調製（retuneSpeed）應被推高以壓平波動。
bool testMoveTuneRaisesRetuneSpeedForSmoothReference()
{
    const auto grid = TimeGridSnapshot::makeIdentity(10.0);
    std::vector<float> targetF0(40, 200.0f);
    // 音符幀 2..37（0.5–9.5 秒）：±0.5 半音的慢顫音（retune 初值 0 = 全保留）。
    for (int f = 2; f <= 37; ++f) {
        const double phase = 2.0 * 3.14159265358979323846 * (f - 2) / 12.0;
        targetF0[static_cast<size_t>(f)] = static_cast<float>(200.0 * std::pow(2.0, 0.5 * std::sin(phase) / 12.0));
    }
    auto target = PitchReferenceSnapshot{{0.0, 10.0, 0.0, 10.0}, grid, makeCurve(targetF0)};
    target.notes.push_back(makeMoveTuneNote(0.5, 9.5, 200.0f, 200.0f, 0.0f, 0.0f, 1.0f));
    const PitchReferenceSnapshot reference{{0.0, 10.0, 0.0, 10.0}, grid,
        makeCurve(std::vector<float>(40, 200.0f))};

    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {}, 0.0f);
    if (!result.hasVoicedOverlap || result.plans.size() != 1)
        return false;
    return result.plans[0].retuneSpeed > 0.9f;
}

// 無參考軌 / 無重疊 / 參考全無聲：音符保持原樣。
bool testMoveTuneNoOpWithoutOverlap()
{
    const auto grid = TimeGridSnapshot::makeIdentity(5.0);
    auto target = PitchReferenceSnapshot{{0.0, 5.0, 0.0, 5.0}, grid,
        makeCurve(std::vector<float>(20, 200.0f))};
    target.notes.push_back(makeMoveTuneNote(0.5, 1.5, 200.0f, 200.0f));
    const PitchReferenceSnapshot adjacent{{6.0, 5.0, 0.0, 5.0}, grid,
        makeCurve(std::vector<float>(20, 300.0f))};
    const PitchReferenceSnapshot unvoiced{{0.0, 5.0, 0.0, 5.0}, grid,
        makeCurve(std::vector<float>(20, 0.0f))};

    const auto none = planPitchReferenceNoteCorrection(target, {}, {}, 1.0f);
    const auto noClip = planPitchReferenceNoteCorrection(target, {adjacent}, {}, 1.0f);
    const auto noVoiced = planPitchReferenceNoteCorrection(target, {unvoiced}, {}, 1.0f);
    return !none.hasClipOverlap && none.plans.empty()
        && !noClip.hasClipOverlap && noClip.plans.empty()
        && noVoiced.hasClipOverlap && !noVoiced.hasVoicedOverlap && noVoiced.plans.empty()
        && noVoiced.notes[0].pitchOffset == 0.0f;
}

// 選取範圍外的音符不受影響。
bool testMoveTuneRespectsSelectionRanges()
{
    const auto grid = TimeGridSnapshot::makeIdentity(10.0);
    auto target = PitchReferenceSnapshot{{0.0, 10.0, 0.0, 10.0}, grid,
        makeCurve(std::vector<float>(40, 200.0f))};
    target.notes.push_back(makeMoveTuneNote(0.5, 1.5, 200.0f, 200.0f));
    target.notes.push_back(makeMoveTuneNote(7.5, 9.5, 200.0f, 200.0f));
    const PitchReferenceSnapshot reference{{0.0, 10.0, 0.0, 10.0}, grid,
        makeCurve(std::vector<float>(40, 220.0f))};

    // 只選第一個音符的幀體（幀 2..6）。
    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {{2, 7}}, 1.0f);
    if (!result.hasVoicedOverlap || result.plans.size() != 1)
        return false;
    return result.plans[0].noteIndex == 0
        && result.notes[1].pitchOffset == 0.0f && !result.notes[1].dirty;
}

bool testMoveTuneSkipsUnselectedNeighborInsideNoteMargin()
{
    const auto grid = TimeGridSnapshot::makeIdentity(10.0);
    auto target = PitchReferenceSnapshot{{0.0, 10.0, 0.0, 10.0}, grid,
        makeCurve(std::vector<float>(40, 200.0f))};
    target.notes.push_back(makeMoveTuneNote(0.5, 1.5, 200.0f, 200.0f)); // [2, 6)
    target.notes.push_back(makeMoveTuneNote(2.0, 4.75, 200.0f, 200.0f)); // starts at frame 8
    const PitchReferenceSnapshot reference{{0.0, 10.0, 0.0, 10.0}, grid,
        makeCurve(std::vector<float>(40, 220.0f))};

    const auto selectedNote = planPitchReferenceNoteCorrection(target, {reference}, {}, 1.0f, {0});
    const auto withExplicitFrames = planPitchReferenceNoteCorrection(target, {reference}, {{8, 12}}, 1.0f, {0});
    return selectedNote.plans.size() == 1 && selectedNote.plans[0].noteIndex == 0
        && selectedNote.notes[0].pitchOffset > 1.6f
        && selectedNote.notes[1].pitchOffset == 0.0f && !selectedNote.notes[1].dirty
        && withExplicitFrames.plans.size() == 2 && withExplicitFrames.plans[1].noteIndex == 1;
}


// 音色保留（反退化）：參考軌有同等幅度顫音時，retune 必須保持低值，
// 不能把歌手的顫音壓平——這是移動式修音相對於強硬模式的核心承諾。
bool testMoveTunePreservesVibratoWhenReferenceWobbles()
{
    const auto grid = TimeGridSnapshot::makeIdentity(10.0);
    std::vector<float> targetF0(40, 200.0f);
    for (int f = 2; f <= 37; ++f) {
        const double phase = 2.0 * 3.14159265358979323846 * (f - 2) / 12.0;
        targetF0[static_cast<size_t>(f)] = static_cast<float>(200.0 * std::pow(2.0, 0.5 * std::sin(phase) / 12.0));
    }
    auto target = PitchReferenceSnapshot{{0.0, 10.0, 0.0, 10.0}, grid, makeCurve(targetF0)};
    target.notes.push_back(makeMoveTuneNote(0.5, 9.5, 200.0f, 200.0f, 0.0f, 0.0f, 1.0f));
    // 參考軌同幅度顫音但相位隨機（相差半個週期）：能量比擬合應給 k≈1。
    std::vector<float> refF0(40, 200.0f);
    for (int f = 2; f <= 37; ++f) {
        const double phase = 2.0 * 3.14159265358979323846 * (f - 2) / 12.0 + 3.14159265358979323846;
        refF0[static_cast<size_t>(f)] = static_cast<float>(200.0 * std::pow(2.0, 0.5 * std::sin(phase) / 12.0));
    }
    const PitchReferenceSnapshot reference{{0.0, 10.0, 0.0, 10.0}, grid, makeCurve(refF0)};

    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {}, 0.0f);
    // 波形已匹配時應無改善空間（no-op），或即使介入 retune 也必須保持低位。
    if (result.plans.empty())
        return true;
    return result.plans.size() == 1 && result.plans[0].retuneSpeed < 0.3f;
}

// 調製縮放：參考顫音幅度只有目標一半時，retune 應落在中間值
//（部分壓平），而非全壓或完全不動。
bool testMoveTuneScalesModulationToMatchReferenceAmplitude()
{
    const auto grid = TimeGridSnapshot::makeIdentity(10.0);
    std::vector<float> targetF0(40, 200.0f);
    for (int f = 2; f <= 37; ++f) {
        const double phase = 2.0 * 3.14159265358979323846 * (f - 2) / 12.0;
        targetF0[static_cast<size_t>(f)] = static_cast<float>(200.0 * std::pow(2.0, 0.5 * std::sin(phase) / 12.0));
    }
    auto target = PitchReferenceSnapshot{{0.0, 10.0, 0.0, 10.0}, grid, makeCurve(targetF0)};
    target.notes.push_back(makeMoveTuneNote(0.5, 9.5, 200.0f, 200.0f, 0.0f, 0.0f, 1.0f));
    std::vector<float> refF0(40, 200.0f);
    for (int f = 2; f <= 37; ++f) {
        const double phase = 2.0 * 3.14159265358979323846 * (f - 2) / 12.0;
        refF0[static_cast<size_t>(f)] = static_cast<float>(200.0 * std::pow(2.0, 0.25 * std::sin(phase) / 12.0));
    }
    const PitchReferenceSnapshot reference{{0.0, 10.0, 0.0, 10.0}, grid, makeCurve(refF0)};

    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {}, 0.0f);
    if (result.plans.size() != 1)
        return false;
    // k = 1 - retune 應約為 0.5，即 retune 在 (0.2, 0.8) 的中間區間。
    return result.plans[0].retuneSpeed > 0.2f && result.plans[0].retuneSpeed < 0.8f;
}

// 八度連續性：相鄰音符的最終平移量不能無故跳一個八度。
bool testMoveTuneOctaveContinuityAcrossNotes()
{
    const auto grid = TimeGridSnapshot::makeIdentity(10.0);
    auto target = PitchReferenceSnapshot{{0.0, 10.0, 0.0, 10.0}, grid,
        makeCurve(std::vector<float>(40, 200.0f))};
    // 兩個相鄰音符：第一個 200 Hz，第二個略偏低 190 Hz。
    target.notes.push_back(makeMoveTuneNote(0.5, 1.5, 200.0f, 200.0f));
    target.notes.push_back(makeMoveTuneNote(7.5, 9.5, 200.0f, 200.0f));
    // 參考軌：第一音 240 Hz（+3.16 半音），第二音 400/1.65≈242 Hz 差一個八度
    // 的追蹤錯誤情境——這裡用 480 Hz（高八度的 +3.16 半音），canonicalize 後
    // 仍應包回 +3.16 半音，與第一音符的平移量連續。
    std::vector<float> referenceF0(40, 240.0f);
    for (int f = 30; f < 40; ++f)
        referenceF0[static_cast<size_t>(f)] = 480.0f;
    const PitchReferenceSnapshot reference{{0.0, 10.0, 0.0, 10.0}, grid, makeCurve(referenceF0)};

    const auto result = planPitchReferenceNoteCorrection(target, {reference}, {}, 1.0f);
    if (result.plans.size() != 2)
        return false;
    const double firstShift = result.plans[0].deltaSemitones;
    const double secondShift = result.plans[1].deltaSemitones;
    // 兩個音符的平移量差距不得接近一個八度（連續性保護生效）。
    return std::abs(firstShift - secondShift) < 6.0
        && std::abs(result.plans[0].pitchOffset) < 6.5f
        && std::abs(result.plans[1].pitchOffset) < 6.5f;
}
} // namespace

bool runMcpTests();

int main()
{
    if (!runMcpTests())
        return 1;
    if (!testReferenceBlobSegmentationUsesEffectivePitchAndOrigin()) {
        std::fputs("FAIL: Reference blobs must follow effective pitch and the source-time origin\n", stderr);
        return 1;
    }
    if (!testReferenceBlobsPreserveStoredTopologyForManualPitchCorrections()) {
        std::fputs("FAIL: Manual pitch corrections must update blobs without restoring deleted reference notes\n", stderr);
        return 1;
    }
    if (!testReferenceBlobPitchIgnoresManualFramesOutsideWarpedTrim()) {
        std::fputs("FAIL: Reference blobs must ignore manual pitch outside the warped host trim\n", stderr);
        return 1;
    }
    if (!testSoloTrimDoesNotInheritWholeSourceHarmony()) {
        std::fputs("FAIL: A solo reference trim must not inherit whole-source harmony\n", stderr);
        return 1;
    }
    if (!testSharedContentUsesSeparateCacheEntriesForDifferentTrims()) {
        std::fputs("FAIL: Shared content with different reference trims must use separate cache entries\n", stderr);
        return 1;
    }
    if (!testTuneUsesCroppedReferencePitchOrigin()) {
        std::fputs("FAIL: Tuning must sample isolated reference pitch at its cropped origin\n", stderr);
        return 1;
    }
    if (!testTuneSkipsReferenceWhileLeadPitchIsPending()) {
        std::fputs("FAIL: Reference tuning must skip mixed pitch while lead isolation is pending\n", stderr);
        return 1;
    }
    if (!testReferenceHarmonyRequiresRepeatedCompetingPeaks()) {
        std::fputs("FAIL: Reference harmony requires repeated strong competing peaks\n", stderr);
        return 1;
    }
    if (!testTrimmedReferenceUsesWarpAndPlacement()) {
        std::fputs("FAIL: Reference source-to-timeline mapping\n", stderr);
        return 1;
    }
    if (!testEffectivePitchAndChangeDetection()) {
        std::fputs("FAIL: Reference effective pitch and snapshot changes\n", stderr);
        return 1;
    }
    if (!testTuneMatchesChromaticPitchAcrossTrimAndWarp()) {
        std::fputs("FAIL: Reference tuning preserves chromatic pitch through trim and warp\n", stderr);
        return 1;
    }
    if (!testTuneSkipsUnselectedAndUnvoicedFrames()) {
        std::fputs("FAIL: Reference tuning respects selection, voicing and region boundaries\n", stderr);
        return 1;
    }
    if (!testConstantTargetMovesPitchCenterWithoutChangingRegister()) {
        std::fputs("FAIL: Reference tuning moves the pitch center without changing register\n", stderr);
        return 1;
    }
    if (!testRunStartHoldsNearestStableOffset()) {
        std::fputs("FAIL: Reference tuning holds the nearest stable offset at run edges\n", stderr);
        return 1;
    }
    if (!testOrnamentBriefReturnDoesNotHideSustainedReferenceStep()) {
        std::fputs("FAIL: Reference tuning keeps a sustained step after an ornament and brief return\n", stderr);
        return 1;
    }
    if (!testNoteBoundaryReferenceOvershootIsNotAnAnchor()) {
        std::fputs("FAIL: Reference tuning does not use note-boundary overshoot as an anchor\n", stderr);
        return 1;
    }
    if (!testShortLeadingReferenceNoteDoesNotBecomeStableAnchor()) {
        std::fputs("FAIL: Reference tuning ignores an unstable leading note\n", stderr);
        return 1;
    }
    if (!testShortReferenceOrnamentDoesNotBecomeTargetOrnament()) {
        std::fputs("FAIL: Reference tuning smooths short reference ornaments into the pitch center\n", stderr);
        return 1;
    }
    if (!testLegatoRunKeepsTargetShape()) {
        std::fputs("FAIL: Reference tuning preserves the target's fast run shape\n", stderr);
        return 1;
    }
    if (!testRunOffsetInterpolatesBetweenStablePassages()) {
        std::fputs("FAIL: Reference tuning interpolates offsets between stable passages\n", stderr);
        return 1;
    }
    if (!testReferenceOffsetRampUnwrapsAcrossTritone()) {
        std::fputs("FAIL: Reference tuning unwraps offset ramps across the tritone\n", stderr);
        return 1;
    }
    if (!testSustainedOffsetRampPastSevenHundredHasNoOctaveDrop()) {
        std::fputs("FAIL: Reference tuning keeps a sustained offset ramp continuous above 700 cents\n", stderr);
        return 1;
    }
    if (!testStableStretchKeepsUpperOffsetBranchAcrossFallingTritone()) {
        std::fputs("FAIL: Reference tuning keeps a stable stretch on its upper offset branch\n", stderr);
        return 1;
    }
    if (!testReferenceOnsetGlideDoesNotSetStableOffsetBranch()) {
        std::fputs("FAIL: Reference tuning keeps onset glides from setting stable offset branches\n", stderr);
        return 1;
    }
    if (!testSynchronizedNoteChangeKeepsOffsetContinuous()) {
        std::fputs("FAIL: Reference tuning avoids octave glides at synchronized note changes\n", stderr);
        return 1;
    }
    if (!testStableReferenceNoteOffsetsDoNotDriftOctaves()) {
        std::fputs("FAIL: Reference tuning does not drift octaves across stable notes\n", stderr);
        return 1;
    }
    if (!testVibratoPhaseDoesNotRefuseStableStretchAlignment()) {
        std::fputs("FAIL: Reference tuning aligns stable stretches across vibrato phases\n", stderr);
        return 1;
    }
    if (!testChainedOffsetAlignmentStaysWithinRegister()) {
        std::fputs("FAIL: Reference tuning keeps chained offset alignment in the target register\n", stderr);
        return 1;
    }
    if (!testNoAnchorFallbackUsesCircularMedian()) {
        std::fputs("FAIL: Reference tuning uses a circular median without stable anchors\n", stderr);
        return 1;
    }
    if (!testVibratoIsPreservedWhileCenterFollowsReference()) {
        std::fputs("FAIL: Reference tuning preserves vibrato while moving the pitch center\n", stderr);
        return 1;
    }
    if (!testTuneNoOpWithoutVoicedOverlapOrPitchChanges()) {
        std::fputs("FAIL: Reference tuning does not edit without a different voiced target\n", stderr);
        return 1;
    }
    if (!testReferenceFirstSelectionStillFocusesTheSelectedTarget()) {
        std::fputs("FAIL: A reference selected first must not steal focus from the selected target\n", stderr);
        return 1;
    }
    if (!testMoveTuneAlignsPitchOffsetToReference()) {
        std::fputs("FAIL: Move-tune aligns pitchOffset to the reference center\n", stderr);
        return 1;
    }
    if (!testMoveTuneCompensatesForSmallReferenceLag()) {
        std::fputs("FAIL: Move-tune compensates for small reference lag at note boundaries\n", stderr);
        return 1;
    }
    if (!testMoveTuneUsesTrimmedLeadPitchOnlyWhenReady()) {
        std::fputs("FAIL: Move-tune uses isolated lead pitch in the trimmed range and skips pending lead pitch\n", stderr);
        return 1;
    }
    if (!testMoveTuneNoOpWhenAlreadyAligned()) {
        std::fputs("FAIL: Move-tune is a no-op when already aligned\n", stderr);
        return 1;
    }
    if (!testMoveTuneReducesDriftScaleForSmoothReference()) {
        std::fputs("FAIL: Move-tune reduces pitchDriftScale for a smooth reference\n", stderr);
        return 1;
    }
    if (!testMoveTuneBoostsDriftScaleForDriftingReference()) {
        std::fputs("FAIL: Move-tune boosts pitchDriftScale for a drifting reference\n", stderr);
        return 1;
    }
    if (!testMoveTuneRaisesRetuneSpeedForSmoothReference()) {
        std::fputs("FAIL: Move-tune raises retuneSpeed (modulation) for a smooth reference\n", stderr);
        return 1;
    }
    if (!testMoveTuneNoOpWithoutOverlap()) {
        std::fputs("FAIL: Move-tune leaves notes untouched without voiced overlap\n", stderr);
        return 1;
    }
    if (!testMoveTuneRespectsSelectionRanges()) {
        std::fputs("FAIL: Move-tune respects the selection ranges\n", stderr);
        return 1;
    }
    if (!testMoveTuneSkipsUnselectedNeighborInsideNoteMargin()) {
        std::fputs("FAIL: Move-tune leaves a neighboring note untouched unless explicitly selected\n", stderr);
        return 1;
    }
    if (!testMoveTuneOctaveContinuityAcrossNotes()) {
        std::fputs("FAIL: Move-tune keeps adjacent note shifts octave-continuous\n", stderr);
        return 1;
    }
    if (!testMoveTunePreservesVibratoWhenReferenceWobbles()) {
        std::fputs("FAIL: Move-tune preserves vibrato when the reference also wobbles\n", stderr);
        return 1;
    }
    if (!testMoveTuneScalesModulationToMatchReferenceAmplitude()) {
        std::fputs("FAIL: Move-tune scales modulation toward reference amplitude\n", stderr);
        return 1;
    }
    std::puts("PitchReference tests passed.");
}
