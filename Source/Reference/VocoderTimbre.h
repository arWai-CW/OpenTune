#pragma once

#include <vector>

namespace OpenTune {

void preserveVocoderTimbre(std::vector<float>& wet, const std::vector<float>& dry,
                           const std::vector<float>& f0, const std::vector<float>& voiced,
                           int sampleRate, int hopSize, int formantSemitones);

} // namespace OpenTune
