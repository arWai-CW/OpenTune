#pragma once

#include "Content/EditableContentSnapshot.h"
#include "Utils/ContentTimelineProjection.h"

namespace OpenTune::MCP {

struct Clip {
    juce::String id, trackId, name;
    ContentTimelineProjection projection;
    std::shared_ptr<const EditableContentSnapshot> content;
    std::shared_ptr<const PitchCurveSnapshot> referenceCurve;
};

struct Track {
    juce::String id, name;
    bool reference = false;
};

struct Catalog {
    juce::String mode;
    std::vector<Track> tracks;
    std::vector<Clip> clips;
};

juce::var listTools();
juce::var callTool(const Catalog&, const juce::String& name, const juce::var& arguments);

} // namespace OpenTune::MCP
