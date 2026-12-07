#include "Harmony/HarmonyHumanize.h"

#include <cmath>
#include <cstdlib>
#include <iostream>

using namespace OpenTune::Harmony;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

bool same(Vibrato a, Vibrato b)
{
    return a.depth == b.depth && a.rate == b.rate;
}

void testRerollAndReset()
{
    constexpr double baselineStart = 4.123456789;
    constexpr Vibrato baselineVibrato{4.25f, 7.3f};
    constexpr double duration = 0.9;
    constexpr auto clip = 16;
    double start = baselineStart;
    Vibrato vibrato = baselineVibrato;
    for (std::uint64_t seed = 1; seed <= 500; ++seed) {
        const std::optional<HumanizeRoll> roll{seed};
        const std::optional<HumanizeRoll> repeat{seed};
        const auto oldStart = start;
        const auto oldVibrato = vibrato;
        start = humanizedStart(baselineStart, roll, clip, baselineStart);
        vibrato = humanizedVibrato(baselineVibrato, roll, duration, clip, 0);
        require(start == humanizedStart(baselineStart, repeat, clip, baselineStart)
            && same(vibrato, humanizedVibrato(baselineVibrato, repeat, duration, clip, 0)),
            "The same seed must produce the same timing and vibrato");
        require(oldStart != start && !same(oldVibrato, vibrato),
            "A new roll should change both timing and vibrato");
        require(std::abs(start - baselineStart) >= 0.005 && std::abs(start - baselineStart) <= 0.022
            && vibrato.depth > baselineVibrato.depth && vibrato.depth <= baselineVibrato.depth + 14.0f,
            "Rerolls must stay bounded around the clean baseline, not the last result");
    }
    require(humanizedStart(baselineStart, std::nullopt, clip, baselineStart) == baselineStart
        && same(humanizedVibrato(baselineVibrato, std::nullopt, duration, clip, 0), baselineVibrato),
        "Reset must exactly restore the original start, depth, and rate");
}

void testVibratoCharacter()
{
    constexpr Vibrato plain{0.0f, 7.5f};
    constexpr Vibrato authored{22.0f, 10.0f};
    constexpr Vibrato strong{45.0f, 8.0f};
    for (std::uint64_t seed = 0; seed < 64; ++seed) {
        const std::optional<HumanizeRoll> roll{seed};
        const auto shortNote = humanizedVibrato(plain, roll, 0.20, 2, 0);
        const auto mediumNote = humanizedVibrato(plain, roll, 0.35, 2, 0);
        const auto heldNote = humanizedVibrato(plain, roll, 0.70, 2, 0);
        const auto nextNote = humanizedVibrato(plain, roll, 0.70, 2, 1);
        require(same(shortNote, plain) && mediumNote.depth > 0.0f && mediumNote.depth < heldNote.depth,
            "Do not add vibrato to brief notes; ramp in on longer notes");
        require(heldNote.depth >= 5.0f && heldNote.depth <= 14.0f
                && heldNote.rate >= 4.71f && heldNote.rate <= 6.49f,
            "A sustained note must use the expected depth in cents and rate in Hz");
        require(!same(heldNote, nextNote)
                && std::abs(heldNote.depth - nextNote.depth) <= 2.0f
                && std::abs(heldNote.rate - nextNote.rate) <= 0.361f,
            "Nearby notes should vary slightly without losing the singer's vibrato character");

        const auto adjusted = humanizedVibrato(authored, roll, 1.0, 2, 0);
        require(adjusted.depth >= authored.depth && adjusted.depth <= 24.0f
                && adjusted.rate > 9.5f && adjusted.rate <= authored.rate
                && same(humanizedVibrato(strong, roll, 1.0, 2, 0), strong),
            "Respect existing vibrato and don't amplify depth already above the added-vibrato ceiling");
    }
}

void testTimingAtProjectStart()
{
    for (const double earliestStart : {0.0, 0.002}) {
        for (std::uint64_t seed = 0; seed < 100; ++seed) {
            const std::optional<HumanizeRoll> roll{seed};
            const double first = humanizedStart(earliestStart, roll, 11, earliestStart);
            const double joined = humanizedStart(0.4, roll, 11, earliestStart);
            const double separate = humanizedStart(0.407, roll, 12, earliestStart);
            const double offset = first - earliestStart;
            const double otherOffset = separate - 0.407;
            require(first >= 0.0 && offset >= 0.005 && offset <= 0.022
                    && otherOffset >= 0.005 && otherOffset <= 0.022,
                "Every roll near the project origin should move both phrases 5 to 22 ms later");
            require(std::abs((joined - first) - (0.4 - earliestStart)) < 1e-12
                    && separate > joined && std::abs(otherOffset - offset) <= 0.006,
                "Project start rolls must keep joined clips together and separate phrases apart");
        }
    }
}

void testResetPreservesOtherNoteEdits()
{
    OpenTune::Note note;
    note.endTime = 1.0;
    note.vibratoDepth = 4.0f;
    TrackedVibrato tracked(note);
    require(tracked.apply(note, HumanizeRoll{12}, 1.0, 10, 0), "Expected an initial vibrato roll");
    note.eq.emplace().active = false;
    note.outputGainDb = -6.0f;
    note.pitchOffset = 0.4f;
    require(tracked.apply(note, HumanizeRoll{34}, 1.0, 10, 0)
        && tracked.apply(note, std::nullopt, 1.0, 10, 0), "Non-vibrato edits must not block reroll or reset");
    require(note.vibratoDepth == 4.0f && note.vibratoRate == 7.5f && note.eq && !note.eq->active
        && note.outputGainDb == -6.0f && note.pitchOffset == 0.4f, "Reset must only restore vibrato fields");

    require(tracked.apply(note, HumanizeRoll{12}, 1.0, 10, 0), "Expected another vibrato roll");
    auto resized = note;
    resized.endTime = 0.9;
    require(!tracked.apply(resized, std::nullopt, 0.9, 10, 0), "Do not reset a different note");
    note.vibratoDepth = 30.0f;
    require(!tracked.apply(note, std::nullopt, 1.0, 10, 0) && note.vibratoDepth == 30.0f,
        "Reset must not overwrite authored vibrato");
}

void testVibratoHistory()
{
    using OpenTune::Note;
    std::vector<Note> clean(2);
    clean[0].endTime = 1.0;
    clean[1].startTime = 1.0;
    clean[1].endTime = 2.0;
    auto rolled = clean;
    for (std::size_t i = 0; i < clean.size(); ++i) {
        TrackedVibrato tracked(clean[i]);
        require(tracked.apply(rolled[i], HumanizeRoll{12}, 1.0, 10, i), "Expected a vibrato roll");
    }
    auto live = rolled;
    live[0].outputGainDb = -6.0f;
    require(replayVibrato(live, rolled, clean) && live[0].vibratoDepth == clean[0].vibratoDepth
        && live[0].outputGainDb == -6.0f, "Undo must restore the prior vibrato without overwriting gain");
    require(replayVibrato(live, clean, rolled) && live[0].vibratoDepth == rolled[0].vibratoDepth
        && live[0].vibratoRate == rolled[0].vibratoRate, "Redo must restore the same roll");

    live[1].vibratoDepth = 40.0f;
    require(!replayVibrato(live, rolled, clean) && live[0].vibratoDepth == rolled[0].vibratoDepth,
        "Conflicting history must not partially change earlier notes");
}

} // namespace

int main()
{
    testRerollAndReset();
    testVibratoCharacter();
    testTimingAtProjectStart();
    testResetPreservesOtherNoteEdits();
    testVibratoHistory();
    std::cout << "HarmonyHumanizeTests passed\n";
}
