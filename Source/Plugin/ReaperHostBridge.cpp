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

constexpr char kReaperHostApplicationIid[16] = {
#if JUCE_WINDOWS
    '\x36', '\x5E', '\x65', '\x79', '\xEE', '\x77', '\x67', '\x42',
#else
    '\x79', '\x65', '\x5E', '\x36', '\x77', '\xEE', '\x42', '\x67',
#endif
    '\xA5', '\x73', '\xFE', '\xF7', '\x49', '\x12', '\xC2', '\x7C'
};
constexpr std::uint32_t kProjectParent = 3;

} // namespace

struct ReaperHostBridge::HostApplication : FUnknownAbi
{
    virtual void* OT_REAPER_PLUGIN_API getReaperApi(const char* functionName) = 0;
    virtual void* OT_REAPER_PLUGIN_API getReaperParent(std::uint32_t type) = 0;
};
#undef OT_REAPER_PLUGIN_API

void ReaperHostBridge::ReleaseHostApplication::operator()(HostApplication* host) const noexcept
{
    host->release();
}

void ReaperHostBridge::setIHostApplication(Steinberg::FUnknown* host)
{
#if JucePlugin_Enable_ARA
    backupProject_ = ProjectBackup::findReaperProject(host);
    if (onBackupProject)
        onBackupProject(backupProject_);
#endif
    hostApplication_.reset();
    getCursorPosition_ = nullptr;
    getPlayPosition_ = nullptr;
    getPlayState_ = nullptr;
    if (host == nullptr)
        return;

    void* found = nullptr;
    auto* unknown = reinterpret_cast<FUnknownAbi*>(host);
    if (unknown->queryInterface(kReaperHostApplicationIid, &found) != 0 || found == nullptr)
        return; // not REAPER

    auto* reaper = static_cast<HostApplication*>(found);
    hostApplication_.reset(reaper);
    getCursorPosition_ = reinterpret_cast<double (*)(ReaProject*)>(reaper->getReaperApi("GetCursorPositionEx"));
    getPlayPosition_ = reinterpret_cast<double (*)(ReaProject*)>(reaper->getReaperApi("GetPlayPositionEx"));
    getPlayState_ = reinterpret_cast<int (*)(ReaProject*)>(reaper->getReaperApi("GetPlayStateEx"));
}

std::optional<ReaperHostBridge::Transport> ReaperHostBridge::getTransport() const
{
    if (!hostApplication_ || getCursorPosition_ == nullptr || getPlayPosition_ == nullptr || getPlayState_ == nullptr)
        return std::nullopt;
    // REAPER may not assign the owning project until after VST3 initialization.
    auto* project = static_cast<ReaProject*>(hostApplication_->getReaperParent(kProjectParent));
    if (project == nullptr)
        return std::nullopt;
    Transport transport;
    transport.playState = getPlayState_(project);
    transport.editCursor = getCursorPosition_(project);
    transport.playPosition = getPlayPosition_(project);
    return transport;
}

} // namespace OpenTune
