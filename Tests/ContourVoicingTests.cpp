#include "Harmony/ContourVoicing.h"
#include "Harmony/EffectiveMelodyPitch.h"
#include "Utils/NoteGeneratorTypes.h"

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

} // namespace

int main()
{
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
