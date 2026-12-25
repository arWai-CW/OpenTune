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
        } else if (action == "set_note_parameters" || action == "set_correction_strength") {
            ContentNoteValueEdit edit{ContentNoteValueEdit::Kind::Parameters, index};
            if (action == "set_correction_strength" || input.hasProperty("retuneSpeed"))
                edit.retuneSpeed = number(input, "retuneSpeed", 0, 1);
            if (input.hasProperty("vibratoDepth"))
                edit.vibratoDepth = number(input, "vibratoDepth", 0, 100);
            if (input.hasProperty("vibratoRateHz"))
                edit.vibratoRate = number(input, "vibratoRateHz", 3, 12);
            if (input.hasProperty("pitchDriftScale"))
                edit.pitchDriftScale = number(input, "pitchDriftScale", -100, 100);
            if (input.hasProperty("flexTuneCents"))
                edit.flexTuneCents = number(input, "flexTuneCents", 0, Note::kMaxFlexTuneCents);
            if (input.hasProperty("humanize"))
                edit.humanize = number(input, "humanize", 0, 1);
            require(edit.retuneSpeed || edit.vibratoDepth || edit.vibratoRate
                    || edit.pitchDriftScale || edit.flexTuneCents || edit.humanize,
                    "Provide at least one note parameter");
            setValue(edit, action == "set_correction_strength");
        } else if (action == "reset_drawn_pitch") {
            const auto ranges = ContentEditCommands::noteFrameRanges(*working_.pitchCurve, working_.notes, {index});
            const auto noteIndex = NoteIndex::build(working_.notes);
            if (const auto plan = ContentEditCommands::planNoteCorrectionInRanges(
                    working_, working_.notes, noteIndex, ranges, {}, defaultRetuneSpeed_, {}, false, &ranges)) {
                mark(index);
                working_.pitchCurve = plan->curve;
                writes_.insert(writes_.end(), plan->writes.begin(), plan->writes.end());
            }
        } else if (action == "set_pitch_transition") {
            require(input.hasProperty("durationSeconds"), "Provide durationSeconds (null resets it)");
            require(index + 1 < working_.notes.size() && visible(clip_, working_.notes[index + 1]),
                    "A pitch transition needs a following visible note");
            auto notes = working_.notes;
            notes[index].outgoingTransitionSeconds = input["durationSeconds"].isVoid()
                ? -1.0 : number(input, "durationSeconds", 0, PitchCurve::kMaxOutgoingTransitionSeconds);
            const auto ranges = PitchCurve::outgoingTransitionEditRanges(
                working_.notes, notes, F0Timeline::forCurve(*working_.pitchCurve), defaultRetuneSpeed_);
            if (ranges.empty())
                return;
            mark(index);
            correct(std::move(notes), ranges, false);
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
        const auto noteIndex = NoteIndex::build(notes);
        if (const auto correction = ContentEditCommands::planNoteCorrectionInRanges(
                working_, notes, noteIndex, ranges, {}, defaultRetuneSpeed_, {}, false, nullptr, shiftManual)) {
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
                  {"description", "0–1 correction strength (the UI's Retune Speed)."}})}}), {"retuneSpeed"}),
        operation("set_note_parameters", object({{"retuneSpeed", type("number")}, {"vibratoDepth", type("number")},
                  {"vibratoRateHz", type("number")}, {"pitchDriftScale", type("number")},
                  {"flexTuneCents", type("number")}, {"humanize", type("number")}}), {}),
        operation("reset_drawn_pitch", object({}), {}),
        operation("set_pitch_transition", object({{"durationSeconds", object({{"type", Array{"number", "null"}},
                  {"description", "0–0.5 seconds, or null to reset to the default."}})}}), {"durationSeconds"})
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

var clipEditTool()
{
    const auto type = [](const char* value) { return object({{"type", value}}); };
    const auto choices = [](Array values) { return object({{"type", "string"}, {"enum", values}}); };
    const auto edit = [&](Array names, var fields, Array required) {
        auto* props = fields.getDynamicObject();
        props->setProperty("op", choices(std::move(names)));
        props->setProperty("clipId", type("string"));
        props->setProperty("editRevision", type("string"));
        required.add("op");
        required.add("clipId");
        required.add("editRevision");
        return object({{"type", "object"}, {"properties", fields}, {"required", required},
                       {"additionalProperties", false}});
    };
    const auto timed = [&](var fields) {
        fields.getDynamicObject()->setProperty("startSeconds", type("number"));
        fields.getDynamicObject()->setProperty("endSeconds", type("number"));
        return fields;
    };
    const auto indices = object({{"type", "array"}, {"minItems", 1}, {"maxItems", 64}, {"uniqueItems", true},
        {"items", object({{"type", "integer"}, {"minimum", 0}})}});
    const auto points = [&](int maxPoints) { return object({{"type", "array"}, {"minItems", 2}, {"maxItems", maxPoints},
        {"items", object({{"type", "object"}, {"properties", object({
            {"timeSeconds", type("number")}, {"pitchHz", type("number")}})},
            {"required", Array{"timeSeconds", "pitchHz"}}})}}); };
    const auto eq = object({{"type", Array{"object", "null"}}, {"properties", object({
        {"active", type("boolean")}, {"filters", object({{"type", "array"}, {"minItems", 1}, {"maxItems", kEqMaxFilters},
            {"items", object({{"type", "object"}, {"properties", object({
                {"type", choices({"lowCut", "lowShelf", "peak", "highShelf", "highCut"})},
                {"frequencyHz", type("number")}, {"gainDb", type("number")}, {"q", type("number")},
                {"paletteSlot", type("integer")}, {"bypassed", type("boolean")}})},
                {"required", Array{"type", "frequencyHz", "gainDb", "q", "paletteSlot"}}})}})}})},
        {"required", Array{"active", "filters"}}});
    const Array operations{
        edit({"draw_pitch"}, timed(object({{"points", points(256)}})),
             {"startSeconds", "endSeconds", "points"}),
        edit({"draw_line_anchors"}, timed(object({{"points", points(2)}})),
             {"startSeconds", "endSeconds", "points"}),
        edit({"draw_note"}, timed(object({{"pitchHz", type("number")}})), {"startSeconds", "endSeconds", "pitchHz"}),
        edit({"erase"}, timed(object({{"noteIndices", indices}})), {"startSeconds", "endSeconds"}),
        edit({"delete_notes", "restore_notes"}, object({{"noteIndices", indices}}), {"noteIndices"}),
        edit({"reset_note_edits"}, object({{"noteIndices", indices},
             {"field", choices({"pitch", "modulation", "drift", "transition", "all"})}}), {"noteIndices", "field"}),
        edit({"paste_notes"}, object({{"noteIndices", indices}, {"startSeconds", type("number")}}),
             {"noteIndices", "startSeconds"}),
        edit({"set_note_gain"}, object({{"noteIndices", indices}, {"deltaDb", type("number")}}),
             {"noteIndices", "deltaDb"}),
        edit({"reset_note_gain"}, object({{"noteIndex", type("integer")}}), {"noteIndex"}),
        edit({"set_note_eq"}, object({{"noteIndices", indices}, {"eq", eq}}), {"noteIndices", "eq"}),
        edit({"set_pitch_shift"}, object({{"semitones", type("integer")}, {"cents", type("integer")},
             {"formantSemitones", type("integer")}}), {}),
        edit({"set_curve_parameter"}, timed(object({{"parameter", choices(
             {"retuneSpeed", "vibratoDepth", "vibratoRateHz"})},
             {"value", type("number")}})), {"startSeconds", "endSeconds", "parameter", "value"}),
        edit({"resegment_notes"}, timed(object({{"noteSplitCents", type("number")}})),
             {"startSeconds", "endSeconds", "noteSplitCents"}),
        edit({"set_cleanup_gain"}, object({{"kind", choices({"breath", "sibilant"})},
             {"regionIndex", type("integer")}, {"gainDb", type("number")}}), {"kind", "gainDb"}),
        edit({"snap_notes"}, object({{"noteIndices", indices}, {"root", type("integer")},
             {"scale", choices({"chromatic", "major", "minor", "harmonicMinor", "dorian", "mixolydian",
                                 "pentatonicMajor", "pentatonicMinor"})}}), {"noteIndices", "root", "scale"}),
        edit({"insert_time_handle"}, object({{"timeSeconds", type("number")}}), {"timeSeconds"}),
        edit({"move_time_handle"}, object({{"handleId", type("string")}, {"timeSeconds", type("number")}}),
             {"handleId", "timeSeconds"}),
        edit({"delete_time_handle"}, object({{"handleId", type("string")}}), {"handleId"}),
        edit({"warp_note_boundary"}, object({{"noteIndex", type("integer")}, {"edge", choices({"start", "end"})},
             {"timeSeconds", type("number")}}), {"noteIndex", "edge", "timeSeconds"}),
        edit({"reset_note_timing"}, object({{"noteIndices", indices}}), {"noteIndices"}),
        edit({"reset_timing", "delete_all_time_handles"}, object({}), {})
    };
    return object({{"name", editClipToolName},
        {"description", "Apply one manual editor operation to one clip with one undo step. Read get_notes for the current editRevision. All times are editor timeline seconds. Draw points are ordered and include both range endpoints. No automatic alignment."},
        {"inputSchema", object({{"type", "object"}, {"oneOf", operations}})},
        {"annotations", object({{"readOnlyHint", false}, {"openWorldHint", false}})}});
}

var historyTool()
{
    return object({{"name", historyToolName},
        {"description", "Inspect or replay shared editor history. For undo or redo, pass the matching ID from a fresh list call."},
        {"inputSchema", object({{"type", "object"}, {"properties", object({
            {"op", object({{"type", "string"}, {"enum", Array{"list", "undo", "redo"}}})},
            {"expectedId", object({{"type", "string"}})}})}, {"required", Array{"op"}}})},
        {"annotations", object({{"readOnlyHint", false}, {"openWorldHint", false}})}});
}

Clip& checkedEditClip(Catalog& catalog, const var& args)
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
            "Analyze the clip before editing it");
    return clip;
}

double editNumber(const var& args, const char* key, double min, double max)
{
    return number(args, key, min, max);
}

double editSourceTime(const Clip& clip, const var& args, const char* key)
{
    return sourceTime(clip, args, key);
}

std::vector<ManualCorrectionOp> planCurveEdit(const Clip& clip, const var& args,
    AudioEditingScheme::Scheme scheme, const NoteGeneratorParams& params)
{
    const double start = number(args, "startSeconds", clip.projection.timelineStartSeconds,
                                clip.projection.timelineEndSeconds());
    const double end = number(args, "endSeconds", start, clip.projection.timelineEndSeconds());
    require(end > start, "endSeconds must be after startSeconds");
    const auto pointData = args.getProperty("points", {});
    const auto* points = pointData.getArray();
    const bool line = args["op"].toString() == "draw_line_anchors";
    require(points && points->size() >= 2 && points->size() <= (line ? 2 : 256),
            "Supply 2 to 256 points for a freehand stroke, or exactly 2 for line anchors");
    std::vector<LineAnchor> anchors;
    anchors.reserve(static_cast<std::size_t>(points->size()));
    for (const auto& point : *points) {
        const auto time = number(point, "timeSeconds", start, end);
        const auto hz = static_cast<float>(number(point, "pitchHz", 20, 20000));
        require(anchors.empty() || time > anchors.back().time, "Points must be in strictly increasing time order");
        anchors.push_back({time, hz});
    }
    require(anchors.front().time == start && anchors.back().time == end,
            "The first and last points must match startSeconds and endSeconds");
    const auto& curve = *clip.content->pitchCurve;
    const auto timeline = F0Timeline::forCurve(curve);
    PitchCorrectionSegment::ParameterSnapshot parameters;
    parameters.retuneSpeed = params.retuneSpeed;
    parameters.vibratoDepth = params.vibratoDepth;
    parameters.vibratoRate = params.vibratoRate;
    const auto beginSource = sourceTime(clip, args, "startSeconds");
    const auto endSource = sourceTime(clip, args, "endSeconds");
    if (line) {
        require(AudioEditingScheme::allowsTuneDrawingTools(scheme), "Line anchors require OpenTune or Mix mode");
        return planLineAnchorOps(scheme, curve.getOriginalF0(), timeline,
            {beginSource, PitchUtils::snapToNearestSemitoneHz(anchors.front().freq)},
            {endSource, PitchUtils::snapToNearestSemitoneHz(anchors.back().freq)}, params.retuneSpeed, parameters);
    }
    const auto range = timeline.nonEmptyRangeForTimes(beginSource, endSource);
    auto right = anchors.begin() + 1;
    return planManualCorrectionOps(scheme, curve.getOriginalF0(), range, [&](int frame) {
        const auto time = std::clamp(toTimeline(clip, timeline.timeAtFrame(frame)), start, end);
        while (right + 1 != anchors.end() && right->time < time)
            ++right;
        const auto& left = *(right - 1);
        return interpolateLogF0(left.freq, right->freq, static_cast<float>((time - left.time) / (right->time - left.time)));
    }, PitchCorrectionSegment::Source::HandDraw, parameters);
}

var editNotes(Catalog catalog, const var& args, float defaultRetuneSpeed,
              bool shiftManualWithPitchMoves, const NoteEditCommit& commit)
{
    auto& clip = checkedEditClip(catalog, args);
    const auto operations = args.getProperty("operations", {});
    const auto* list = operations.getArray();
    require(list && !list->isEmpty() && list->size() <= maxOperations, "operations must contain 1 to 32 edits");

    EditPlan plan(clip, defaultRetuneSpeed, shiftManualWithPitchMoves);
    for (const auto& operation : *list)
        plan.apply(operation);
    return plan.finish(catalog, clip, commit);
}

} // namespace OpenTune::MCP
