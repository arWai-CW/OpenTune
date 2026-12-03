#include "../Source/Plugin/Capture/CaptureSession.h"
#include "../Source/Utils/TimeCoordinate.h"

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
    std::puts("CapturePersistence tests passed.");
    return 0;
}
