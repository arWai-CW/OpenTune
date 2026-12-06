#include "StandaloneHarmony.h"
#include "ContourVoicing.h"
#include "EffectiveMelodyPitch.h"
#include "Content/ContentEditCommands.h"
#include "Content/StandaloneContentRepository.h"
#include "DSP/F0KeyDetector.h"
#include "PluginProcessor.h"
#include "StandaloneArrangement.h"
#include "Utils/LocalizationManager.h"
#include "Utils/PitchUtils.h"
#include "Utils/ScaleUiMapping.h"

namespace OpenTune::Harmony {
namespace {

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
    const EditableContentSnapshot& source, const std::vector<Note>& notes)
{
    const auto timeline = F0Timeline::forCurve(*source.pitchCurve);
    std::vector<MelodyNote> melody;
    melody.reserve(notes.size());
    for (const auto& note : notes) {
        const int midi = representativeMidi(timeline, note.startTime, note.endTime,
            note.getAdjustedPitch(), [&source](int first, int last, auto&& sink) {
                source.forEachEffectiveF0Span(first, last, sink);
            });
        melody.push_back({note.startTime, note.endTime, midi});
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
        voice.pitchCurve = curve->applyCorrectionToRanges(
            voice.notes, {{0, static_cast<int>(source.pitchCurve->size())}},
            static_cast<float>(source.pitchShiftSettings.getPitchRatio()),
            PitchControlConfig::kDefaultRetuneSpeedNormalized,
            PitchControlConfig::kDefaultVibratoDepth, PitchControlConfig::kDefaultVibratoRateHz);
    }
    return voices;
}

} // namespace

TrackResult generateTracks(OpenTuneAudioProcessor& processor, int sourceTrack, int visibleCount)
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

        const auto voices = makeVoices(*source, notes);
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
