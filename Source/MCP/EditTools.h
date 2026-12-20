#pragma once

#include "TuningTools.h"
#include "Content/ContentEditCommands.h"
#include "Utils/ManualCorrectionEdit.h"
#include <functional>

namespace OpenTune::MCP {

inline constexpr auto editNotesToolName = "edit_notes";
inline constexpr auto editClipToolName = "edit_clip";
inline constexpr auto historyToolName = "edit_history";
using NoteEditCommit = std::function<ContentCommitSnapshot(
    ContentKey, std::vector<Note>, std::vector<PitchCorrectionSegment>,
    const std::vector<F0FrameRange>&, std::vector<NoteRangeSeconds>, const juce::String&)>;

juce::var noteEditTool();
juce::var clipEditTool();
juce::var historyTool();
Clip& checkedEditClip(Catalog&, const juce::var&);
double editNumber(const juce::var&, const char*, double min, double max);
double editSourceTime(const Clip&, const juce::var&, const char*);
std::vector<ManualCorrectionOp> planCurveEdit(const Clip&, const juce::var&,
    AudioEditingScheme::Scheme, const NoteGeneratorParams&);
juce::var editNotes(Catalog, const juce::var& args, float defaultRetuneSpeed,
                    bool shiftManualWithPitchMoves, const NoteEditCommit&);

} // namespace OpenTune::MCP
