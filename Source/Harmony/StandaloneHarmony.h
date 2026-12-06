#pragma once

namespace OpenTune {

class OpenTuneAudioProcessor;

namespace Harmony {

inline constexpr int kVoiceCount = 2;
enum class TrackResult { Applied, TrackLimit, NoMelody, Failed };

TrackResult generateTracks(OpenTuneAudioProcessor& processor, int sourceTrack, int visibleCount,
                           int backingTrack);

} // namespace Harmony
} // namespace OpenTune
