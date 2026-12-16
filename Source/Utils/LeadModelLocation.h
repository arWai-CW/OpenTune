#pragma once

#include <juce_core/juce_core.h>
#include "AppPreferences.h"
#include "ModelPathResolver.h"

namespace OpenTune::LeadModelLocation {

inline constexpr auto modelFileName = "UVR_MDXNET_KARA_2.onnx";

inline juce::File preferenceFile()
{
    return AppPreferences::getStorageDirectory().getChildFile("reference-lead-model.path");
}

// The file the user chose explicitly, or an empty File when none was chosen.
inline juce::File readChosenFile()
{
    const auto path = preferenceFile().loadFileAsString().trim();
    return juce::File::isAbsolutePath(path) ? juce::File(path) : juce::File{};
}

inline bool rememberChosenFile(const juce::File& file)
{
    const auto target = preferenceFile();
    if (file == juce::File{})
        return !target.exists() || target.deleteFile();
    return target.getParentDirectory().createDirectory().wasOk()
        && target.replaceWithText(file.getFullPathName());
}

inline juce::File modelsFolderFile()
{
    const juce::String directory(ModelPathResolver::getModelsDirectory());
    return juce::File::isAbsolutePath(directory) ? juce::File(directory).getChildFile(modelFileName) : juce::File{};
}

// A chosen file that still exists wins; otherwise the copy in the models folder is used.
inline juce::File resolve()
{
    const auto chosen = readChosenFile();
    if (chosen.existsAsFile())
        return chosen;
    if (const auto fallback = modelsFolderFile(); fallback.existsAsFile())
        return fallback;
    return chosen;
}

} // namespace OpenTune::LeadModelLocation
