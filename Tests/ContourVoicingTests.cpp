#include "Harmony/ContourVoicing.h"
#include "Harmony/EffectiveMelodyPitch.h"
#include "Utils/NoteGeneratorTypes.h"
#include "Utils/ScaleSnap.h"

#include <cstdlib>
#include <iostream>

using namespace OpenTune;
using namespace OpenTune::Harmony;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void testBackingChords()
{
    const Chord cMajor{0, false};
    const Chord fMinor{5, true};
    constexpr float tuningHz = 415.0f;
    const auto progress = detectBackingChords(2 * kChordSampleRate, 6 * kChordSampleRate, tuningHz,
        [](std::int64_t start, float* samples, float*, int count) {
            for (int i = 0; i < count; ++i) {
                const double time = double(start + i) / kChordSampleRate;
                const auto tone = [time](int midi) {
                    return 0.15 * std::sin(2.0 * 3.141592653589793 * PitchUtils::midiToFreq(midi, tuningHz) * time);
                };
                if (time >= 2.0 && time < 3.4)
                    samples[i] = tone(55) + tone(60) + tone(64); // Inverted C major
                else if (time >= 3.4 && time < 4.8)
                    samples[i] = tone(53) + tone(56) + tone(60);
                else if (time >= 5.0 && time < 5.3)
                    samples[i] = tone(55) + tone(60) + tone(64); // Too short to label
                else if (time >= 5.4)
                    samples[i] = tone(55) + tone(60); // No third
            }
        });
    require(progress.size() == 2, "Ignore silence, brief chords and ambiguous fifths");
    require(chordForSpan(progress, 2.3, 2.6) == cMajor, "Detect inverted C major at its timeline offset");
    require(chordForSpan(progress, 3.9, 4.2) == fMinor, "Detect F minor after the chord change");
    require(!chordForSpan(progress, 4.9, 5.0), "Do not extend a chord into a gap");
    require(!chordForSpan({{0.0, 1.0, cMajor}, {1.0, 2.0, fMinor}}, 0.5, 1.5),
            "A note evenly split across chords has no dominant backing chord");

    const auto scale = buildPitchClassMask(ScaleMode::Major, 0);
    const auto voices = voiceMelody({{0.0, 0.2, 62, cMajor}, {0.2, 0.4, 62, fMinor}}, scale);
    require(cMajor.contains(voices[0].lower) && cMajor.contains(voices[0].upper)
                && fMinor.contains(voices[1].lower) && fMinor.contains(voices[1].upper),
            "An unchanged passing-note lead should get backing tones from each chord, even outside its key");
    require(voices[0].lower < 62 && voices[0].upper > 62
                && voices[1].lower < 62 && voices[1].upper > 62,
            "Backing-aware parts should still surround the lead");
    const auto fallback = voiceMelody({{0.0, 0.2, 62}}, scale);
    const auto noChord = voiceMelody({{0.0, 0.2, 62, chordForSpan(progress, 0.0, 0.2)}}, scale);
    require(fallback[0].lower == noChord[0].lower && fallback[0].upper == noChord[0].upper,
            "No confident backing chord should preserve melody-only voicing");
}

void testBackingChordDuration()
{
    const auto detectBurst = [](double onset, double release, double nextOnset = 0.0,
                                double nextRelease = 0.0) {
        return detectBackingChords(0, 2 * kChordSampleRate, 440.0,
            [=](std::int64_t start, float* samples, float*, int count) {
                for (int i = 0; i < count; ++i) {
                    const double time = double(start + i) / kChordSampleRate;
                    if (!(time >= onset && time < release)
                        && !(time >= nextOnset && time < nextRelease))
                        continue;
                    for (const int midi : {60, 64, 67})
                        samples[i] += 0.15f * std::sin(2.0 * 3.141592653589793
                                                      * PitchUtils::midiToFreq(midi) * time);
                }
            });
    };
    require(detectBurst(0.075, 0.325).empty(),
            "A chord shorter than two hops must not gain duration from overlapping windows");
    const auto sustained = detectBurst(0.125, 0.875);
    require(chordForSpan(sustained, 0.2, 0.8) == Chord{0, false},
            "Retain the sustained portion of the chord");
    require(!chordForSpan(sustained, 0.025, 0.1) && !chordForSpan(sustained, 0.9, 0.975),
            "Silent backing on either side of a chord must not affect voicing");
    const auto staccato = detectBurst(0.075, 0.325, 0.525, 0.775);
    require(chordForSpan(staccato, 0.1, 0.3) == Chord{0, false}
                && chordForSpan(staccato, 0.55, 0.75) == Chord{0, false},
            "Repeated short hits of the same chord should qualify together");
    require(chordForSpan(staccato, 0.1, 0.75) == Chord{0, false},
            "A vocal note spanning both hits should count both sounding portions");
    require(!chordForSpan(staccato, 0.35, 0.5),
            "A vocal note entirely in the gap should still use melody-only voicing");
    require(detectBurst(0.075, 0.325, 0.925, 1.175).empty(),
            "Long silence must not connect short hits");
    require(detectBurst(0.075, 0.225, 0.425, 0.575).empty(),
            "Silence itself must not count toward the minimum chord duration");
}

void testPhaseInvertedBacking()
{
    const auto harmony = detectBackingChords(0, kChordSampleRate, 440.0,
        [](std::int64_t start, float* left, float* right, int count) {
            for (int i = 0; i < count; ++i) {
                const double time = double(start + i) / kChordSampleRate;
                for (const int midi : {62, 66, 69})
                    left[i] += 0.15f * std::sin(2.0 * 3.141592653589793 * PitchUtils::midiToFreq(midi) * time);
                right[i] = -left[i];
            }
        });
    require(chordForSpan(harmony, 0.2, 0.8) == Chord{2, false},
            "Equal and opposite stereo channels should still yield their chord");
}

void testHarmonyMotion()
{
    const auto scale = buildPitchClassMask(ScaleMode::Major, 0);
    const std::vector<MelodyNote> steps{
        {0.0, 0.2, 60, Chord{0, false}}, {0.2, 0.4, 62, Chord{4, false}},
        {0.4, 0.6, 62, Chord{7, false}}, {0.6, 0.8, 61, Chord{1, false}}};
    const auto voices = voiceMelody(steps, scale);
    require(voices.size() == steps.size(), "Expected harmony parts throughout the chord changes");
    for (std::size_t i = 1; i < voices.size(); ++i)
        require(std::abs(voices[i].lower - voices[i - 1].lower) <= 2
                    && std::abs(voices[i].upper - voices[i - 1].upper) <= 2,
                "A melodic step or repeat should not make either harmony jump a third or fifth");

    const auto wide = voiceMelody({{0.0, 0.2, 60}, {0.2, 0.4, 75}}, scale);
    require(std::abs(wide[1].lower - wide[0].lower) <= 7
                && std::abs(wide[1].upper - wide[0].upper) <= 7,
            "Harmony motion should stay within a fifth when the phrase permits it");

    const auto pentatonic = buildPitchClassMask(ScaleMode::PentatonicMajor, 0);
    require(OpenTune::Harmony::Detail::stepMotionExcess(69, 72, pentatonic) == 0
                && OpenTune::Harmony::Detail::stepMotionExcess(72, 69, pentatonic) == 0
                && OpenTune::Harmony::Detail::stepMotionExcess(64, 69, pentatonic) > 0,
            "Adjacent pentatonic degrees can span a minor third, but skipping a degree is a leap");
    const auto gapped = voiceMelody({{0.0, 0.2, 64}, {0.2, 0.4, 67}}, pentatonic);
    require(std::abs(gapped[1].upper - gapped[0].upper) <= 3
                && std::abs(gapped[1].lower - gapped[0].lower) <= 3,
            "E4 to G4 is a step in C major pentatonic and both harmony parts should hold or step");

    const auto chromatic = buildPitchClassMask(ScaleMode::Chromatic, 0);
    const auto wholeStep = voiceMelody({{0.0, 0.2, 60}, {0.2, 0.4, 62}}, chromatic);
    require(std::abs(wholeStep[1].upper - wholeStep[0].upper) <= 2
                && std::abs(wholeStep[1].lower - wholeStep[0].lower) <= 2,
            "C4 to D4 should keep both harmony parts stepwise in the chromatic scale");
}

void testTrimmedLeadChordContext()
{
    const auto sampleAt = [](double time) { return std::llround(time * kChordSampleRate); };
    const ChordAnalysisRange backing{sampleAt(0.0), sampleAt(1.2)};
    const auto read = [](std::int64_t start, float* samples, float*, int count) {
        for (int i = 0; i < count; ++i) {
            const double time = double(start + i) / kChordSampleRate;
            if (time < 0.075 || (time >= 0.325 && time < 0.525) || time >= 0.775)
                continue;
            for (const int midi : {60, 64, 67})
                samples[i] += 0.15f * std::sin(2.0 * 3.141592653589793 * PitchUtils::midiToFreq(midi) * time);
        }
    };
    for (const double edge : {0.09, 0.68}) {
        const auto range = backingChordAnalysisRange({sampleAt(edge), sampleAt(edge + 0.08)}, backing);
        const auto chords = detectBackingChords(range.first, range.end, 440.0, read);
        require(chordForSpan(chords, edge, edge + 0.08) == Chord{0, false},
                "A short trimmed vocal clip should get chord evidence from backing hits outside the clip");
        require(range.first == backing.first && range.end == backing.end,
                "The widened analysis range should stop at the available backing");
    }
}

} // namespace

int main()
{
    testBackingChords();
    testBackingChordDuration();
    testPhaseInvertedBacking();
    testHarmonyMotion();
    testTrimmedLeadChordContext();
    const auto scale = buildPitchClassMask(ScaleMode::Major, 0);
    const std::vector<MelodyNote> melody{
        {0.0, 0.25, 60}, {0.25, 0.5, 62}, {0.5, 0.75, 64}, {0.75, 1.0, 67},
        {1.0, 1.25, 64}, {1.25, 1.5, 61}, {1.5, 1.75, 60}};
    const auto voices = voiceMelody(melody, scale);
    require(voices.size() == melody.size(), "Expected one voicing per melody note");
    bool variedLower = false;
    bool variedUpper = false;
    const auto repeat = voiceMelody(melody, scale);
    for (std::size_t i = 0; i < voices.size(); ++i) {
        const auto v = voices[i];
        require(v.lower < melody[i].midi && v.upper > melody[i].midi, "Crossed lead vocal");
        require(scale[v.lower % 12] && scale[v.upper % 12], "Harmony left selected scale");
        require(v.lower == repeat[i].lower && v.upper == repeat[i].upper, "Not deterministic");
        variedLower |= melody[i].midi - v.lower != melody.front().midi - voices.front().lower;
        variedUpper |= v.upper - melody[i].midi != voices.front().upper - melody.front().midi;
    }
    require(variedLower && variedUpper, "Voices used a fixed transposition");
    require(voices[3].upper - voices[3].lower > voices[0].upper - voices[0].lower,
            "The voicing should open up at the melody peak");
    require(voices[0].upper - voices[0].lower <= 12
                && voices[3].upper - voices[3].lower > 12,
            "Use close voicing in the low register and open voicing at the peak");
    bool holdsCommonTone = false;
    for (std::size_t i = 1; i < voices.size(); ++i) {
        const std::array<int, 3> from{voices[i - 1].lower, melody[i - 1].midi, voices[i - 1].upper};
        const std::array<int, 3> to{voices[i].lower, melody[i].midi, voices[i].upper};
        holdsCommonTone |= from[0] == to[0] || from[2] == to[2];
        for (std::size_t a = 0; a < from.size(); ++a) {
            for (std::size_t b = a + 1; b < from.size(); ++b) {
                const auto interval = (to[b] - to[a]) % 12;
                const auto sameDirection = (to[a] - from[a]) * (to[b] - from[b]) > 0;
                require(!(sameDirection && (interval == 0 || interval == 7)
                              && interval == (from[b] - from[a]) % 12),
                        "Parallel fifth or octave between two parts");
            }
        }
    }
    require(holdsCommonTone, "A backing part should hold a common tone as the lead moves");
    const auto afterRest = voiceMelody({{0.0, 0.3, 67}, {1.0, 1.3, 60}}, scale);
    const auto alone = voiceMelody({{1.0, 1.3, 60}}, scale);
    require(afterRest.back().lower == alone.front().lower
                && afterRest.back().upper == alone.front().upper,
            "A rest should reset the phrase context");
    std::array<int, 3> pcs{alone.front().lower % 12, 0, alone.front().upper % 12};
    std::sort(pcs.begin(), pcs.end());
    require(pcs == std::array<int, 3>{0, 4, 7} || pcs == std::array<int, 3>{0, 4, 9}
                || pcs == std::array<int, 3>{0, 5, 9},
            "A held diatonic lead should prefer a complete major or minor triad");
    const std::array<bool, 12> singlePitchClass{true};
    const auto unavoidable = voiceMelody({{0.0, 0.3, 60}, {0.3, 0.6, 72}}, singlePitchClass);
    require(unavoidable.size() == 2 && unavoidable[0].lower == 48 && unavoidable[1].upper == 84,
            "If the available scale forces parallel octaves, still voice both notes");
    require(voiceMelody({}, scale).empty(), "Empty melody produced voices");
    const auto transposedScale = buildPitchClassMask(ScaleMode::Major, transposedPitchClass(0, 2.0));
    auto shiftedMelody = melody;
    for (auto& note : shiftedMelody)
        note.midi += 2;
    const auto shiftedVoices = voiceMelody(shiftedMelody, transposedScale);
    for (std::size_t i = 0; i < voices.size(); ++i)
        require(shiftedVoices[i].lower == voices[i].lower + 2
                && shiftedVoices[i].upper == voices[i].upper + 2,
                "A transposed lead and key should transpose both voices");
    require(transposedPitchClass(0, -1.6) == 10 && transposedPitchClass(11, 2.0) == 1,
            "Transposed scale roots should wrap in either direction");
    const F0Timeline timeline{1, 100.0, 6, 0.5};
    const auto rawHz = PitchUtils::midiToFreq(60);
    const std::array<float, 4> corrected{0.0f, PitchUtils::midiToFreq(72),
        PitchUtils::midiToFreq(72), PitchUtils::midiToFreq(85)};
    const auto correctedMidi = representativeMidi(timeline, 0.505, timeline.timeAtFrame(6), rawHz,
        [&](int first, int last, auto&& sink) {
            require(first == 1 && last == 6, "Pitch sampling escaped the clipped note span");
            sink(first, corrected.data(), 4, 1.0f);
            sink(first + 4, &rawHz, 1, 2.0f);
        });
    const auto correctedVoices = voiceMelody({{0.505, 0.56, correctedMidi}}, scale);
    require(correctedMidi == 72 && correctedVoices.front().upper > 72
                && correctedVoices.front().lower < 72,
            "Both parts should surround the corrected lead rather than the stored note target");
    require(representativeMidi(timeline, 0.51, 0.52, rawHz,
                [](int, int, auto&&) {}) == 60,
            "A span without voiced pitch should fall back to the note target");
    require(representativeMidi(timeline, timeline.timeAtFrame(5), timeline.timeAtFrame(6), rawHz,
                [&](int first, int, auto&& sink) { sink(first, &rawHz, 1, 2.0f); }) == 72,
            "Uncorrected F0 frames must include the clip transposition");
    std::cout << "ContourVoicingTests passed\n";
}
