#include "ReaperHostBridge.h"

#include <cstdint>

namespace OpenTune {

namespace {

#if JUCE_WINDOWS
#define OT_REAPER_PLUGIN_API __stdcall
#else
#define OT_REAPER_PLUGIN_API
#endif

// VST3 FUnknown and IReaperHostApplication slots from reaper_vst3_interfaces.h.
struct FUnknownAbi
{
    virtual std::int32_t OT_REAPER_PLUGIN_API queryInterface(const char* iid, void** object) = 0;
    virtual std::uint32_t OT_REAPER_PLUGIN_API addRef() = 0;
    virtual std::uint32_t OT_REAPER_PLUGIN_API release() = 0;
};

struct ReaperHostApplicationAbi : FUnknownAbi
{
    virtual void* OT_REAPER_PLUGIN_API getReaperApi(const char* functionName) = 0;
};
#undef OT_REAPER_PLUGIN_API

constexpr char kReaperHostApplicationIid[16] = {
#if JUCE_WINDOWS
    '\x36', '\x5E', '\x65', '\x79', '\xEE', '\x77', '\x67', '\x42',
#else
    '\x79', '\x65', '\x5E', '\x36', '\x77', '\xEE', '\x42', '\x67',
#endif
    '\xA5', '\x73', '\xFE', '\xF7', '\x49', '\x12', '\xC2', '\x7C'
};

} // namespace

void ReaperHostBridge::setIHostApplication(Steinberg::FUnknown* host)
{
#if JucePlugin_Enable_ARA
    backupProject_ = ProjectBackup::findReaperProject(host);
    if (onBackupProject)
        onBackupProject(backupProject_);
#endif
    getCursorPosition_ = nullptr;
    getPlayPosition_ = nullptr;
    getPlayState_ = nullptr;
    if (host == nullptr)
        return;

    void* found = nullptr;
    auto* unknown = reinterpret_cast<FUnknownAbi*>(host);
    if (unknown->queryInterface(kReaperHostApplicationIid, &found) != 0 || found == nullptr)
        return; // not REAPER

    auto* reaper = static_cast<ReaperHostApplicationAbi*>(found);
    // REAPER API functions are plain C functions that live as long as REAPER,
    // so the interface itself can be released right away.
    getCursorPosition_ = reinterpret_cast<double (*)()>(reaper->getReaperApi("GetCursorPosition"));
    getPlayPosition_ = reinterpret_cast<double (*)()>(reaper->getReaperApi("GetPlayPosition"));
    getPlayState_ = reinterpret_cast<int (*)()>(reaper->getReaperApi("GetPlayState"));
    reaper->release();
}

std::optional<ReaperHostBridge::Transport> ReaperHostBridge::getTransport() const
{
    if (getCursorPosition_ == nullptr || getPlayPosition_ == nullptr || getPlayState_ == nullptr)
        return std::nullopt;
    Transport transport;
    transport.playState = getPlayState_();
    transport.editCursor = getCursorPosition_();
    transport.playPosition = getPlayPosition_();
    return transport;
}

} // namespace OpenTune
