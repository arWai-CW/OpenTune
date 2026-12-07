#include "../Source/Plugin/Capture/CaptureSession.h"
#include "../Source/Utils/TimeCoordinate.h"
#include "../Source/VocalCleanup/VocalCleanupArchive.h"

#include <algorithm>
#include <cstdio>
#include <vector>

namespace {

using OpenTune::ContentKey;
using OpenTune::DomainKind;
using OpenTune::Capture::CaptureSession;
using OpenTune::Capture::ProcessorBindings;

bool containsObjectId(const std::vector<ContentKey>& keys, uint64_t objectId)
{
    return std::any_of(keys.begin(), keys.end(), [objectId](const ContentKey& key) {
        return key.domainKind == DomainKind::RegularVST3Capture && key.objectId == objectId;
    });
}

std::shared_ptr<juce::AudioBuffer<float>> makeAudio(int samples)
{
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, samples);
    audio->clear();
    return audio;
}

bool testEmptyArchive()
{
    CaptureSession source({});
    const auto archive = source.serialize();

    CaptureSession restored({});
    return restored.deserialize(archive) && restored.listSegments().empty();
}

bool testReplaceRetireSemantics()
{
    CaptureSession archiveSource({});
    archiveSource.testInjectEditedSegment(0.0, 1.0, 5, makeAudio(44100), 44100.0);
    const auto archive = archiveSource.serialize();

    std::vector<ContentKey> retired;
    ProcessorBindings bindings;
    bindings.retireSegment = [&retired](ContentKey key) { retired.push_back(key); };
    CaptureSession restored(std::move(bindings));

    restored.testInjectEditedSegment(0.0, 1.0, 5, makeAudio(44100), 44100.0);
    restored.testInjectProcessingSegment(0.0, 2.0, 7, makeAudio(88200), 44100.0);

    // The restored archive reuses key 5 and replaces key 7. The stale owner of key 5
    // must not retire the cache the restored segment republishes.
    if (!restored.deserialize(archive))
        return false;

    for (int tick = 0; tick < 8; ++tick)
        restored.tick();

    const auto segments = restored.listSegments();
    return segments.size() == 1
        && segments.front().contentKey.objectId == 5
        && !containsObjectId(retired, 5)
        && containsObjectId(retired, 7);
}

bool testTrimmedCaptureOrigins()
{
    constexpr double rate = 48000.0;
    constexpr int64_t takeStart = 48000;
    constexpr int64_t localStart = 12000;
    constexpr int frames = 8000;
    const auto seconds = [&](int64_t sample) { return OpenTune::TimeCoordinate::samplesToSeconds(sample, rate); };
    const ContentKey key{DomainKind::RegularVST3Capture, 5, 0};
    auto pcm = makeAudio(frames);
    pcm->setSample(0, 0, 0.5f);
    CaptureSession source({});
    source.testInjectEditedSegment(seconds(takeStart + localStart), seconds(frames), key.objectId, pcm, rate);
    source.findSegmentByContentKey(key)->takeOriginHostSample = takeStart;

    CaptureSession restored({});
    CaptureSession reopened({});
    if (!restored.deserialize(source.serialize()) || !reopened.deserialize(restored.serialize()))
        return false;
    bool passed = true;
    for (const auto* session : {&restored, &reopened}) {
        const auto* segment = session->findSegmentByContentKey(key);
        if (segment == nullptr)
            return false;
        const auto snapshot = segment->content->snapshotContent();
        if (snapshot->firstCanonicalSample != localStart
            || snapshot->nativeSource.firstSourceSample != localStart
            || snapshot->sourceWindow.sourceStartSeconds != seconds(localStart)
            || snapshot->sourceWindow.sourceEndSeconds != seconds(localStart + frames)
            || snapshot->nativeSource.buffer == nullptr
            || snapshot->nativeSource.buffer->getSample(0, 0) != 0.5f) {
            std::fputs("FAIL: restored trimmed PCM does not start at the source-window offset\n", stderr);
            passed = false;
        }
        if (segment->takeOriginHostSample != takeStart) {
            std::fputs("FAIL: restored take origin is not preserved on re-save\n", stderr);
            passed = false;
        }
        const auto& grid = snapshot->timeGrid;
        if (!grid || !grid->isIdentity()
            || grid->tauInverse(seconds(frames / 2)) != seconds(frames / 2)
            || grid->tauInverse(seconds(frames + 1)) != seconds(frames)) {
            std::fputs("FAIL: restored capture timeline clamps before the end of the PCM span\n", stderr);
            passed = false;
        }
    }
    return passed;
}

bool testTransitionPersistence()
{
    const ContentKey key{DomainKind::RegularVST3Capture, 5, 0};
    CaptureSession source({});
    source.testInjectEditedSegment(0.0, 1.0, key.objectId, makeAudio(16000), 16000.0);
    auto* segment = source.findSegmentByContentKey(key);
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 160, 16000.0);
    segment->content->applyPitchCurve(curve);
    std::vector<OpenTune::Note> notes(2);
    notes[0].endTime = notes[1].startTime = 0.2;
    notes[1].endTime = 0.4;
    notes[0].pitch = notes[1].pitch = 220.0f;
    segment->content->applyNotes(notes);
    const auto legacy = source.serialize();
    notes[0].outgoingTransitionSeconds = 0.25;
    notes[0].flexTuneCents = 75.0f;
    notes[0].humanize = 0.375f;
    segment->content->applyNotes(notes);
    CaptureSession restored({});
    const auto check = [&](const auto& archive, double expected) {
        if (!restored.deserialize(archive))
            return false;
        const auto* restoredSegment = restored.findSegmentByContentKey(key);
        if (!restoredSegment)
            return false;
        const auto snapshot = restoredSegment->content->snapshotContent();
        return snapshot->notes.size() == 2
            && snapshot->notes[0].outgoingTransitionSeconds == expected
            && snapshot->notes[0].flexTuneCents == (expected < 0.0 ? 0.0f : 75.0f)
            && snapshot->notes[0].humanize == (expected < 0.0 ? 0.0f : 0.375f)
            && snapshot->notes[1].flexTuneCents == 0.0f && snapshot->notes[1].humanize == 0.0f
            && snapshot->notes[1].outgoingTransitionSeconds == -1.0;
    };
    return check(legacy, -1.0) && check(source.serialize(), 0.25);
}

bool testLargeVocalCleanupArchive()
{
    using namespace OpenTune::VocalCleanup;
    constexpr int count = 12000;
    constexpr double interval = 0.025;
    constexpr double sampleRate = 12000.0;
    constexpr double duration = count * interval;
    const ContentKey key{DomainKind::RegularVST3Capture, 5, 0};
    CaptureSession source({});
    source.testInjectEditedSegment(0.0, duration, key.objectId,
        makeAudio(static_cast<int>(duration * sampleRate)), sampleRate);

    Regions regions;
    regions.reserve(count);
    for (int i = 0; i < count; ++i) {
        const double begin = i * interval;
        regions.push_back({begin, begin + 0.02, Kind::Sibilant, -9.0f, 0.0, 0.001});
    }
    if (toXml(regions)->toString().getNumBytesAsUTF8() <= 1024 * 1024)
        return false;
    if (!source.applyVocalCleanup(key, regions))
        return false;
    CaptureSession restored({});
    if (!restored.deserialize(source.serialize()))
        return false;
    const auto* segment = restored.findSegmentByContentKey(key);
    return segment != nullptr && segment->content->snapshotContent()->vocalCleanup == regions;
}

} // namespace

int main()
{
    if (!testEmptyArchive())
    {
        std::fputs("FAIL: empty capture archive\n", stderr);
        return 1;
    }

    if (!testReplaceRetireSemantics())
    {
        std::fputs("FAIL: capture replace retire semantics\n", stderr);
        return 1;
    }

    if (!testTrimmedCaptureOrigins())
        return 1;
    if (!testTransitionPersistence()) {
        std::fputs("FAIL: Capture transition override or Auto did not round trip\n", stderr);
        return 1;
    }
    std::puts("Capture: explicit transition and legacy Auto round-trip.");
    if (!testLargeVocalCleanupArchive()) {
        std::fputs("FAIL: large Capture vocal cleanup archive did not round trip\n", stderr);
        return 1;
    }
    std::puts("Capture: vocal cleanup larger than the metadata cap round-trips.");
    std::puts("CapturePersistence tests passed.");
    return 0;
}
