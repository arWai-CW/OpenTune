#pragma once

#include "../Utils/PitchShiftSettings.h"

namespace OpenTune::Formant {

inline bool allowsLightChunk(bool lightPitchEnabled, const PitchShiftSettings& shift,
                             const PitchCurveSnapshot& curve, int startFrame,
                             int endFrameExclusive, bool intersectsManualCorrection)
{
    return lightPitchEnabled && shift.isIdentity() && !intersectsManualCorrection
        && !curve.rangeNeedsVocoder(startFrame, endFrameExclusive);
}

} // namespace OpenTune::Formant
