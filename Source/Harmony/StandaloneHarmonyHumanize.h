#pragma once

#include "Content/ContentKey.h"
#include "HarmonyHumanize.h"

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
    void clear() { baselines_->clear(); }

private:
    struct Baseline {
        ContentKey key;
        double start;
        double lastStart;
        std::vector<TrackedVibrato> vibrato;
        std::shared_ptr<const PitchCurveSnapshot> curve;
        std::weak_ptr<const PitchCurveSnapshot> lastCurve;
    };
    using Baselines = std::map<std::uint64_t, Baseline>;
    class EditAction;

    OpenTuneAudioProcessor& processor_;
    std::shared_ptr<Baselines> baselines_ = std::make_shared<Baselines>();
};

} // namespace Harmony
} // namespace OpenTune
