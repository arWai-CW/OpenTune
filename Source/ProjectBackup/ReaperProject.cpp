#include "ReaperProject.h"

#include <array>
#include <cstdint>

namespace OpenTune::ProjectBackup {
namespace {

#if JUCE_WINDOWS
 #define OT_REAPER_PLUGIN_API __stdcall
#else
 #define OT_REAPER_PLUGIN_API
#endif

// IReaperHostApplication and FUnknown slots from the REAPER and VST3 SDK interfaces.
struct ReaperHostAbi
{
    virtual std::int32_t OT_REAPER_PLUGIN_API queryInterface(const char*, void**) = 0;
    virtual std::uint32_t OT_REAPER_PLUGIN_API addRef() = 0;
    virtual std::uint32_t OT_REAPER_PLUGIN_API release() = 0;
    virtual void* OT_REAPER_PLUGIN_API getReaperApi(const char*) = 0;
    virtual void* OT_REAPER_PLUGIN_API getReaperParent(std::uint32_t) = 0;
};
#undef OT_REAPER_PLUGIN_API

constexpr char reaperHostId[] = {
#if JUCE_WINDOWS
    '\x36', '\x5E', '\x65', '\x79', '\xEE', '\x77', '\x67', '\x42',
#else
    '\x79', '\x65', '\x5E', '\x36', '\x77', '\xEE', '\x42', '\x67',
#endif
    '\xA5', '\x73', '\xFE', '\xF7', '\x49', '\x12', '\xC2', '\x7C'
};

} // namespace

ReaperProject findReaperProject(Steinberg::FUnknown* host) noexcept
{
    if (host == nullptr)
        return {};
    void* extension = nullptr;
    if (reinterpret_cast<ReaperHostAbi*>(host)->queryInterface(reaperHostId, &extension) != 0
        || extension == nullptr)
        return {};

    auto* reaper = static_cast<ReaperHostAbi*>(extension);
    const ReaperProject result{reaper->getReaperParent(3),
        reinterpret_cast<ReaperProject::Enumerate>(reaper->getReaperApi("EnumProjects"))};
    reaper->release();
    return result;
}

juce::File ReaperProject::file() const
{
    if (project == nullptr || enumerate == nullptr)
        return {};

    // Use the owning project tab, not the active tab or REAPER's recording path.
    std::array<char, 8192> path;
    for (int index = 0; ; ++index)
    {
        path.fill(0);
        const auto* tab = enumerate(index, path.data(), static_cast<int>(path.size()));
        if (tab == nullptr)
            return {};
        if (tab != project)
            continue;
        if (path[path.size() - 2] != '\0' || path.back() != '\0')
            return {};
        const auto filename = juce::String::fromUTF8(path.data());
        return juce::File::isAbsolutePath(filename) && juce::File(filename).hasFileExtension("rpp")
            ? juce::File(filename) : juce::File{};
    }
}

} // namespace OpenTune::ProjectBackup
