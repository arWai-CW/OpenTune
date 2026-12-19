#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <memory>
#include <optional>
#if JucePlugin_Enable_ARA
#include "../ProjectBackup/ReaperProject.h"
#endif

class ReaProject;

namespace OpenTune {

// REAPER gives VST3 plugins its own API (IReaperHostApplication). OpenTune uses it to know
// where the user is in the song: while the transport is stopped or paused REAPER does not
// report the position to the plugin, so keyboard paste, arrows and Shift+X would act at
// the place where playback last ran. In other hosts nothing is found and nothing changes.
class ReaperHostBridge final : public juce::VST3ClientExtensions
{
public:
    struct Transport
    {
        int playState = 0;          // GetPlayState: bit 1 playing, 2 paused, 4 recording
        double editCursor = 0.0;    // project seconds
        double playPosition = 0.0;  // project seconds, the audible position
        bool isRunning() const noexcept { return (playState & (1 | 4)) != 0; }
        bool isPaused() const noexcept { return !isRunning() && (playState & 2) != 0; }
    };

    void setIHostApplication(Steinberg::FUnknown* host) override;

    // Empty when the owning REAPER project or its transport API is unavailable.
    std::optional<Transport> getTransport() const;
#if JucePlugin_Enable_ARA
    ProjectBackup::ReaperProject backupProject() const noexcept { return backupProject_; }
    std::function<void(ProjectBackup::ReaperProject)> onBackupProject;
#endif

private:
#if JucePlugin_Enable_ARA
    ProjectBackup::ReaperProject backupProject_;
#endif
    struct HostApplication;
    struct ReleaseHostApplication { void operator()(HostApplication*) const noexcept; };
    std::unique_ptr<HostApplication, ReleaseHostApplication> hostApplication_;
    double (*getCursorPosition_)(ReaProject*) = nullptr;
    double (*getPlayPosition_)(ReaProject*) = nullptr;
    int (*getPlayState_)(ReaProject*) = nullptr;
};

} // namespace OpenTune
