#pragma once

#include "Content/EditableContentSnapshot.h"
#include "Content/ContentKey.h"
#include "Utils/ContentTimelineProjection.h"

namespace OpenTune::MCP {

struct Clip {
    juce::String id, trackId, name;
    ContentTimelineProjection projection;
    std::shared_ptr<const EditableContentSnapshot> content;
    std::shared_ptr<const PitchCurveSnapshot> referenceCurve;
    ContentKey key{};
    std::optional<double> trimSourceSeconds{};
};

struct Track {
    juce::String id, name;
    bool reference = false;
};

struct Catalog {
    juce::String mode;
    std::vector<Track> tracks;
    std::vector<Clip> clips;
    juce::String sessionId{};
    uint64_t contentEpoch = 0;
};

juce::String noteEditRevision(const Catalog&, const Clip&);
juce::var describeNote(const Clip&, std::size_t index);
juce::var checkEditedNotes(const Catalog&, const Clip&, const std::vector<std::size_t>& indices);
juce::var listTools();
juce::var callTool(const Catalog&, const juce::String& name, const juce::var& arguments);

} // namespace OpenTune::MCP
