#pragma once

#include "TuningTools.h"
#include <functional>
#include <optional>

namespace OpenTune::MCP {

using CatalogProvider = std::function<std::optional<Catalog>()>;

bool supportsProtocolVersion(const juce::String&);
std::optional<juce::var> dispatch(const juce::String& json, const CatalogProvider&);

} // namespace OpenTune::MCP
