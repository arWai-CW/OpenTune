#pragma once

#include "TuningTools.h"
#include <functional>
#include <optional>

namespace OpenTune::MCP {

using CatalogProvider = std::function<std::optional<Catalog>()>;
struct EditAccess {
    std::function<bool()> allowed;
    std::function<std::optional<juce::var>(const juce::String&, const juce::var&)> run;
};

bool supportsProtocolVersion(const juce::String&);
std::optional<juce::var> dispatch(const juce::String& json, const CatalogProvider&, const EditAccess& = {});

} // namespace OpenTune::MCP
