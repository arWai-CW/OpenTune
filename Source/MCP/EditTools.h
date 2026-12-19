#pragma once

#include "TuningTools.h"
#include "Content/ContentEditCommands.h"
#include <functional>

namespace OpenTune::MCP {

inline constexpr auto editNotesToolName = "edit_notes";
using NoteEditCommit = std::function<ContentCommitSnapshot(
    ContentKey, std::vector<Note>, std::vector<PitchCorrectionSegment>,
    const std::vector<F0FrameRange>&, std::vector<NoteRangeSeconds>, const juce::String&)>;

juce::var noteEditTool();
juce::var editNotes(Catalog, const juce::var& args, float defaultRetuneSpeed,
                    bool shiftManualWithPitchMoves, const NoteEditCommit&);

} // namespace OpenTune::MCP
