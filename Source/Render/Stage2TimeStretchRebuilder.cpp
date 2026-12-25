#include "Stage2TimeStretchRebuilder.h"

#include "ContentRenderService.h"

#include "../Inference/SoundTouchStretcher.h"
#include "../Inference/TimeStretchCache.h"
#include "../Utils/AppLogger.h"
#include "../Utils/PlaybackAudioReader.h"

namespace OpenTune {

/**
 * Stage2 rebuild — consumes only the immutable snapshot/audio carried by the
 * request. Stage1 canonical PCM is read through a source-domain request that
 * carries only the audio and RenderCache needed by readCanonicalAudio.
 */
bool Stage2TimeStretchRebuilder::rebuild(ContentRenderService& crs,
                                          const Stage2Request& request)
{
    const auto contentKey = request.contentKey;
    const auto validated = makeStage2Request(contentKey, request);
    if (!validated) {
        AppLogger::warn("Stage2: invalid request inputs for contentKey objectId="
                        + juce::String(static_cast<juce::int64>(contentKey.objectId)));
        return false;
    }

    const auto& snapshot = *validated->contentSnapshot;
    const auto& audioBuffer = validated->audioBuffer;
    const double sampleRate = validated->audioSampleRate;

    // 同 revision 的合法 republish 会换 snapshot 指针，指针相等不是新鲜度判据；
    // 新鲜度由发布源构造请求身份后按 Stage2RequestIdentity 统一比较。
    const auto isCurrentPublishedRequest = [&]() {
        PlaybackReadSource published;
        if (!crs.getPlaybackReadSource(contentKey, published))
            return false;
        const auto current = makeStage2Request(contentKey, published);
        return current.has_value() && sameStage2Request(*validated, *current);
    };

    if (!isCurrentPublishedRequest())
        return false;

    // identity TimeGrid 不需要 Stage2；mutation 已在发布新 snapshot 时失效旧输出。
    if (snapshot.timeGrid->isIdentity()) {
        return true;
    }

    auto stage1 = crs.getRenderCache(contentKey);
    const auto stage1State = stage1 ? stage1->getStateSnapshot() : RenderCache::StateSnapshot{};
    if (contentKey.domainKind == DomainKind::ARAAudioModification
        && stage1State.chunkStats.hasActiveWork())
        return false;
    const int channels = audioBuffer->getNumChannels();
    auto stretcher = crs.getStretcher(contentKey, sampleRate, channels);
    if (stretcher == nullptr)
        return false;

    const uint32_t buildGen = crs.getTimeStretchCache().beginBuild(contentKey);
    juce::AudioBuffer<float> editedInput;
    const auto* input = audioBuffer.get();
    if (stage1State.hasPublishedAudio)
    {
        const int totalSamples = input->getNumSamples();
        editedInput.setSize(channels, totalSamples);
        if (readCanonicalAudio({audioBuffer, std::move(stage1), 0, totalSamples},
                               editedInput, 0) != totalSamples)
            return false;
        input = &editedInput;
    }

    auto output = stretcher->stretch(*input, *snapshot.timeGrid, snapshot.pitchCurve.get(),
        static_cast<float>(snapshot.pitchShiftSettings.getPitchRatio()));
    if (output.getNumSamples() == 0 || !isCurrentPublishedRequest())
        return false;

    const int64_t firstOutput = TimeCoordinate::secondsToSamplesNearest(
        snapshot.timeGrid->handles().front().output_seconds, sampleRate);
    crs.getTimeStretchCache().storeBuffer(contentKey, std::move(output),
        snapshot.contentRevision, snapshot.timeGridRevision, sampleRate, buildGen, firstOutput);
    return true;
}

} // namespace OpenTune
