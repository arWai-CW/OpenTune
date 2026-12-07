#pragma once

#include "Content/ContentKey.h"
#include "Utils/Note.h"

#include <map>
#include <memory>

namespace OpenTune {

class OpenTuneAudioProcessor;
class PitchCurveSnapshot;

namespace Harmony {

class StandaloneHarmonyHumanize {
public:
    explicit StandaloneHarmonyHumanize(OpenTuneAudioProcessor& processor) : processor_(processor) {}

    bool canApply(int track) const;
    bool canReset(int track) const;
    bool apply(int track, bool reset);
    void clear() { tracks_.clear(); }

private:
    struct Baseline {
        ContentKey key;
        double start;
        double lastStart;
        std::vector<Note> notes;
        std::shared_ptr<const PitchCurveSnapshot> curve;
        std::weak_ptr<const PitchCurveSnapshot> lastCurve;
        std::uint64_t lastNotesRevision;
    };

    OpenTuneAudioProcessor& processor_;
    std::map<std::uint64_t, std::map<std::uint64_t, Baseline>> tracks_;
};

} // namespace Harmony
} // namespace OpenTune
