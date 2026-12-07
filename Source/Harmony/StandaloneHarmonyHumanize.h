#pragma once

#include "Content/ContentKey.h"
#include "HarmonyHumanize.h"

#include <map>
#include <memory>

namespace OpenTune {

class OpenTuneAudioProcessor;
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
        std::vector<TrackedVibrato> vibrato;
    };

    OpenTuneAudioProcessor& processor_;
    std::map<std::uint64_t, std::map<std::uint64_t, Baseline>> tracks_;
};

} // namespace Harmony
} // namespace OpenTune
