#pragma once

#include <juce_core/juce_core.h>

namespace Steinberg { class FUnknown; }

namespace OpenTune::ProjectBackup {

struct ReaperProject
{
    using Enumerate = void* (*)(int index, char* path, int pathCapacity);

    void* project = nullptr;
    Enumerate enumerate = nullptr;

    juce::File file() const;
};

ReaperProject findReaperProject(Steinberg::FUnknown*) noexcept;

} // namespace OpenTune::ProjectBackup
