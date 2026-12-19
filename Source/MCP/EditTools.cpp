#include "EditTools.h"
#include "Content/ContentPatchGeometry.h"
#include "Utils/NoteDraftEdit.h"
#include "Utils/NoteResizeEdit.h"
#include "Utils/PitchUtils.h"
#include "Utils/ScissorsTopologyEdit.h"

#include <numeric>
#include <stdexcept>

namespace OpenTune::MCP {
namespace {

using juce::String;
using juce::var;
using Array = juce::Array<var>;
constexpr int maxOperations = 32;
constexpr double minResizeSeconds = 0.02;
constexpr double mergeToleranceSeconds = 0.02;
constexpr int newNote = -1;

var object(std::initializer_list<std::pair<const char*, var>> fields)
{
    auto value = std::make_unique<juce::DynamicObject>();
    for (const auto& field : fields)
        value->setProperty(field.first, field.second);
    return var(value.release());
}

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::invalid_argument(message);
}

double number(const var& input, const char* key, double min, double max)
{
    const auto value = input.getProperty(key, {});
    const double result = double(value);
    if (!(value.isDouble() || value.isInt() || value.isInt64())
        || !std::isfinite(result) || result < min || result > max)
        throw std::invalid_argument(String(key).toStdString() + " is outside its numeric range");
    return result;
}

double toTimeline(const Clip& clip, double sourceTime)
{
    return clip.projection.projectContentTimeToTimeline(clip.content->timeGrid->tauForward(sourceTime));
}

bool visible(const Clip& clip, const Note& note)
{
    return toTimeline(clip, note.startTime) < clip.projection.timelineEndSeconds()
        && toTimeline(clip, note.endTime) > clip.projection.timelineStartSeconds;
}

double sourceTime(const Clip& clip, const var& input, const char* key)
{
    const auto time = number(input, key, clip.projection.timelineStartSeconds, clip.projection.timelineEndSeconds());
    return clip.content->timeGrid->tauInverse(clip.projection.projectTimelineTimeToContent(time));
}

std::optional<double> editedBound(const Clip& clip, const var& input, const char* key, double original)
{
    if (!input.getDynamicObject()->hasProperty(key))
        return std::nullopt;
    const auto start = clip.projection.timelineStartSeconds;
    const auto end = clip.projection.timelineEndSeconds();
    const auto time = number(input, key, start, end);
    if (std::abs(time - std::clamp(toTimeline(clip, original), start, end)) <= 1.0e-9)
        return std::nullopt;
    return clip.content->timeGrid->tauInverse(clip.projection.projectTimelineTimeToContent(time));
}

bool sameBounds(const Note& a, const Note& b)
{
    return a.startTime == b.startTime && a.endTime == b.endTime;
}

std::vector<float> readEffectiveF0(const EditableContentSnapshot& before, const F0Timeline& timeline)
{
    std::vector<float> result(static_cast<std::size_t>(timeline.endFrameExclusive()));
    before.forEachEffectiveF0Span(0, timeline.endFrameExclusive(), [&](int frame, const float* data, int count, float gain) {
        for (int i = 0; data != nullptr && i < count; ++i)
            result[static_cast<std::size_t>(frame + i)] = data[i] * gain;
    });
    return result;
}

class EditPlan {
public:
    EditPlan(const Clip& clip, float defaultRetuneSpeed, bool shiftManualWithPitchMoves)
        : clip_(clip), working_(*clip.content), defaultRetuneSpeed_(defaultRetuneSpeed),
          shiftManualWithPitchMoves_(shiftManualWithPitchMoves), origins_(working_.notes.size()),
          touchedBefore_(working_.notes.size(), false), touchedAfter_(working_.notes.size(), false)
    {
        std::iota(origins_.begin(), origins_.end(), 0);
    }

    void apply(const var& input)
    {
        require(input.isObject(), "Each operation must be an object");
        const auto action = input.getProperty("op", {}).toString();
        const auto index = position(input, "noteIndex");
        const auto& note = working_.notes[index];
        require(note.isVoiced && visible(clip_, note), "The requested note is not a visible voiced note");

        if (action == "set_target_pitch") {
            ContentNoteValueEdit edit{ContentNoteValueEdit::Kind::TargetPitch, index};
            edit.targetMidi = number(input, "targetMidi", 0, 127);
            if (shiftManualWithPitchMoves_) {
                edit.kind = ContentNoteValueEdit::Kind::SetPitchOffset;
                edit.pitchOffset = edit.targetMidi - PitchUtils::freqToMidi(note.pitch);
            }
            setValue(edit, false);
        } else if (action == "set_correction_strength") {
            ContentNoteValueEdit edit{ContentNoteValueEdit::Kind::Parameters, index};
            edit.retuneSpeed = number(input, "retuneSpeed", 0, 1);
            setValue(edit, true);
        } else if (action == "set_note_bounds") {
            const bool hasStart = input.getDynamicObject()->hasProperty("startSeconds");
            const bool hasEnd = input.getDynamicObject()->hasProperty("endSeconds");
            require(hasStart || hasEnd, "A bounds edit needs startSeconds or endSeconds");
            const auto start = editedBound(clip_, input, "startSeconds", note.startTime);
            const auto end = editedBound(clip_, input, "endSeconds", note.endTime);
            if (!start && !end)
                return;
            const auto finalStart = start.value_or(note.startTime);
            const auto finalEnd = end.value_or(note.endTime);
            require(finalEnd >= finalStart + minResizeSeconds - 1.0e-9, "Resized notes must be at least 20 ms in source time");
            resize(index, start.has_value(), finalStart, end.has_value(), finalEnd);
        } else if (action == "split_note") {
            const auto time = sourceTime(clip_, input, "splitSeconds");
            require(time - note.startTime >= minResizeSeconds - 1.0e-9
                    && note.endTime - time >= minResizeSeconds - 1.0e-9,
                    "splitSeconds must leave at least 20 ms on both sides in source time");
            const auto timeline = F0Timeline::forCurve(*working_.pitchCurve);
            const auto split = planScissorsSplit({note}, time, readEffectiveF0(working_, timeline), timeline);
            require(split.cutCount == 1, "The note could not be split");
            mark(index);
            working_.notes[index] = split.afterNotes[0];
            working_.notes.insert(working_.notes.begin() + index + 1, split.afterNotes[1]);
            origins_[index] = newNote;
            origins_.insert(origins_.begin() + index + 1, newNote);
            touchedAfter_.insert(touchedAfter_.begin() + index + 1, true);
        } else if (action == "merge_notes") {
            const auto right = position(input, "nextNoteIndex");
            require(right == index + 1, "Merge needs adjacent notes in timeline order");
            const auto& next = working_.notes[right];
            require(next.isVoiced && visible(clip_, next) && next.startTime - note.endTime <= mergeToleranceSeconds,
                    "Merge needs visible voiced notes that touch (within 20 ms in source time)");
            const auto boundary = 0.5 * (note.endTime + next.startTime);
            const auto tolerance = std::abs(next.startTime - note.endTime) * 0.5 + 1.0e-6;
            const auto timeline = F0Timeline::forCurve(*working_.pitchCurve);
            const auto merged = planScissorsMerge({note, next}, boundary, tolerance,
                                                  readEffectiveF0(working_, timeline), timeline);
            require(merged.mergeCount == 1 && merged.afterNotes.size() == 1, "The notes could not be merged");
            mark(index);
            mark(right);
            working_.notes[index] = merged.afterNotes.front();
            working_.notes.erase(working_.notes.begin() + right);
            origins_[index] = newNote;
            origins_.erase(origins_.begin() + right);
            touchedAfter_.erase(touchedAfter_.begin() + right);
        } else {
            throw std::invalid_argument("Unknown note edit operation");
        }
    }

    var finish(Catalog& catalog, Clip& clip, const NoteEditCommit& commit)
    {
        const auto draft = planNoteDraftEdit(clip.content->notes, working_.notes);
        auto writes = mergeFrameRanges(std::move(writes_));
        const bool changed = !writes.empty() || !draft.changedNoteRanges.empty();
        Array before, after;
        std::vector<std::size_t> edited;
        if (changed) {
            for (std::size_t i = 0; i < touchedBefore_.size(); ++i)
                if (touchedBefore_[i])
                    before.add(describeNote(clip, i));
            std::vector<PitchCorrectionSegment> segments;
            for (const auto range : writes)
                for (auto segment : clipSegmentsToFrameRange(working_.pitchCurve->getCorrectionSegments(),
                                                             range.startFrame, range.endFrameExclusive))
                    segments.push_back(std::move(segment));
            auto committed = commit(clip.key, std::move(working_.notes), std::move(segments), writes,
                                    draft.changedNoteRanges, "AI (MCP): edit_notes");
            if (!committed)
                throw std::invalid_argument("OpenTune could not commit the note edit. Read get_notes and try again.");
            clip.content = std::move(committed);
            for (std::size_t i = 0; i < touchedAfter_.size() && i < clip.content->notes.size(); ++i)
                if (touchedAfter_[i]) {
                    after.add(describeNote(clip, i));
                    edited.push_back(i);
                }
        }
        return object({{"clipId", clip.id}, {"changed", changed}, {"before", before}, {"after", after},
                       {"editRevision", noteEditRevision(catalog, clip)}, {"check", checkEditedNotes(catalog, clip, edited)}});
    }

private:
    std::size_t position(const var& input, const char* field) const
    {
        const auto value = number(input, field, 0, static_cast<double>(touchedBefore_.size()));
        require(std::floor(value) == value && value < touchedBefore_.size(), "Invalid note index; read get_notes again");
        const auto it = std::find(origins_.begin(), origins_.end(), static_cast<int>(value));
        require(it != origins_.end(), "A note already split or merged cannot be reused in the same call");
        return static_cast<std::size_t>(it - origins_.begin());
    }

    void mark(std::size_t index)
    {
        if (origins_[index] != newNote)
            touchedBefore_[static_cast<std::size_t>(origins_[index])] = true;
        touchedAfter_[index] = true;
    }

    void correct(std::vector<Note> notes, const std::vector<F0FrameRange>& ranges, bool shiftManual)
    {
        if (const auto correction = ContentEditCommands::planNoteCorrectionInRanges(
                working_, notes, ranges, {}, defaultRetuneSpeed_, {}, false, nullptr, shiftManual)) {
            working_.pitchCurve = correction->curve;
            writes_.insert(writes_.end(), correction->writes.begin(), correction->writes.end());
        }
        working_.notes = std::move(notes);
    }

    void setValue(const ContentNoteValueEdit& edit, bool reapply)
    {
        auto plan = ContentEditCommands::planNoteValueEdit(working_.notes, {{edit}});
        if (!reapply && plan.changedPositions.empty())
            return;
        const auto ranges = ContentEditCommands::noteFrameRanges(*working_.pitchCurve, plan.notes, {edit.position});
        mark(edit.position);
        correct(std::move(plan.notes), ranges, shiftManualWithPitchMoves_);
    }

    void resize(std::size_t index, bool hasStart, double start, bool hasEnd, double end)
    {
        auto notes = working_.notes;
        const auto resizeEdge = [&](NoteResizeEdge edge, double time) {
            notes = planNoteResizeEdit(notes, static_cast<int>(index), edge, time, minResizeSeconds).afterNotes;
        };
        if (hasEnd && start > notes[index].endTime - minResizeSeconds) {
            resizeEdge(NoteResizeEdge::Right, end);
            if (hasStart)
                resizeEdge(NoteResizeEdge::Left, start);
        } else {
            if (hasStart)
                resizeEdge(NoteResizeEdge::Left, start);
            if (hasEnd)
                resizeEdge(NoteResizeEdge::Right, end);
        }
        for (std::size_t i = 0; i < notes.size(); ++i) {
            if (sameBounds(working_.notes[i], notes[i]))
                continue;
            require(visible(clip_, notes[i]), "Resizing may not move a note outside the clip");
            mark(i);
        }
        const auto ranges = changedNoteFrameRanges(working_.notes, notes, F0Timeline::forCurve(*working_.pitchCurve));
        correct(std::move(notes), ranges, false);
    }

    const Clip& clip_;
    EditableContentSnapshot working_;
    float defaultRetuneSpeed_;
    bool shiftManualWithPitchMoves_;
    std::vector<int> origins_;
    std::vector<bool> touchedBefore_, touchedAfter_;
    std::vector<F0FrameRange> writes_;
};

} // namespace

var noteEditTool()
{
    const auto type = [](const char* value) { return object({{"type", value}}); };
    const auto index = object({{"type", "integer"}, {"minimum", 0}});
    const auto operation = [&](const char* name, var properties, Array required) {
        auto* fields = properties.getDynamicObject();
        fields->setProperty("op", object({{"type", "string"}, {"enum", Array{name}}}));
        fields->setProperty("noteIndex", index);
        required.add("op");
        required.add("noteIndex");
        return object({{"type", "object"}, {"properties", properties}, {"required", required}});
    };
    const Array operations{
        operation("set_target_pitch", object({{"targetMidi", object({{"type", "number"}, {"minimum", 0}, {"maximum", 127}})}}),
                  {"targetMidi"}),
        operation("set_note_bounds", object({{"startSeconds", type("number")}, {"endSeconds", type("number")}}), {}),
        operation("split_note", object({{"splitSeconds", type("number")}}), {"splitSeconds"}),
        operation("merge_notes", object({{"nextNoteIndex", index}}), {"nextNoteIndex"}),
        operation("set_correction_strength", object({{"retuneSpeed", object({
                  {"type", "number"}, {"minimum", 0}, {"maximum", 1},
                  {"description", "0–1 correction strength (the UI's Retune Speed)."}})}}), {"retuneSpeed"})
    };
    return object({{"name", editNotesToolName},
                   {"description", "Edit one clip's notes with one undo step. Read get_notes for its editRevision and note indices first. Use editor timeline seconds."},
                   {"inputSchema", object({{"type", "object"}, {"properties", object({
                       {"clipId", type("string")}, {"editRevision", type("string")},
                       {"operations", object({{"type", "array"}, {"minItems", 1}, {"maxItems", maxOperations},
                                              {"items", object({{"oneOf", operations}})}})}})},
                       {"required", Array{"clipId", "editRevision", "operations"}}})},
                   {"annotations", object({{"readOnlyHint", false}, {"openWorldHint", false}})}});
}

var editNotes(Catalog catalog, const var& args, float defaultRetuneSpeed,
              bool shiftManualWithPitchMoves, const NoteEditCommit& commit)
{
    const auto id = args.getProperty("clipId", {});
    require(id.isString(), "clipId must be a string");
    auto it = std::find_if(catalog.clips.begin(), catalog.clips.end(), [&](const Clip& clip) {
        return clip.id == id.toString();
    });
    require(it != catalog.clips.end(), "Unknown or stale clipId; read list_tracks and get_notes again");
    auto& clip = *it;
    const auto revision = args.getProperty("editRevision", {});
    const auto current = noteEditRevision(catalog, clip);
    require(revision.isString() && current.isNotEmpty() && revision.toString() == current,
            "Stale or missing editRevision; read get_notes again");
    require(clip.projection.isValid() && clip.content->timeGrid && clip.content->hasUsableOriginalF0(),
            "Analyze the clip before editing its notes");
    const auto operations = args.getProperty("operations", {});
    const auto* list = operations.getArray();
    require(list && !list->isEmpty() && list->size() <= maxOperations, "operations must contain 1 to 32 edits");

    EditPlan plan(clip, defaultRetuneSpeed, shiftManualWithPitchMoves);
    for (const auto& operation : *list)
        plan.apply(operation);
    return plan.finish(catalog, clip, commit);
}

} // namespace OpenTune::MCP
