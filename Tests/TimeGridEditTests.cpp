#include "Content/ContentEditCommands.h"
#include "Content/EditableContentSnapshot.h"
#include "Services/ImportedClipF0Extraction.h"
#include "Standalone/UI/PianoRoll/PianoRollTimeMap.h"
#include "Utils/F0Timeline.h"
#include "Utils/TimeGridEdit.h"
#include "Utils/TimeGridEditAction.h"
#include "Utils/NoteGenerator.h"
#include "Utils/PitchUtils.h"
#include "ContentEditCommandsStub.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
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
        std::vector<std::size_t> allNotes{0, 1, 2};
        return curve.applyCorrectionToRange(notes, allNotes, 0, 30, NoteCorrectionParams{1.0f, 0.0f})->getCorrectionSegments();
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
        std::vector<std::size_t> all(n.size());
        for (std::size_t i = 0; i < n.size(); ++i) all[i] = i;
        curve.applyCorrectionToRange(n, all, 0, 100, NoteCorrectionParams{1.0f, 0.15f})->forEachEffectiveF0Span(
            frame, frame + 1, 1.0f, [&](int, const float* values, int, float ratio) {
                result = *values * ratio;
            });
        return result;
    };
    const auto ranges = PitchCurve::outgoingTransitionEditRanges(longer, sharp, timeline, 0.15f);
    return sample(longer, 20) > sample(notes, 20)
        && sample(notes, 29) > sample(sharp, 29)
        && ranges.size() == 1 && ranges.front().startFrame == 10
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
    const std::vector<std::size_t> twoNotes{0, 1};
    before.pitchCurve = curve.applyCorrectionToRange(notes, twoNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f});
    notes[0].pitch = 275.0f;
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, notes, NoteIndex::build(notes), {{0, 40}}, {{0.0, 0.4}}, NoteGeneratorParams{}.retuneSpeed, {}, false);
    if (!plan)
        return false;
    const auto sample = [](const auto& snapshot) {
        float result = 0;
        snapshot->forEachEffectiveF0Span(48, 49, 1.0f,
            [&](int, const float* values, int, float ratio) { result = *values * ratio; });
        return result;
    };
    const auto full = curve.applyCorrectionToRange(notes, twoNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f});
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
    const std::vector<std::size_t> threeNotes{0, 1, 2};
    curve.applyCorrectionToRange(notes, threeNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f})->forEachEffectiveF0Span(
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
    const std::vector<std::size_t> threeNotes{0, 1, 2};
    before.pitchCurve = curve.applyCorrectionToRange(notes, threeNotes, 0, 100, NoteCorrectionParams{1.0f, params.retuneSpeed});
    notes[2].startTime = 0.57;
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, notes, NoteIndex::build(notes), {{45, 80}}, {{0.45, 0.8}}, params.retuneSpeed, {}, false);
    const auto sample = [](const auto& snapshot) {
        float result = 0;
        snapshot->forEachEffectiveF0Span(42, 43, 1.0f,
            [&](int, const float* values, int, float ratio) { result = *values * ratio; });
        return result;
    };
    const auto full = curve.applyCorrectionToRange(notes, threeNotes, 0, 100, NoteCorrectionParams{1.0f, params.retuneSpeed});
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
    const std::vector<std::size_t> threeNotes{0, 1, 2};
    const auto local = renderedFrames(curve.applyCorrectionToRange(notes, threeNotes, 100, 101, NoteCorrectionParams{1.0f, 0.15f}));
    const auto full = renderedFrames(curve.applyCorrectionToRange(notes, threeNotes, 0, 220, NoteCorrectionParams{1.0f, 0.15f}));
    return local[100] == full[100];
}

bool checkNotePitchControls()
{
    PitchCurve curve;
    std::vector<float> input(100, 225.0f);
    input[33] = 220.0f * std::exp2(67.5f / 1200.0f);
    input[34] = 270.0f;
    curve.replaceOriginalAnalysis(input, {}, 160, 16000.0);
    std::vector<Note> notes(2);
    notes[0].startTime = 0.0;
    notes[0].endTime = 0.6;
    notes[1].startTime = 0.7;
    notes[1].endTime = 0.85;
    for (auto& note : notes) {
        note.pitch = note.originalPitch = 220.0f;
        note.retuneSpeed = 1.0f;
    }
    const auto render = [&] {
        const std::vector<std::size_t> twoNotes{0, 1};
        return renderedFrames(curve.applyCorrectionToRange(notes, twoNotes, 0, 100, NoteCorrectionParams{1.0f, 1.0f}));
    };
    const auto baseline = render();
    notes[0].flexTuneCents = 80.0f;
    const auto flex = render();
    if (flex[34] != input[34] || flex[30] != baseline[30] || baseline[34] == input[34])
        return false;
    const float midpointMidi = (PitchUtils::freqToMidi(input[33])
                                + PitchUtils::freqToMidi(baseline[33])) * 0.5f;
    if (std::abs(PitchUtils::freqToMidi(flex[33]) - midpointMidi) > 0.001f)
        return false;
    notes[0].flexTuneCents = 0.0f;
    notes[0].humanize = notes[1].humanize = 1.0f;
    const auto humanized = render();
    if (humanized[2] != baseline[2] || humanized[75] != baseline[75]
        || std::abs(humanized[30] - input[30]) >= std::abs(baseline[30] - input[30]))
        return false;
    notes[0].humanize = notes[1].humanize = 0.0f;
    return render() == baseline;
}

bool checkPitchControlsAcrossTransition()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(120, 240.0f), {}, 1, 100.0);
    std::vector<Note> notes(2);
    notes[0].endTime = notes[1].startTime = 0.6;
    notes[1].endTime = 1.2;
    notes[0].outgoingTransitionSeconds = 0.4;
    for (auto& note : notes) {
        note.pitch = note.originalPitch = 220.0f;
        note.retuneSpeed = 1.0f;
    }
    const std::vector<std::size_t> twoNotes{0, 1};
    for (bool flex : {true, false}) {
        notes[0].flexTuneCents = flex ? 40.0f : 0.0f;
        notes[0].humanize = flex ? 0.0f : 1.0f;
        const auto frames = renderedFrames(curve.applyCorrectionToRange(notes, twoNotes, 0, 120, NoteCorrectionParams{1.0f, 1.0f}));
        const char* name = flex ? "Flex-Tune" : "Humanize";
        std::cout << name << " transition: " << frames[59] << " Hz -> " << frames[60] << " Hz\n";
        if (std::abs(frames[35] - 240.0f) > 0.01f || std::abs(frames[85] - 220.0f) > 0.01f)
            return false;
        for (int i = 41; i <= 80; ++i)
            if (frames[i - 1] - frames[i] > 1.5f || frames[i] - frames[i - 1] > 0.01f)
                return false;
    }
    notes[0].outgoingTransitionSeconds = -1.0;
    notes[0].retuneSpeed = notes[1].retuneSpeed = 0.5f;
    EditableContentSnapshot before;
    before.notes = notes;
    before.pitchCurve = curve.applyCorrectionToRange(notes, twoNotes, 0, 120, NoteCorrectionParams{1.0f, 0.5f});
    notes[0].humanize = 0.0f;
    NoteGeneratorParams params;
    params.retuneSpeed = 0.5f;
    const auto ranges = ContentEditCommands::noteFrameRanges(*before.pitchCurve, notes, {0});
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(before, notes, NoteIndex::build(notes), ranges, {}, params.retuneSpeed, {}, false);
    const auto full = curve.applyCorrectionToRange(notes, twoNotes, 0, 120, NoteCorrectionParams{1.0f, 0.5f});
    if (!plan || renderedFrames(plan->curve) != renderedFrames(full)) {
        std::cerr << "Removing Humanize left stale frames across the Auto transition\n";
        return false;
    }
    return true;
}

bool checkAutoTransitionDependency()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 240.0f), {}, 1, 100.0);
    EditableContentSnapshot before;
    before.notes.resize(3);
    auto& notes = before.notes;
    notes[0].endTime = notes[1].startTime = 0.4;
    notes[1].endTime = 0.43;
    notes[2].startTime = 0.51;
    notes[2].endTime = 1.0;
    for (auto& note : notes)
        note.pitch = note.originalPitch = 220.0f;
    notes[0].flexTuneCents = 40.0f;
    const std::vector<std::size_t> threeNotes{0, 1, 2};
    before.pitchCurve = curve.applyCorrectionToRange(notes, threeNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f});
    auto after = notes;
    after[2].retuneSpeed = 1.0f;
    const auto ranges = ContentEditCommands::noteFrameRanges(*before.pitchCurve, after, {2});
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(before, after, NoteIndex::build(after), ranges, {}, NoteGeneratorParams{}.retuneSpeed, {}, false);
    const auto full = renderedFrames(curve.applyCorrectionToRange(after, threeNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f}));
    if (!plan)
        return false;
    const auto local = renderedFrames(plan->curve);
    const auto mismatch = std::mismatch(local.begin(), local.end(), full.begin());
    if (mismatch.first == local.end())
        return true;
    std::cerr << "Third-note retune leaves Auto transition stale at frame "
              << (mismatch.first - local.begin()) << ": " << *mismatch.first << " vs " << *mismatch.second << " Hz\n";
    return false;
}

bool checkVoicedGapTransitionEntry()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 240.0f), {}, 1, 100.0);
    std::vector<Note> notes(2);
    notes[0].endTime = 0.4;
    notes[1].startTime = 0.48;
    notes[1].endTime = 1.0;
    for (auto& note : notes)
        note.pitch = note.originalPitch = 220.0f;
    notes[0].retuneSpeed = 0.75f;
    notes[1].retuneSpeed = 0.0f;
    notes[0].flexTuneCents = 40.0f;
    const std::vector<std::size_t> twoNotes{0, 1};
    const auto frames = renderedFrames(curve.applyCorrectionToRange(notes, twoNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f}));
    std::cout << "Voiced Auto gap entry: " << frames[41] << " Hz -> " << frames[42] << " Hz\n";
    if (std::abs(frames[42] - frames[41]) >= 1.0f || frames[45] <= 235.0f)
        return false;

    notes[0].endTime = 0.402;
    notes[1].startTime = 0.446;
    const auto subFrame = renderedFrames(curve.applyCorrectionToRange(notes, twoNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f}));
    std::cout << "Sub-frame Auto gap entry: " << subFrame[39] << " Hz -> " << subFrame[40] << " Hz\n";
    if (std::abs(subFrame[40] - subFrame[39]) >= 1.0f || subFrame[40] <= 239.0f)
        return false;

    for (const double gap : {0.0, 0.044, 0.080}) {
        for (int offset = 0; offset < 20; ++offset) {
            for (const bool mirror : {false, true}) {
                notes[0].endTime = 0.4 + 0.0005 * offset;
                notes[1].startTime = notes[0].endTime + gap;
                notes[0].retuneSpeed = mirror ? 0.0f : 0.75f;
                notes[1].retuneSpeed = mirror ? 0.75f : 0.0f;
                notes[0].flexTuneCents = notes[1].flexTuneCents = 40.0f;
                notes[0].humanize = notes[1].humanize = 1.0f;
                const auto sweep = renderedFrames(curve.applyCorrectionToRange(notes, twoNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f}));
                for (int i = 32; i <= 60; ++i) {
                    if (std::abs(sweep[i] - sweep[i - 1]) > 0.5f) {
                        std::cerr << "Voiced sweep: gap " << gap << ", offset " << offset
                                  << ", mirror " << mirror << ", frame " << i << ": "
                                  << sweep[i - 1] << " Hz -> " << sweep[i] << " Hz\n";
                        return false;
                    }
                }
            }
        }
    }
    std::cout << "Voiced Auto gap and adjacent-note boundaries stay smooth across 120 sub-frame cases.\n";
    return true;
}

bool checkGapWithoutPitchControls()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    std::vector<Note> notes(2);
    notes[0].endTime = 0.4;
    notes[1].startTime = 0.48;
    notes[1].endTime = 1.0;
    for (auto& note : notes) {
        note.originalPitch = 220.0f;
        note.pitch = 330.0f;
    }
    notes[0].retuneSpeed = 0.75f;
    notes[1].retuneSpeed = 0.0f;
    const auto raw = curve.getSnapshot();
    EditableContentSnapshot before;
    before.notes = notes;
    const std::vector<std::size_t> twoNotes{0, 1};
    before.pitchCurve = curve.applyCorrectionToRange(notes, twoNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f});
    notes[0].outgoingTransitionSeconds = 0.0;
    const auto timeline = F0Timeline::forCurve(curve);
    const auto full = renderedFrames(curve.applyCorrectionToRange(notes, twoNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f}));
    const auto ranges = PitchCurve::outgoingTransitionEditRanges(before.notes, notes, timeline, 0.15f);
    const auto local = ContentEditCommands::planNoteCorrectionInRanges(before, notes, NoteIndex::build(notes), ranges, {}, NoteGeneratorParams{}.retuneSpeed, {}, false);
    if (!local || renderedFrames(local->curve) != full)
        return false;
    const auto beforeFull = renderedFrames(before.pitchCurve);
    constexpr int frameBeforeTransition = 41;
    std::cout << "Controls-off voiced gap: raw " << renderedFrames(raw)[frameBeforeTransition]
              << " Hz, full-before " << beforeFull[frameBeforeTransition] << " Hz, full-after "
              << full[frameBeforeTransition] << " Hz, local-after "
              << renderedFrames(local->curve)[frameBeforeTransition] << " Hz\n";
    return std::abs(full[frameBeforeTransition] - 330.0f) < 0.01f
        && full[frameBeforeTransition] == beforeFull[frameBeforeTransition];
}

bool checkCombinedCorrectionKeepsIncomingManualFrames()
{
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    EditableContentSnapshot before;
    before.notes.resize(3);
    before.notes[0].endTime = before.notes[1].startTime = 0.35;
    before.notes[1].endTime = before.notes[2].startTime = 0.70;
    before.notes[2].endTime = 1.0;
    for (auto& note : before.notes) {
        note.pitch = note.originalPitch = 220.0f;
        note.retuneSpeed = 0.15f;
    }
    before.notes[1].pitchOffset = 8.0f;
    before.notes[1].outgoingTransitionSeconds = 0.12;
    const std::vector<std::size_t> threeNotes{0, 1, 2};
    curve.applyCorrectionToRange(before.notes, threeNotes, 0, 100, NoteCorrectionParams{1.0f, 0.15f});
    before.pitchCurve = curve.setManualCorrectionRange(
        22, 33, std::vector<float>(11, 280.0f), PitchCorrectionSegment::Source::HandDraw);
    auto after = before.notes;
    after[1].pitchOffset = 0.0f;
    after[1].outgoingTransitionSeconds = -1.0;
    const auto body = ContentEditCommands::noteFrameRanges(*before.pitchCurve, after, {1});
    auto ranges = PitchCurve::outgoingTransitionEditRanges(
        before.notes, after, F0Timeline::forCurve(curve), 0.15f);
    ranges.insert(ranges.end(), body.begin(), body.end());
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, after, NoteIndex::build(after), ranges, {}, NoteGeneratorParams{}.retuneSpeed, {}, true, &body);
    if (!plan)
        return false;
    const auto frames = renderedFrames(plan->curve);
    const auto old = renderedFrames(before.pitchCurve);
    if (frames[22] != 280.0f || frames[32] != 280.0f || std::abs(frames[34] - 220.0f) > 0.01f
        || std::any_of(plan->writes.begin(), plan->writes.end(), [](F0FrameRange range) {
            return range.startFrame <= 22 && range.endFrameExclusive > 22;
        })
        || std::abs(old[34] - frames[34]) < 1.0f)
        return false;
    std::cout << "Incoming generated blend refreshes without replacing manual frames on the previous note.\n";
    return true;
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
        std::vector<std::size_t> all(notes.size());
        for (std::size_t i = 0; i < notes.size(); ++i) all[i] = i;
        NoteCorrectionParams cp{1.0f, params.retuneSpeed};
        return curve.applyCorrectionToRange(notes, all, 0, frameCount, cp);
    };
    EditableContentSnapshot before;
    before.notes = notes;
    before.pitchCurve = renderFull();
    std::mt19937 rng(12345);
    for (int iteration = 0; iteration < 480; ++iteration) {
        const size_t index = iteration >= 360 ? 5 : 1 + rng() % (notes.size() - 3);
        std::vector<F0FrameRange> ranges;
        const int kind = iteration < 120 ? iteration % 4 : iteration < 240 ? iteration % 6 : iteration % 8;
        if (iteration >= 360) {
            const double gap = iteration == 360 ? 0.08 : 0.015 + 0.001 * (rng() % 66);
            notes[index - 1].endTime = 1.12;
            notes[index - 1].outgoingTransitionSeconds = 0.0;
            notes[index].startTime = 1.12;
            notes[index].endTime = 1.13;
            notes[index + 1].startTime = notes[index].endTime + gap;
            notes[index + 1].endTime = notes[index + 2].startTime = 1.23;
            notes[index + 1].outgoingTransitionSeconds = 0.0;
            notes[index].outgoingTransitionSeconds = -1.0;
            notes[index].retuneSpeed = 0.75f;
            notes[index + 1].retuneSpeed = 0.0f;
            const bool controlsOn = iteration < 390;
            notes[index].flexTuneCents = controlsOn ? 40.0f : 0.0f;
            notes[index + 1].flexTuneCents = 0.0f;
            notes[index].humanize = controlsOn && iteration != 360 ? 0.75f : 0.0f;
            notes[index + 1].humanize = 0.0f;
            before.notes = notes;
            before.pitchCurve = renderFull();
            notes[index].outgoingTransitionSeconds = iteration == 360 || iteration % 2 == 0
                ? 0.0 : 0.01 + 0.001 * (rng() % 170);
            ranges = PitchCurve::outgoingTransitionEditRanges(before.notes, notes, timeline, params.retuneSpeed);
        } else if (kind == 0) {
            notes[index].pitch = 225.0f + static_cast<float>(rng() % 150);
            const auto distant = index < notes.size() / 2 ? notes.size() - 1 : size_t{0};
            notes[distant].pitch = 230.0f + static_cast<float>(rng() % 150);
            ranges = ContentEditCommands::noteFrameRanges(*before.pitchCurve, notes, {index, distant});
        } else if (kind == 1) {
            const auto boundary = timeline.exclusiveFrameAt(notes[index].endTime);
            const auto moved = std::clamp(boundary + static_cast<int>(rng() % 9) - 4,
                timeline.exclusiveFrameAt(notes[index].startTime) + 2,
                timeline.exclusiveFrameAt(notes[index + 1].endTime) - 2);
            notes[index].endTime = notes[index + 1].startTime = timeline.timeAtFrame(moved);
            ranges = ContentEditCommands::noteFrameRanges(*before.pitchCurve, notes, {index, index + 1});
        } else if (kind <= 3) {
            notes[index].outgoingTransitionSeconds = kind == 2
                ? 0.05 + 0.01 * (rng() % 46) : 0.0;
            ranges = PitchCurve::outgoingTransitionEditRanges(before.notes, notes, timeline, params.retuneSpeed);
        } else {
            if (kind == 4)
                notes[index].flexTuneCents = static_cast<float>(rng() % 181);
            else if (kind == 5)
                notes[index].humanize = static_cast<float>(rng() % 101) / 100.0f;
            else if (kind == 6)
                notes[index].retuneSpeed = static_cast<float>(rng() % 101) / 100.0f;
            else {
                notes[index].outgoingTransitionSeconds = -1.0;
                ranges = PitchCurve::outgoingTransitionEditRanges(before.notes, notes, timeline, params.retuneSpeed);
            }
            if (kind != 7)
                ranges = ContentEditCommands::noteFrameRanges(*before.pitchCurve, notes, {index});
        }
        if (iteration >= 420) {
            const auto target = 1 + rng() % (notes.size() - 3);
            notes = before.notes;
            notes[target - 1].outgoingTransitionSeconds = -1.0;
            notes[target - 1].retuneSpeed = notes[target].retuneSpeed = 0.15f;
            notes[target].outgoingTransitionSeconds = 0.10 + 0.001 * (rng() % 61);
            notes[target].pitchOffset = 2.0f + 0.1f * (rng() % 40);
            before.notes = notes;
            before.pitchCurve = renderFull();
            notes[target].pitchOffset = 0.0f;
            notes[target].outgoingTransitionSeconds = -1.0;
            ranges = PitchCurve::outgoingTransitionEditRanges(before.notes, notes, timeline, params.retuneSpeed);
            const auto body = ContentEditCommands::noteFrameRanges(*before.pitchCurve, notes, {target});
            ranges.insert(ranges.end(), body.begin(), body.end());
        }
        if (ranges.empty())
            continue;
        const auto plan = ContentEditCommands::planNoteCorrectionInRanges(before, notes, NoteIndex::build(notes), ranges, {}, params.retuneSpeed, {}, false);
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
    const std::vector<std::size_t> twoNotes{0, 1};
    before.pitchCurve = curve.applyCorrectionToRange(notes, twoNotes, 0, 220, NoteCorrectionParams{1.0f, params.retuneSpeed});
    notes[1].pitch = 440.0f;
    const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        before, notes, NoteIndex::build(notes), {{110, 120}, {161, 162}}, {}, params.retuneSpeed, {}, false);
    const auto full = renderedFrames(curve.applyCorrectionToRange(notes, twoNotes, 0, 220, NoteCorrectionParams{1.0f, params.retuneSpeed}));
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
    // 该窗口的输出跨度等于源时长，归一化比例为 1，局部斜率 1.5 不变。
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

bool checkSlicePreservesMinimumTailSpacing()
{
    const auto original = grid({
        handle(20, 0.0, 0.0, HandleKind::ClipStart),
        handle(21, 1.85, 1.8),
        handle(22, 2.0, 2.0, HandleKind::ClipEnd)
    });
    const auto sliced = original->sliceToLocalRange(0.0, 2.0);
    return sliced && sliced->handles().size() == 3
        && sliced->handles()[1].id == 21
        && sliced->handles()[1].source_seconds == 1.85
        && sliced->handles()[1].output_seconds == 1.8;
}

bool checkSliceNormalizesOutputSpan()
{
    const auto original = grid({
        handle(20, 0.0, 0.0, HandleKind::ClipStart),
        handle(21, 0.5, 1.2),
        handle(22, 2.0, 2.0, HandleKind::ClipEnd)
    });
    const auto sliced = original->sliceToLocalRange(0.0, 1.0);
    if (!sliced || sliced->handles().size() != 3 || sliced->totalDurationSeconds() != 1.0)
        return false;
    const auto& inner = sliced->handles()[1];
    const auto& last = sliced->handles().back();
    return inner.id == 21 && inner.source_seconds == 0.5
        && std::abs(inner.output_seconds - 9.0 / 11.0) < 1e-12
        && std::abs(sliced->tauForward(0.5) - 9.0 / 11.0) < 1e-12
        && last.kind == HandleKind::ClipEnd
        && last.source_seconds == 1.0 && last.output_seconds == 1.0;
}

bool checkSliceNormalizesBoundaryHandles(const TimeGridSnapshot& original)
{
    const auto aligned = original.sliceToLocalRange(0.5, 1.5);
    if (!aligned || aligned->handles().size() != 3)
        return false;
    const auto& anchors = aligned->handles();
    if (anchors[0].source_seconds != 0.0 || anchors[0].output_seconds != 0.0
        || anchors[1].id != 21 || anchors[1].source_seconds != 0.5
        || std::abs(anchors[1].output_seconds - 2.0 / 3.0) > 1e-12
        || anchors[2].source_seconds != 1.0 || anchors[2].output_seconds != 1.0)
        return false;

    const auto wider = original.sliceToLocalRange(0.25, 1.75);
    if (!wider || wider->handles().size() != 5)
        return false;
    const auto& handles = wider->handles();
    return handles[1].source_seconds == 0.25 && std::abs(handles[1].output_seconds - 6.0 / 13.0) < 1e-12
        && handles[2].source_seconds == 0.75 && std::abs(handles[2].output_seconds - 12.0 / 13.0) < 1e-12
        && handles[3].source_seconds == 1.25 && std::abs(handles[3].output_seconds - 15.0 / 13.0) < 1e-12;
}

bool checkSlicePreservesExactEndpointSpacing(const TimeGridSnapshot& original)
{
    const auto sliced = original.sliceToLocalRange(0.35, 1.65);
    if (!sliced || sliced->handles().size() != 5)
        return false;

    const auto& handles = sliced->handles();
    return std::abs(handles[1].source_seconds - 0.15) < 1e-12
        && std::abs(handles[1].output_seconds - 26.0 / 85.0) < 1e-12
        && std::abs(handles[2].source_seconds - 0.65) < 1e-12
        && std::abs(handles[2].output_seconds - 208.0 / 255.0) < 1e-12
        && std::abs(handles[3].source_seconds - 1.15) < 1e-12
        && std::abs(handles[3].output_seconds - 91.0 / 85.0) < 1e-12
        && std::abs(handles.back().source_seconds - 1.3) < 1e-12
        && std::abs(handles.back().output_seconds - 1.3) < 1e-12;
}

bool checkSliceInsufficientEndpointSpacingIsIdentity(const TimeGridSnapshot& original)
{
    // 各有一个内锚距端点仅 100 ms，不能只删掉它而保留另一个合法内锚。
    const auto nearStart = original.sliceToLocalRange(0.4, 1.5);
    const auto nearEnd = original.sliceToLocalRange(0.5, 1.6);
    return nearStart && nearStart->isIdentity() && nearStart->handles().size() == 2
        && std::abs(nearStart->totalDurationSeconds() - 1.1) < 1e-12
        && nearEnd && nearEnd->isIdentity() && nearEnd->handles().size() == 2
        && std::abs(nearEnd->totalDurationSeconds() - 1.1) < 1e-12;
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

bool checkShortNoteAnchorDragKeepsUnselectedHandlesFixed()
{
    const auto original = grid({
        handle(10, 0.0, 0.0, HandleKind::ClipStart),
        handle(11, 0.2, 0.2, HandleKind::NoteBoundary),
        handle(12, 0.4, 0.4, HandleKind::NoteBoundary),
        handle(13, 0.415, 0.415, HandleKind::NoteBoundary),
        handle(14, 0.6, 0.6, HandleKind::NoteBoundary),
        handle(15, 1.0, 1.0, HandleKind::ClipEnd)
    });
    bool rejected = false;
    const auto result = planTimeGridDrag(original, 11, 0.2, 0.23, 11, {14}, false, rejected);
    if (!result || rejected
        || std::abs(result->handles()[1].output_seconds - 0.23) >= 1e-12
        || result->handles()[2].output_seconds != 0.4
        || result->handles()[3].output_seconds != 0.415
        || std::abs(result->handles()[4].output_seconds - 0.63) >= 1e-12)
        return false;

    const auto together = planTimeGridDrag(original, 12, 0.4, 0.49, 12, {13}, false, rejected);
    const auto single = planTimeGridMoves(original, {{12, 0.41}});
    return together && !rejected && single
        && std::abs(together->handles()[2].output_seconds - 0.49) < 1e-12
        && std::abs(together->handles()[3].output_seconds - 0.505) < 1e-12
        && together->handles()[1].output_seconds == 0.2
        && together->handles()[4].output_seconds == 0.6
        && std::abs(single->handles()[2].output_seconds - 0.4075) < 1e-12
        && single->handles()[3].output_seconds == 0.415;
}

bool checkMoveFromTrim()
{
    const auto original = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.4, 0.4, HandleKind::UserAdded),
        handle(3, 1.0, 1.0, HandleKind::ClipEnd)
    });
    const auto oldProjection = planTimeGridMoves(original, {{2, 0.5}});
    if (!oldProjection || std::abs(oldProjection->handles()[1].output_seconds
                                   - oldProjection->tauForward(0.2) - 0.25) > 1e-9)
        return false;
    const auto moved = planTimeGridMoveFromTrim(original, 2, 0.2, 0.3);
    if (!moved || std::abs(moved->handles()[1].output_seconds - moved->tauForward(0.2) - 0.3) > 1e-9)
        return false;

    const auto boundary = planNoteBoundaryDrag(original, 0.6, 0.4, 1.0);
    const auto warped = planTimeGridMoveFromTrim(boundary.grid, boundary.handleId, 0.5, 0.13);
    return warped && std::abs(warped->tauForward(0.6) - warped->tauForward(0.5) - 0.13) < 1e-9
        && !planTimeGridMoveFromTrim(original, 2, 0.4, 0.1);
}

bool checkVoicedDragMinimum()
{
    const auto original = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.4, 0.4, HandleKind::NoteBoundary),
        handle(3, 0.435, 0.435, HandleKind::NoteBoundary),
        handle(4, 0.47, 0.47, HandleKind::NoteBoundary),
        handle(5, 1.0, 1.0, HandleKind::ClipEnd)
    });
    PitchCurve curve;
    curve.setHopSize(160);
    curve.setSampleRate(16000);
    curve.setOriginalF0(std::vector<float>(100, 220.0f));
    const auto voiced = curve.getSnapshot();
    curve.setOriginalF0(std::vector<float>(100, 0.0f));
    const auto unvoiced = curve.getSnapshot();
    bool rejected = false;
    const auto drag = [&](const auto& from, double target, const auto& pitch, bool alt) {
        return planTimeGridDrag(from, 3, from->handles()[2].output_seconds,
                                target, 0, {}, alt, rejected, pitch.get());
    };
    const auto left = drag(original, 0.42, voiced, false);
    const auto right = drag(original, 0.45, voiced, true);
    const auto silent = drag(original, 0.42, unvoiced, false);
    const auto move = planTimeGridMoves(original, {{3, 0.42}}, voiced.get());
    const auto silentMove = planTimeGridMoves(original, {{3, 0.42}}, unvoiced.get());
    if (!left || !right || !silent || !move || !silentMove || rejected
        || std::abs(move->handles()[2].output_seconds - left->handles()[2].output_seconds) > 1e-12
        || std::abs(silentMove->handles()[2].output_seconds - silent->handles()[2].output_seconds) > 1e-12
        || std::abs(left->handles()[2].output_seconds - 0.434) > 1e-12
        || std::abs(right->handles()[2].output_seconds - 0.436) > 1e-12
        || std::abs(silent->handles()[2].output_seconds - 0.42) > 1e-12)
        return false;
    const auto existingShort = drag(original, 0.42, unvoiced, false);
    const auto notShorter = drag(existingShort, 0.419, voiced, false);
    const auto longer = drag(existingShort, 0.435, voiced, false);
    return notShorter && longer && !rejected
        && std::abs(notShorter->handles()[2].output_seconds - 0.42) < 1e-12
        && std::abs(longer->handles()[2].output_seconds - 0.435) < 1e-12;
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

bool checkNoteBoundaryDrag()
{
    const auto original = insertGrid();
    const auto plan = planNoteBoundaryDrag(original, 0.60, 0.56, 0.64);
    if (!plan.grid || plan.grid->handles().size() != 7 || original->handles().size() != 4
        || std::abs(plan.outputSeconds - 0.55) > 1e-12)
        return false;

    for (const auto& h : plan.grid->handles())
        if (h.kind == HandleKind::NoteBoundary
            && std::abs(h.output_seconds - original->tauForward(h.source_seconds)) > 1e-12)
            return false;

    bool rejected = false;
    const auto edited = planTimeGridDrag(plan.grid, plan.handleId, plan.outputSeconds,
                                         0.56, 0, {}, false, rejected);
    if (!edited || rejected || std::abs(edited->tauForward(0.60) - 0.56) > 1e-12)
        return false;
    for (double source : {0.0, 0.5, 0.56, 0.64, 0.7, 1.2})
        if (std::abs(edited->tauForward(source) - original->tauForward(source)) > 1e-12)
            return false;

    const auto reuse = planNoteBoundaryDrag(edited, 0.60, 0.56, 0.64);
    return reuse.grid && reuse.handleId == plan.handleId && reuse.grid->handles().size() == 7
        && !planNoteBoundaryDrag(nullptr, 0.6, 0.56, 0.64).grid
        && !planNoteBoundaryDrag(original, 0.6, 0.595, 0.64).grid
        && !planNoteBoundaryDrag(original, 0.6, 0.6, 0.64).grid
        && !grid({
            handle(1, 0.0, 0.0, HandleKind::ClipStart),
            handle(2, 0.2, 0.2, HandleKind::OnsetVoiced),
            handle(3, 0.25, 0.25, HandleKind::NoteBoundary),
            handle(4, 0.3, 0.3, HandleKind::UserAdded),
            handle(5, 0.6, 0.6, HandleKind::ClipEnd)
        });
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

// 構造含多個非端點 handle 的網格（中間帶 warp，便於驗證刪除不影響保留 handle）。
std::shared_ptr<const TimeGridSnapshot> batchDeleteGrid()
{
    return grid({
        handle(51, 0.0, 0.0, HandleKind::ClipStart),
        handle(52, 0.3, 0.32),
        handle(53, 0.6, 0.55),
        handle(54, 0.9, 0.9),
        handle(55, 1.5, 1.5, HandleKind::ClipEnd)
    });
}

// 驗證網格基本不變量：嚴格遞增、端點位置、總時長守恆。
bool gridInvariantsHold(const TimeGridSnapshot& snapshot)
{
    const auto& handles = snapshot.handles();
    if (handles.size() < 2 || handles.front().kind != HandleKind::ClipStart
        || handles.back().kind != HandleKind::ClipEnd
        || handles.front().source_seconds != 0.0 || handles.front().output_seconds != 0.0)
        return false;
    for (size_t i = 1; i < handles.size(); ++i) {
        if (handles[i].source_seconds <= handles[i - 1].source_seconds
            || handles[i].output_seconds <= handles[i - 1].output_seconds)
            return false;
    }
    for (size_t i = 1; i + 1 < handles.size(); ++i)
        if (handles[i].isEndpoint())
            return false;
    return std::abs(handles.back().source_seconds - handles.back().output_seconds) < 1e-9;
}

bool checkBatchDeleteMultipleValidHandles()
{
    const auto original = batchDeleteGrid();
    if (original == nullptr)
        return false;
    const auto result = planTimeGridDeleteMany(original, {52, 54});
    if (result.status != TimeGridDeleteStatus::Deleted || result.snapshot == nullptr)
        return false;

    // 應刪除 52、54，保留 51、53、55。
    const auto& handles = result.snapshot->handles();
    if (handles.size() != 3 || handles[0].id != 51 || handles[1].id != 53 || handles[2].id != 55)
        return false;
    if (result.deletedHandleIds.size() != 2)
        return false;
    const auto deleted = std::vector<uint64_t>(result.deletedHandleIds);
    if (std::find(deleted.begin(), deleted.end(), 52) == deleted.end()
        || std::find(deleted.begin(), deleted.end(), 54) == deleted.end())
        return false;

    // 保留 handle 的 source/output（stretch 關係）不得改變。
    if (handles[1].source_seconds != 0.6 || std::abs(handles[1].output_seconds - 0.55) > 1e-12)
        return false;
    if (!gridInvariantsHold(*result.snapshot))
        return false;
    // 原快照不得被修改。
    return original->handles().size() == 5;
}

bool checkBatchDeleteAdjacentHandles()
{
    const auto original = batchDeleteGrid();
    const auto result = planTimeGridDeleteMany(original, {52, 53, 54});
    if (result.status != TimeGridDeleteStatus::Deleted || result.snapshot == nullptr)
        return false;
    const auto& handles = result.snapshot->handles();
    // 只剩兩個端點，映射回歸 identity。
    return handles.size() == 2
        && handles[0].kind == HandleKind::ClipStart
        && handles[1].kind == HandleKind::ClipEnd
        && result.snapshot->isIdentity()
        && result.deletedHandleIds.size() == 3
        && gridInvariantsHold(*result.snapshot);
}

bool checkBatchDeleteMixedValidEndpointAndUnknown()
{
    const auto original = batchDeleteGrid();
    // 52 有效；51/55 是端點；99 不存在；0 是無效佔位；重複 ID 52 不得造成二次刪除。
    const auto result = planTimeGridDeleteMany(original, {52, 51, 55, 99, 0, 52});
    if (result.status != TimeGridDeleteStatus::Deleted || result.snapshot == nullptr)
        return false;
    const auto& handles = result.snapshot->handles();
    if (handles.size() != 4 || result.deletedHandleIds.size() != 1
        || result.deletedHandleIds[0] != 52)
        return false;
    // 端點必須仍在原位。
    if (handles.front().id != 51 || handles.back().id != 55)
        return false;
    return gridInvariantsHold(*result.snapshot);
}

bool checkBatchDeleteOnlyEndpointsOrUnknownIsNotApplied()
{
    const auto original = batchDeleteGrid();
    const auto endpointsOnly = planTimeGridDeleteMany(original, {51, 55});
    const auto unknownOnly = planTimeGridDeleteMany(original, {98, 99});
    const auto mixed = planTimeGridDeleteMany(original, {51, 99});
    const auto empty = planTimeGridDeleteMany(original, {});
    const auto nullGrid = planTimeGridDeleteMany(nullptr, {52});
    return endpointsOnly.status == TimeGridDeleteStatus::Endpoint
        && endpointsOnly.snapshot == nullptr
        && endpointsOnly.deletedHandleIds.empty()
        && unknownOnly.status == TimeGridDeleteStatus::NotFound
        && unknownOnly.snapshot == nullptr
        && mixed.status == TimeGridDeleteStatus::Endpoint
        && mixed.snapshot == nullptr
        && empty.status == TimeGridDeleteStatus::NotFound
        && empty.snapshot == nullptr
        && nullGrid.status == TimeGridDeleteStatus::NotFound
        && nullGrid.snapshot == nullptr;
}

bool checkTimeGridHandleProjectionIsPlacementScoped()
{
    const auto sharedGrid = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.5, 0.5, HandleKind::InternalOnset),
        handle(3, 1.0, 1.25, HandleKind::InternalOnset),
        handle(4, 1.5, 1.5, HandleKind::NoteBoundary),
        handle(5, 2.0, 2.0, HandleKind::ClipEnd)
    });
    if (!sharedGrid)
        return false;

    const ContentTimelineProjection left{0.0, 1.25, 0.0, 1.25};
    const ContentTimelineProjection right{1.25, 0.625, 1.375, 0.625};
    ViewMapper coords;
    coords.pixelsPerSecond = 100.0;
    const auto& handles = sharedGrid->handles();

    return coords.timeToX(right.projectContentTimeToTimeline(handles[1].output_seconds)) == 38
        && timeGridHandleX(left, coords, handles[0]) == 0
        && timeGridHandleX(left, coords, handles[1]) == 50
        && timeGridHandleX(left, coords, handles[2]) == 125
        && !timeGridHandleX(left, coords, handles[3])
        && !timeGridHandleX(right, coords, handles[1])
        && !timeGridHandleX(right, coords, handles[2])
        && timeGridHandleX(right, coords, handles[3]) == 138
        && timeGridHandleX(right, coords, handles[4]) == 188
        && !timeGridHandleX({}, coords, handles[1]);
}

bool checkDeleteAllTimeGridHandles()
{
    const auto original = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.3, 0.3, HandleKind::InternalOnset),
        handle(3, 0.6, 0.6, HandleKind::NoteBoundary),
        handle(4, 0.9, 0.9),
        handle(5, 1.5, 1.5, HandleKind::ClipEnd)
    });
    const auto cleared = planTimeGridDeleteAll(original);
    if (!original || !cleared || original->handles().size() != 5
        || original->isAutoSeedDisabled() || !cleared->isAutoSeedDisabled()
        || !cleared->isIdentity() || cleared->handles().size() != 2
        || cleared->handles().front().id != 1 || cleared->handles().back().id != 5
        || cleared->totalDurationSeconds() != original->totalDurationSeconds()
        || !gridInvariantsHold(*cleared))
        return false;

    const auto inserted = planTimeGridInsert(cleared, 0.5);
    return inserted.status == TimeGridInsertStatus::Inserted
        && inserted.snapshot->isAutoSeedDisabled()
        && !planTimeGridDeleteAll(cleared) && !planTimeGridDeleteAll(nullptr);
}

bool checkDeleteAllTimeGridHandlesInClipRange()
{
    const auto original = batchDeleteGrid();
    const auto cleared = planTimeGridDeleteAll(original, juce::Range<double>{0.54, 0.59});
    if (!cleared || cleared->handles().size() != 4)
        return false;
    const auto& handles = cleared->handles();
    return handles[1].id == 52 && handles[1].output_seconds == 0.32
        && handles[2].id == 54 && handles[2].output_seconds == 0.9
        && !planTimeGridDeleteAll(original, juce::Range<double>{0.0, 0.1})
        && !planTimeGridDeleteAll(original, juce::Range<double>{0.6, 0.6});
}

bool checkDeleteAllTimeGridUndoRedo()
{
    struct Commands : TestSupport::ContentEditCommandsStub
    {
        std::shared_ptr<const TimeGridSnapshot> current;

        TimeGridReplayResult replaceTimeGridIfCurrent(
            ContentKey, const std::shared_ptr<const TimeGridSnapshot>& expected,
            std::shared_ptr<const TimeGridSnapshot> replacement) override
        {
            if (current != expected)
                return TimeGridReplayResult::Conflict;
            current = std::move(replacement);
            return TimeGridReplayResult::Applied;
        }
    };

    const auto original = batchDeleteGrid();
    const auto cleared = planTimeGridDeleteAll(original);
    if (!cleared)
        return false;
    auto commands = std::make_shared<Commands>();
    commands->current = cleared;
    TimeGridEditAction action(commands, "Delete All Time Adjustment Lines",
                              {{{DomainKind::StandaloneClip, 1}, original, cleared}});
    return action.tryReplay(true) && commands->current == original
        && !commands->current->isAutoSeedDisabled()
        && action.tryReplay(false) && commands->current == cleared
        && commands->current->isAutoSeedDisabled();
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
    if (!checkAutoTransitionDependency())
        return 1;
    std::cout << "Third-note retune refreshes the preceding Auto transition.\n";
    if (!checkVoicedGapTransitionEntry())
        return 1;
    if (!checkGapWithoutPitchControls())
        return 1;
    if (!checkCombinedCorrectionKeepsIncomingManualFrames())
        return 1;
    if (!checkPitchControlsAcrossTransition())
        return 1;
    if (!checkNotePitchControls()) {
        std::cerr << "Flex-Tune, Humanize, or the off output regressed\n";
        return 1;
    }
    std::cout << "Flex-Tune preserves far pitches; Humanize preserves attacks and short notes; off is unchanged.\n";
    const bool remoteBoundary = checkRemoteZeroBoundaryInLocalRender();
    const bool fullClip = checkLocalCorrectionMatchesFullClip();
    const bool disjoint = checkDisjointRecomputeKeepsSlideTail();
    if (!remoteBoundary)
        std::cerr << "Local rendering ignored a distant zero-width clipping boundary\n";
    if (!disjoint)
        std::cerr << "A later disjoint correction range flattened the earlier slide tail\n";
    if (!remoteBoundary || !fullClip || !disjoint)
        return 1;
    std::cout << "Local correction matches a full render frame for frame across 480 edits, including 60 voiced-gap transition changes (30 with controls on, 30 off) and 60 combined pitch/transition resets.\n";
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
    const auto roundTrip = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.16, 0.17, HandleKind::NoteBoundary),
        handle(3, 0.18, 0.18, HandleKind::NoteBoundary),
        handle(4, 1.0, 1.0, HandleKind::ClipEnd)
    });
    if (!roundTrip || planTimeGridMoves(roundTrip, {{2, 0.17}})
        || !planTimeGridMoves(roundTrip, {{2, 0.16999}})) {
        std::cerr << "TimeGrid batch did not distinguish rounding from an actual edit\n";
        return 1;
    }
    std::cout << "TimeGrid batch treats round-off as a no-op but preserves real moves.\n";
    const auto altPlaced = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.2, 0.2, HandleKind::UserAdded),
        handle(3, 0.4, 0.21, HandleKind::UserAdded),
        handle(4, 0.6, 0.22, HandleKind::UserAdded),
        handle(5, 0.8, 0.8, HandleKind::UserAdded),
        handle(6, 1.0, 1.0, HandleKind::ClipEnd)
    });
    const auto partial = planTimeGridMoves(altPlaced, {{3, 0.211}, {5, 0.81}});
    if (!partial || partial->handles()[2].output_seconds != 0.21
        || partial->handles()[1].output_seconds != 0.2 || partial->handles()[3].output_seconds != 0.22
        || std::abs(partial->handles()[4].output_seconds - 0.81) > 1e-12
        || planTimeGridMoves(altPlaced, {{3, 0.211}})) {
        std::cerr << "TimeGrid batch dropped an independent move beside an infeasible Alt-spaced run\n";
        return 1;
    }
    std::cout << "TimeGrid batch preserves an infeasible Alt-spaced run and moves independent anchors.\n";
    const auto shortAnchors = grid({
        handle(1, 0.0, 0.0, HandleKind::ClipStart),
        handle(2, 0.20, 0.20, HandleKind::NoteBoundary),
        handle(3, 0.22, 0.22, HandleKind::NoteBoundary),
        handle(4, 0.24, 0.24, HandleKind::NoteBoundary),
        handle(5, 1.0, 1.0, HandleKind::ClipEnd)
    });
    const auto batch = planTimeGridMoves(shortAnchors, {{2, 0.202}, {4, 0.242}});
    if (!batch || batch->handles()[1].output_seconds != 0.202
        || batch->handles()[2].output_seconds != 0.22 || batch->handles()[3].output_seconds != 0.242) {
        std::cerr << "TimeGrid batch rejected valid short-spaced moves or changed a fixed anchor\n";
        return 1;
    }
    std::cout << "TimeGrid batch accepts short-spaced note moves and preserves fixed anchors.\n";
    const auto balanced = planTimeGridMoves(shortAnchors, {{2, 0.225}, {3, 0.221}});
    if (!balanced || std::abs(balanced->handles()[1].output_seconds - 0.218) > 1e-12
        || std::abs(balanced->handles()[2].output_seconds - 0.228) > 1e-12) {
        std::cerr << "TimeGrid batch failed to share a spacing collision optimally\n";
        return 1;
    }
    const auto adjacent = planTimeGridMoves(shortAnchors, {{2, 0.10}, {3, 0.50}});
    if (!adjacent || std::abs(adjacent->handles()[1].output_seconds - 0.19) > 1e-12
        || std::abs(adjacent->handles()[2].output_seconds - 0.23) > 1e-12
        || adjacent->handles()[3].output_seconds != 0.24) {
        std::cerr << "TimeGrid batch dropped a feasible adjacent run before its neighbours settled\n";
        return 1;
    }
    std::cout << "TimeGrid batch settles a contiguous run against its fixed neighbours.\n";
    std::mt19937 random(522);
    std::uniform_real_distribution<double> target(0.08, 0.35);
    for (int trial = 0; trial < 500; ++trial) {
        const double first = target(random);
        const double second = target(random);
        const double previousFirst = std::clamp(first, 0.16, 0.22);
        const double previousSecond = std::clamp(second, std::max(previousFirst + 0.01, 0.20),
                                                std::min(previousFirst + 0.04, 0.23));
        const auto fit = planTimeGridMoves(shortAnchors, {{3, second}, {2, first}});
        const auto& handles = (fit ? fit : shortAnchors)->handles();
        const double a = handles[1].output_seconds;
        const double b = handles[2].output_seconds;
        const auto loss = [&](double x, double y) { return std::hypot(x - first, y - second); };
        if (handles.front().output_seconds != 0.0 || handles[3].output_seconds != 0.24
            || handles.back().output_seconds != 1.0 || a < 0.10 - 1e-12 || a > 0.40 + 1e-12
            || b < 0.20 - 1e-12 || b > 0.23 + 1e-12 || b - a < 0.01 - 1e-12 || b - a > 0.04 + 1e-12
            || loss(a, b) > loss(previousFirst, previousSecond) + 1e-12) {
            std::cerr << "TimeGrid exact fit was illegal or worse than the old clamp\n";
            return 1;
        }
    }
    std::cout << "TimeGrid exact batch fit is legal and no worse than the old clamp across 500 seeded moves.\n";
    if (planTimeGridMoves(shortAnchors, {})
        || planTimeGridMoves(shortAnchors, {{2, std::numeric_limits<double>::quiet_NaN()}, {3, 0.23}})) {
        std::cerr << "TimeGrid batch accepted empty or invalid requests\n";
        return 1;
    }
    if (!checkShortNoteAnchorDragKeepsUnselectedHandlesFixed()) {
        std::cerr << "TimeGrid group drag changed an unselected short-spaced note anchor\n";
        return 1;
    }
    std::cout << "TimeGrid group drag keeps short-spaced unselected note anchors fixed.\n";
    if (!checkMoveFromTrim()) {
        std::cerr << "TimeGrid moves did not land at the requested distance from the source trim\n";
        return 1;
    }
    if (!checkNoteBoundaryDrag()) {
        std::cerr << "TimeGrid note-anchor locality, spacing or reuse failed\n";
        return 1;
    }
    std::cout << "TimeGrid note anchors preserve warped mapping, localize drags, and retain regular spacing.\n";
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
    if (!checkVoicedDragMinimum()) {
        std::cerr << "TimeGrid voiced drag minimum failed\n";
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
    if (!checkSlicePreservesMinimumTailSpacing()) {
        std::cerr << "TimeGrid slice lost handle at 150 ms tail boundary\n";
        return 1;
    }
    if (!checkSliceNormalizesOutputSpan()) {
        std::cerr << "TimeGrid slice output span normalization failed\n";
        return 1;
    }
    const auto boundaryGrid = grid({
        handle(19, 0.0, 0.0, HandleKind::ClipStart),
        handle(20, 0.5, 0.8),
        handle(21, 1.0, 1.2),
        handle(22, 1.5, 1.4),
        handle(23, 2.0, 2.0, HandleKind::ClipEnd)
    });
    if (!boundaryGrid || !checkSliceNormalizesBoundaryHandles(*boundaryGrid)) {
        std::cerr << "TimeGrid slice boundary handle normalization failed\n";
        return 1;
    }
    if (!checkSlicePreservesExactEndpointSpacing(*boundaryGrid)) {
        std::cerr << "TimeGrid slice failed at exact 150 ms spacing from both endpoints\n";
        return 1;
    }
    if (!checkSliceInsufficientEndpointSpacingIsIdentity(*boundaryGrid)) {
        std::cerr << "TimeGrid slice with insufficient endpoint spacing must be entirely identity\n";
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
    if (!checkBatchDeleteMultipleValidHandles()) {
        std::cerr << "TimeGrid batch delete of multiple valid handles failed\n";
        return 1;
    }
    if (!checkBatchDeleteAdjacentHandles()) {
        std::cerr << "TimeGrid batch delete of adjacent handles failed\n";
        return 1;
    }
    if (!checkBatchDeleteMixedValidEndpointAndUnknown()) {
        std::cerr << "TimeGrid batch delete with mixed endpoint/unknown ids failed\n";
        return 1;
    }
    if (!checkBatchDeleteOnlyEndpointsOrUnknownIsNotApplied()) {
        std::cerr << "TimeGrid batch delete of endpoint/unknown-only ids was wrongly applied\n";
        return 1;
    }
    std::cout << "TimeGrid batch delete removes multiple non-endpoint handles in one validated snapshot.\n";
    if (!checkTimeGridHandleProjectionIsPlacementScoped()) {
        std::cerr << "TimeGrid handle projection leaked outside its playback placement\n";
        return 1;
    }
    std::cout << "TimeGrid handles project only within their playback placement on a shared grid.\n";
    if (!checkDeleteAllTimeGridHandles() || !checkDeleteAllTimeGridHandlesInClipRange()
        || !checkDeleteAllTimeGridUndoRedo()) {
        std::cerr << "TimeGrid delete all, clip scoping, or undo/redo failed\n";
        return 1;
    }
    std::cout << "TimeGrid delete all preserves endpoints and clip scope, and replays the auto-seed state on undo/redo.\n";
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
