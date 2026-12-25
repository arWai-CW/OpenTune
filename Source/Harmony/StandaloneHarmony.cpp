#include "StandaloneHarmony.h"
#include "ContourVoicing.h"
#include "EffectiveMelodyPitch.h"
#include "Content/ContentEditCommands.h"
#include "Content/StandaloneContentRepository.h"
#include "DSP/F0KeyDetector.h"
#include "PluginProcessor.h"
#include "StandaloneArrangement.h"
#include "Utils/LocalizationManager.h"
#include "Utils/PlacementFade.h"
#include "Utils/PlaybackAudioReader.h"
#include "Utils/PitchUtils.h"
#include "Utils/ScaleUiMapping.h"
#include "Utils/TimeCoordinate.h"
#include "Utils/TuningConfig.h"

namespace OpenTune::Harmony {
namespace {

struct BackingPlacement {
    StandaloneArrangement::PlaybackPlacement playback;
    StandaloneArrangement::PlaybackPlacementMix mix;
};

std::vector<BackingPlacement> backingPlacements(
    const OpenTuneAudioProcessor& processor, const StandaloneArrangement& arrangement, int trackId)
{
    std::vector<StandaloneArrangement::PlaybackPlacement> playbacks;
    std::vector<StandaloneArrangement::PlaybackPlacementMix> mixes;
    const auto* service = processor.getContentRenderService();
    if (trackId < 0 || !service)
        return {};
    const int count = arrangement.getNumPlacements(trackId);
    for (int index = 0; index < count; ++index) {
        StandaloneArrangement::Placement clip;
        if (!arrangement.getPlacementByIndex(trackId, index, clip))
            continue;
        StandaloneArrangement::PlaybackPlacement playback;
        if (!service->getPlaybackReadSource(clip.contentKey, playback.source)
            || !playback.hasPlayableSource())
            continue;
        playback.contentKey = clip.contentKey;
        playback.timelineStartSeconds = clip.timelineStartSeconds;
        playback.durationSeconds = clip.durationSeconds;
        playback.clipInSeconds = clip.clipInSeconds;
        StandaloneArrangement::PlaybackPlacementMix mix;
        mix.gain = clip.gain;
        mix.fadeInDuration = clip.fadeInDuration;
        mix.fadeOutDuration = clip.fadeOutDuration;
        playbacks.push_back(std::move(playback));
        mixes.push_back(mix);
    }
    StandaloneArrangement::buildPlaybackGeometry(playbacks, TimeCoordinate::kRenderSampleRate);
    std::vector<BackingPlacement> backing;
    backing.reserve(playbacks.size());
    for (std::size_t i = 0; i < playbacks.size(); ++i)
        backing.push_back({std::move(playbacks[i]), mixes[i]});
    return backing;
}

std::vector<ChordSpan> chordsForPlacement(
    const std::vector<BackingPlacement>& backing,
    const StandaloneArrangement::Placement& lead, float tuningHz)
{
    constexpr auto rate = TimeCoordinate::kRenderSampleRate;
    constexpr int decimation = static_cast<int>(rate) / kChordSampleRate;
    static_assert(rate == kChordSampleRate * decimation);
    std::optional<ChordAnalysisRange> available;
    for (const auto& entry : backing) {
        const auto& geo = entry.playback.sampleGeometry;
        if (geo.playbackBeginSample >= geo.playbackEndSample)
            continue;
        const auto first = TimeCoordinate::secondsToSamplesFloor(
            TimeCoordinate::samplesToSeconds(geo.playbackBeginSample, rate), kChordSampleRate);
        const auto end = TimeCoordinate::secondsToSamplesCeil(
            TimeCoordinate::samplesToSeconds(geo.playbackEndSample, rate), kChordSampleRate);
        if (available) {
            available->first = std::min(available->first, first);
            available->end = std::max(available->end, end);
        } else {
            available = ChordAnalysisRange{first, end};
        }
    }
    if (!available)
        return {};

    const auto [first, end] = backingChordAnalysisRange({
        TimeCoordinate::secondsToSamplesFloor(lead.timelineStartSeconds, kChordSampleRate),
        TimeCoordinate::secondsToSamplesCeil(lead.timelineEndSeconds(), kChordSampleRate)}, *available);
    if (first >= end)
        return {};

    std::vector<const BackingPlacement*> overlaps;
    for (const auto& entry : backing)
        if (entry.playback.sampleGeometry.playbackBeginSample < end * decimation
            && entry.playback.sampleGeometry.playbackEndSample > first * decimation)
            overlaps.push_back(&entry);
    if (overlaps.empty())
        return {};

    juce::AudioBuffer<float> audio;
    return detectBackingChords(first, end, tuningHz, [&](std::int64_t start, float* left, float* right, int count) {
        const auto windowStart = start * decimation;
        for (const auto* entry : overlaps) {
            const auto& clip = entry->playback;
            const auto& mix = entry->mix;
            const auto& geometry = clip.sampleGeometry;
            const auto begin = std::max(windowStart, geometry.playbackBeginSample);
            const auto finish = std::min(windowStart + count * decimation, geometry.playbackEndSample);
            if (begin >= finish)
                continue;

            const auto size = static_cast<int>(finish - begin);
            const double offset = TimeCoordinate::samplesToSeconds(begin - geometry.playbackBeginSample, rate);
            audio.setSize(2, size, false, false, true);
            PlaybackReadRequest request(clip.source, begin - geometry.offsetSamples, rate,
                                        size, clip.outputAnchorSeconds + offset);
            request.cleanupEdgeFades = clip.cleanupEdgeFades;
            const int read = readExportPlaybackAudio(request, audio, 0);
            for (int i = 0; i < read; ++i) {
                const float fade = placementFadeGain(offset + TimeCoordinate::samplesToSeconds(i, rate),
                    clip.durationSeconds, mix.fadeInDuration, mix.fadeOutDuration);
                const auto sample = (begin - windowStart + i) / decimation;
                const float gain = mix.gain * fade / decimation;
                left[sample] += audio.getSample(0, i) * gain;
                right[sample] += audio.getSample(1, i) * gain;
            }
        }
    });
}

std::vector<Note> melodyForPlacement(const EditableContentSnapshot& source,
                                     const StandaloneArrangement::Placement& placement)
{
    auto notes = source.notes;
    if (notes.empty()) {
        if (auto initial = ContentEditCommands::planInitialNotesOnly(source, {})) {
            notes = std::move(initial->afterNotesInRange);
            const auto ratio = static_cast<float>(source.pitchShiftSettings.getPitchRatio());
            for (auto& note : notes) {
                note.pitch *= ratio;
                note.originalPitch *= ratio;
            }
        }
    }

    const double start = placement.clipInSeconds;
    const auto& grid = *source.timeGrid;
    const double end = grid.tauInverse(grid.tauForward(start) + placement.durationSeconds);
    for (auto& note : notes) {
        note.startTime = std::max(note.startTime, start);
        note.endTime = std::min(note.endTime, end);
    }
    notes.erase(std::remove_if(notes.begin(), notes.end(), [](const Note& note) {
        const float pitch = note.getAdjustedPitch();
        return !note.isVoiced || !std::isfinite(pitch) || pitch <= 0.0f
            || !(note.startTime < note.endTime);
    }), notes.end());
    std::stable_sort(notes.begin(), notes.end(), [](const Note& a, const Note& b) {
        return a.startTime < b.startTime;
    });
    return notes;
}

DetectedKey resolveKey(const EditableContentSnapshot& source, const std::vector<MelodyNote>& melody)
{
    auto key = source.detectedKey;
    if (key.origin == Origin::Automatic) {
        key.root = static_cast<Key>(transposedPitchClass(
            static_cast<int>(key.root), source.pitchShiftSettings.getTotalCents() / 100.0));
        return key;
    }
    if (key.origin == Origin::Manual)
        return key;
    std::vector<float> pitches;
    std::vector<float> weights;
    for (const auto& note : melody) {
        pitches.push_back(PitchUtils::midiToFreq(note.midi));
        const auto duration = static_cast<float>(std::min(1.0, note.end - note.start));
        weights.push_back(duration * duration);
    }
    return F0KeyDetector{}.detect(pitches, weights);
}

std::array<EditableContentSnapshot, kVoiceCount> makeVoices(
    const EditableContentSnapshot& source, const std::vector<Note>& notes,
    const StandaloneArrangement::Placement& placement, const std::vector<ChordSpan>& chords)
{
    const auto timeline = F0Timeline::forCurve(*source.pitchCurve);
    const auto& grid = *source.timeGrid;
    const double timelineOffset = placement.timelineStartSeconds - grid.tauForward(placement.clipInSeconds);
    std::vector<MelodyNote> melody;
    melody.reserve(notes.size());
    for (const auto& note : notes) {
        const int midi = representativeMidi(timeline, note.startTime, note.endTime,
            note.getAdjustedPitch(), [&source](int first, int last, auto&& sink) {
                source.forEachEffectiveF0Span(first, last, sink);
            });
        const auto chord = chordForSpan(chords, timelineOffset + grid.tauForward(note.startTime),
                                       timelineOffset + grid.tauForward(note.endTime));
        melody.push_back({note.startTime, note.endTime, midi, chord});
    }
    const auto key = resolveKey(source, melody);
    const auto scale = buildInScalePitchClasses(scaleToUiScaleType(key.scale), static_cast<int>(key.root));
    const auto harmony = voiceMelody(melody, scale);

    std::array<EditableContentSnapshot, kVoiceCount> voices{source, source};
    for (int part = 0; part < kVoiceCount; ++part) {
        auto& voice = voices[part];
        voice.notes = notes;
        voice.noteTopologyInitialized = true;
        voice.referenceFeatures = {};
        for (std::size_t i = 0; i < notes.size(); ++i) {
            auto& note = voice.notes[i];
            if (!(note.originalPitch > 0.0f))
                note.originalPitch = note.pitch;
            note.pitch = PitchUtils::midiToFreq(part == 0 ? harmony[i].upper : harmony[i].lower);
            note.pitchOffset = 0.0f;
            note.retuneSpeed = PitchControlConfig::kDefaultRetuneSpeedNormalized;
            note.flexTuneCents = 0.0f;
            note.humanize = 0.0f;
        }
        auto curve = PitchCurve::fromSnapshot(source.pitchCurve);
        curve->replaceCorrectionSegments({});
        NoteCorrectionParams params;
        params.sourcePitchRatio = static_cast<float>(source.pitchShiftSettings.getPitchRatio());
        params.followGlobalRetuneSpeed = PitchControlConfig::kDefaultRetuneSpeedNormalized;
        PitchCorrectionSegment::ParameterSnapshot explicitParams;
        explicitParams.retuneSpeed = PitchControlConfig::kDefaultRetuneSpeedNormalized;
        explicitParams.vibratoDepth = PitchControlConfig::kDefaultVibratoDepth;
        explicitParams.vibratoRate = PitchControlConfig::kDefaultVibratoRateHz;
        params.explicitParameters = explicitParams;
        voice.pitchCurve = curve->applyCorrectionToRanges(
            voice.notes, {{0, static_cast<int>(source.pitchCurve->size())}}, params);
    }
    return voices;
}

} // namespace

TrackResult generateTracks(OpenTuneAudioProcessor& processor, int sourceTrack, int visibleCount,
                           int backingTrack)
{
    auto* arrangement = processor.getStandaloneArrangement();
    auto* repository = processor.getStandaloneContentRepository();
    if (!arrangement || !repository || sourceTrack < 0 || sourceTrack >= visibleCount)
        return TrackResult::Failed;
    if (visibleCount + kVoiceCount > arrangement->getNumTracks())
        return TrackResult::TrackLimit;

    using Placement = StandaloneArrangement::Placement;
    std::array<std::vector<Placement>, kVoiceCount> output;
    int insertedTracks = 0;
    const auto rollback = [&] {
        for (int part = 0; part < kVoiceCount; ++part) {
            for (const auto& placement : output[part]) {
                if (part < insertedTracks)
                    arrangement->deletePlacementById(visibleCount + part, placement.placementId, nullptr, nullptr);
                repository->retireClip(placement.contentKey);
            }
        }
        processor.scheduleReclaimSweep();
        return TrackResult::Failed;
    };
    for (int part = 0; part < kVoiceCount; ++part)
        if (arrangement->getNumPlacements(visibleCount + part) != 0)
            return TrackResult::TrackLimit;

    const auto backing = backingTrack >= 0 && backingTrack < visibleCount && backingTrack != sourceTrack
        ? backingPlacements(processor, *arrangement, backingTrack)
        : std::vector<BackingPlacement>{};
    const auto tuningHz = TuningConfig::currentTuningHz();
    const auto count = arrangement->getNumPlacements(sourceTrack);
    for (int index = 0; index < count; ++index) {
        Placement lead;
        if (!arrangement->getPlacementByIndex(sourceTrack, index, lead))
            return rollback();
        const auto source = processor.getContentSnapshot(lead.contentKey);
        if (!source || !source->hasUsableOriginalF0())
            continue;
        const auto notes = melodyForPlacement(*source, lead);
        if (notes.empty())
            continue;

        const auto voices = makeVoices(*source, notes, lead, chordsForPlacement(backing, lead, tuningHz));
        if (std::any_of(voices.begin(), voices.end(), [](const auto& voice) {
                return voice.pitchCurve->getCorrectionSegments().empty();
            }))
            continue;

        for (int part = 0; part < kVoiceCount; ++part) {
            auto harmony = lead;
            harmony.placementId = 0;
            harmony.name = (part == 0 ? LOC(kHarmonyUpper) : LOC(kHarmonyLower)) + " - " + lead.name;
            harmony.contentKey = processor.createStandaloneClipFromSnapshot(voices[part]);
            if (!harmony.contentKey.isValid())
                return rollback();
            output[part].push_back(std::move(harmony));
        }
    }
    if (output.front().empty())
        return TrackResult::NoMelody;

    for (int part = 0; part < kVoiceCount; ++part) {
        if (!arrangement->insertPlacements(visibleCount + part, output[part]))
            return rollback();
        ++insertedTracks;
    }

    for (int part = 0; part < kVoiceCount; ++part) {
        const int target = visibleCount + part;
        arrangement->setTrackMuted(target, arrangement->isTrackMuted(sourceTrack));
        arrangement->setTrackSolo(target, arrangement->isTrackSolo(sourceTrack));
        arrangement->setTrackVolume(target, arrangement->getTrackVolume(sourceTrack) * 0.28);
        for (const auto& placement : output[part])
            processor.requestFullContentRender(placement.contentKey);
    }
    return TrackResult::Applied;
}

} // namespace OpenTune::Harmony
