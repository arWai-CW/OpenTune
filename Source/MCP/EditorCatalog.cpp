#include "EditorService.h"
#include "EditTools.h"
#include "PluginProcessor.h"
#include "Formant/EnvelopeWarp.h"
#include "Utils/NoteDraftEdit.h"
#include "Utils/ScaleUiMapping.h"
#include "Utils/TimeGridEdit.h"

#include <stdexcept>

#if JucePlugin_Build_Standalone
#include "StandaloneArrangement.h"
#else
#include "Plugin/Capture/CaptureSession.h"
#if JucePlugin_Enable_ARA
#include "ARA/OpenTuneDocumentController.h"
#include "Reference/ReferenceEditor.h"
#endif
#endif

namespace OpenTune::MCP {
namespace {

juce::String identifier(const char* prefix, uint64_t value)
{
    return prefix + juce::String(static_cast<juce::uint64>(value));
}

juce::var object(std::initializer_list<std::pair<const char*, juce::var>> fields)
{
    auto result = std::make_unique<juce::DynamicObject>();
    for (const auto& [key, value] : fields)
        result->setProperty(key, value);
    return juce::var(result.release());
}

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::invalid_argument(message);
}

int integer(const juce::var& args, const char* key, int min, int max)
{
    const auto value = editNumber(args, key, min, max);
    require(std::floor(value) == value, "Expected an integer");
    return static_cast<int>(value);
}

std::vector<int> noteIndices(const Clip& clip, const juce::var& args, bool optional = false)
{
    const auto check = [&](const juce::var& value) {
        const double index = double(value);
        require((value.isInt() || value.isInt64() || value.isDouble()) && std::isfinite(index)
                && std::floor(index) == index && index >= 0 && index < clip.content->notes.size(),
                "Invalid note index; read get_notes");
        const auto& note = clip.content->notes[static_cast<std::size_t>(index)];
        const auto& p = clip.projection;
        const auto& grid = *clip.content->timeGrid;
        require(grid.tauForward(note.startTime) < p.contentStartSeconds + p.contentDurationSeconds
                && grid.tauForward(note.endTime) > p.contentStartSeconds, "Note is outside the placed clip");
        return static_cast<int>(index);
    };
    if (args.hasProperty("noteIndex")) {
        require(!args.hasProperty("noteIndices"), "Choose either noteIndex or noteIndices");
        return {check(args["noteIndex"])};
    }
    if (optional && !args.hasProperty("noteIndices"))
        return {};
    const auto indices = args["noteIndices"];
    const auto* array = indices.getArray();
    require(array && array->size() >= 1 && array->size() <= 64, "Provide 1 to 64 note indices");
    std::vector<int> result;
    for (const auto& value : *array) {
        const auto index = check(value);
        require(std::find(result.begin(), result.end(), index) == result.end(), "Duplicate note index");
        result.push_back(index);
    }
    return result;
}

std::optional<EqSettings> readEq(const juce::var& args)
{
    require(args.hasProperty("eq"), "Provide eq (null removes it)");
    const auto value = args["eq"];
    if (value.isVoid())
        return std::nullopt;
    const auto filters = value["filters"];
    const auto* array = filters.getArray();
    require(value["active"].isBool() && array && array->size() >= 1 && array->size() <= kEqMaxFilters,
            "Provide EQ active and 1 to 10 filters");
    EqSettings result;
    result.active = bool(value["active"]);
    result.filters.clear();
    const juce::StringArray types{"lowCut", "lowShelf", "peak", "highShelf", "highCut"};
    for (const auto& filter : *array) {
        const auto type = types.indexOf(filter["type"].toString());
        require(type >= 0 && (!filter.hasProperty("bypassed") || filter["bypassed"].isBool()), "Invalid EQ filter");
        result.filters.push_back({static_cast<EqFilterType>(type),
            static_cast<float>(editNumber(filter, "frequencyHz", 20, 20000)),
            static_cast<float>(editNumber(filter, "gainDb", -12, 12)),
            static_cast<float>(editNumber(filter, "q", 0.25, 9)),
            integer(filter, "paletteSlot", 0, kEqMaxFilters - 1), bool(filter["bypassed"])});
    }
    require(result.isValid(), "Invalid EQ settings for the selected filter types");
    return result;
}

} // namespace

#if JucePlugin_Build_Standalone
Catalog standaloneCatalog(OpenTuneAudioProcessor& processor)
{
    Catalog catalog{"standalone", {}, {}};
    catalog.contentEpoch = processor.getContentTransientEpoch();
    if (const auto* arrangement = processor.getStandaloneArrangement())
        for (int track = 0; track < arrangement->getVisibleTrackCount(); ++track) {
            const auto trackId = identifier("track-", arrangement->getTrackIdentity(track));
            const auto trackName = arrangement->getTrackName(track);
            catalog.tracks.push_back({trackId, trackName.isNotEmpty() ? trackName : ("Track " + juce::String(track + 1))});
            const auto count = arrangement->getNumPlacements(track);
            for (int index = 0; index < count; ++index) {
                StandaloneArrangement::Placement placement;
                if (!arrangement->getPlacementByIndex(track, index, placement) || !placement.isValid())
                    continue;
                auto content = processor.getContentSnapshot(placement.contentKey);
                const auto start = content && content->timeGrid ? content->timeGrid->tauForward(placement.clipInSeconds)
                                                               : placement.clipInSeconds;
                catalog.clips.push_back({identifier("clip-", placement.placementId), trackId, placement.name,
                    {placement.timelineStartSeconds, placement.durationSeconds, start, placement.durationSeconds},
                    std::move(content), {}, placement.contentKey, placement.clipInSeconds});
            }
        }
    return catalog;
}
#else
std::optional<Catalog> pluginCatalog(OpenTuneAudioProcessor& processor,
                                    [[maybe_unused]] const PluginUI::ReferenceEditor* reference)
{
#if JucePlugin_Enable_ARA
    if (auto* controller = processor.getDocumentController()) {
        if (controller->getDocumentController()->isHostEditingDocument())
            return std::nullopt;
        Catalog catalog{"ara", {}, {}};
        catalog.contentEpoch = processor.getContentTransientEpoch();
        if (auto* document = controller->getDocument()) {
            int index = 0;
            for (auto* track : document->getRegionSequences()) {
                const auto trackId = identifier("track-", ++index);
                const bool selected = reference && reference->selectedPitchReferenceTrack() == track;
                catalog.tracks.push_back({trackId, juce::String::fromUTF8(track->getName()), selected});
                for (const auto& region : controller->getPlaybackRegionProjectionsFor(track->getPlaybackRegions())) {
                    auto projection = region.contentProjection;
                    if (!projection.isValid())
                        projection = {region.startInPlaybackTime, region.durationInPlaybackTime,
                                      0, region.durationInPlaybackTime};
                    if (!projection.isValid() || !region.playbackRegion)
                        continue;
                    auto content = controller->readContentSnapshot(region.contentKey);
                    auto curve = selected && content
                        ? reference->readMcpReferenceCurve(region.contentKey, *content, region.contentProjection)
                        : nullptr;
                    catalog.clips.push_back({identifier("region-", region.regionId), trackId,
                        juce::String::fromUTF8(region.playbackRegion->getName()), projection,
                        std::move(content), std::move(curve), region.contentKey});
                }
            }
        }
        return catalog;
    }
#endif
    Catalog catalog{"capture", {}, {}};
    catalog.contentEpoch = processor.getContentTransientEpoch();
    const juce::String trackId = "capture-track";
    catalog.tracks.push_back({trackId, "Capture"});
    if (const auto* session = processor.getCaptureSession())
        for (const auto& segment : session->listSegments())
            if (segment.durationSeconds > 0)
                catalog.clips.push_back({identifier("capture-", segment.contentKey.objectId), trackId, "Capture",
                    {segment.T_start, segment.durationSeconds, 0, segment.durationSeconds},
                    processor.getContentSnapshot(segment.contentKey), {}, segment.contentKey});
    return catalog;
}
#endif

juce::var applyEditorNoteEdits(OpenTuneAudioProcessor& processor, Catalog catalog, const juce::var& args,
                              float defaultRetuneSpeed, bool shiftManualWithPitchMoves)
{
    const auto* manager = juce::MessageManager::getInstanceWithoutCreating();
    const auto commands = processor.getContentCommands();
    if (!manager || !manager->isThisTheMessageThread() || !commands)
        throw std::invalid_argument("OpenTune cannot edit notes right now");
    UndoOriginScope origin(processor.getUndoManager(), UndoOrigin::Control);
    return editNotes(std::move(catalog), args, defaultRetuneSpeed, shiftManualWithPitchMoves,
        [&](ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
            const std::vector<F0FrameRange>& writes, std::vector<NoteRangeSeconds> ranges,
            const juce::String& description) -> ContentCommitSnapshot {
            auto result = commands->commitNotesAndSegmentsUndoableInRanges(
                key, std::move(notes), std::move(segments), writes, std::move(ranges), description);
            return result.undoAction ? std::move(result.snapshot) : nullptr;
        });
}

juce::var applyEditorClipEdit(OpenTuneAudioProcessor& processor, Catalog catalog, const juce::var& args,
                             const NoteGeneratorParams& params, AudioEditingScheme::Scheme scheme)
{
    const auto commands = processor.getContentCommands();
    require(commands != nullptr, "OpenTune cannot edit right now");
    auto& clip = checkedEditClip(catalog, args);
    const auto before = clip.content;
    const auto key = clip.key;
    const auto revision = before->notesRevision;
    UndoOriginScope origin(processor.getUndoManager(), UndoOrigin::Control);
    const auto op = args["op"].toString();
    const auto description = "AI (MCP): " + op;
    const auto timeline = F0Timeline::forCurve(*before->pitchCurve);
    const bool mix = AudioEditingScheme::followsManualSegmentsWithNotePitch(scheme);
    const auto frameRange = [&] {
        const auto start = editSourceTime(clip, args, "startSeconds");
        const auto end = editSourceTime(clip, args, "endSeconds");
        require(end > start, "endSeconds must be after startSeconds");
        return timeline.rangeForTimes(start, end);
    };
    ContentCommitSnapshot after = before;
    if (op == "draw_pitch" || op == "draw_line_anchors") {
        const auto ops = planCurveEdit(clip, args, scheme, params);
        if (!ops.empty()) {
            const auto result = processor.applyManualCorrection(key, ops, ops.front().startFrame,
                ops.back().endFrameExclusive - 1, description);
            after = result.status == ManualCorrectionEditStatus::Applied ? result.contentSnapshot : nullptr;
            if (after)
                processor.notifyContentEditCompleted(key);
        }
    } else if (op == "draw_note") {
        require(AudioEditingScheme::allowsTuneDrawingTools(scheme), "Draw note requires OpenTune or Mix mode");
        const auto start = editSourceTime(clip, args, "startSeconds");
        const auto end = editSourceTime(clip, args, "endSeconds");
        require(end - start >= 0.02 - 1e-9, "Drawn notes must be at least 20 ms in source time");
        const auto pitch = static_cast<float>(editNumber(args, "pitchHz", 20, 20000));
        const auto result = processor.drawNote(key, {start, end, pitch, params.retuneSpeed,
            params.vibratoDepth, params.vibratoRate, mix}, revision, description);
        after = result.status == DrawNoteCommitStatus::Applied || result.status == DrawNoteCommitStatus::NoChange
            ? result.contentSnapshot : nullptr;
    } else if (op == "erase") {
        const auto range = frameRange();
        if (!range.isEmpty()) {
            const auto indices = noteIndices(clip, args, true);
            for (const auto index : indices) {
                const auto& note = before->notes[static_cast<std::size_t>(index)];
                require(note.startTime < timeline.timeAtFrame(range.endFrameExclusive)
                        && note.endTime > timeline.timeAtFrame(range.startFrame),
                        "Eraser note indices must overlap the stroke");
            }
            const auto result = processor.editEraserStroke(key, range, indices, revision, description);
            after = result.status == EraserStrokeEditStatus::Applied ? result.contentSnapshot : nullptr;
            if (after)
                processor.notifyContentEditCompleted(key);
        }
    } else if (op == "delete_notes") {
        const auto result = processor.deleteSelectedPianoRollNotes(key, noteIndices(clip, args), revision,
            AudioEditingScheme::usesNotesPrimaryScheme(scheme), description);
        after = result.status == SelectedNoteDeleteStatus::Applied ? result.contentSnapshot : nullptr;
    } else if (op == "restore_notes") {
        const auto indices = noteIndices(clip, args);
        const auto plan = planSelectedNoteReset(*before, indices, revision);
        if (!plan.pitchRanges.empty() || plan.volumeEnvelope)
            after = processor.restoreSelectedPianoRollNotes(key, indices, revision);
    } else if (op == "reset_note_edits" || op == "reset_note_timing") {
        const auto indices = noteIndices(clip, args);
        std::vector<double> edges, retained;
        for (std::size_t i = 0; i < before->notes.size(); ++i) {
            const auto& note = before->notes[i];
            auto& out = std::find(indices.begin(), indices.end(), static_cast<int>(i)) != indices.end()
                ? edges : retained;
            out.push_back(note.startTime);
            out.push_back(note.endTime);
        }
        const auto grid = planNoteBoundaryReset(before->timeGrid, edges, retained);
        if (op == "reset_note_timing") {
            if (grid)
                after = processor.applyTimeGridEdit(key, before->timeGrid, grid, description)
                    ? processor.getContentSnapshot(key) : nullptr;
        } else {
            const auto field = args["field"].toString();
            const bool all = field == "all";
            require(all || field == "pitch" || field == "modulation" || field == "drift" || field == "transition",
                    "Unknown note reset field");
            auto notes = before->notes;
            const Note defaults;
            const std::vector<std::size_t> positions(indices.begin(), indices.end());
            for (const auto i : positions) {
                auto& note = notes[i];
                const auto prior = note;
                if ((all || field == "pitch") && note.originalPitch > 0 && note.pitch > 0)
                    note.pitchOffset = PitchUtils::freqToMidi(note.originalPitch) - PitchUtils::freqToMidi(note.pitch);
                if (all || field == "modulation")
                    note.retuneSpeed = defaults.retuneSpeed;
                if (all || field == "drift")
                    note.pitchDriftScale = defaults.pitchDriftScale;
                if (all || field == "transition")
                    note.outgoingTransitionSeconds = defaults.outgoingTransitionSeconds;
                if (note.pitchOffset != prior.pitchOffset || note.retuneSpeed != prior.retuneSpeed
                    || note.pitchDriftScale != prior.pitchDriftScale
                    || note.outgoingTransitionSeconds != prior.outgoingTransitionSeconds)
                    note.dirty = true;
            }
            const auto manual = all ? ContentEditCommands::noteFrameRanges(*before->pitchCurve, notes, positions)
                                    : std::vector<F0FrameRange>{};
            auto ranges = changedNoteFrameRanges(before->notes, notes, timeline);
            const auto transitions = PitchCurve::outgoingTransitionEditRanges(before->notes, notes, timeline, params.retuneSpeed);
            ranges.insert(ranges.end(), transitions.begin(), transitions.end());
            ranges.insert(ranges.end(), manual.begin(), manual.end());
            if (all && grid && planNoteDraftEdit(before->notes, notes).status == NoteDraftEditStatus::NoChange
                && manual.empty())
                after = processor.applyTimeGridEdit(key, before->timeGrid, grid, description)
                    ? processor.getContentSnapshot(key) : nullptr;
            else {
                const auto result = processor.commitNoteBasedCorrectionDraft(key, revision, notes, ranges, params,
                    description, false, all ? grid : nullptr, manual.empty() ? nullptr : &manual, mix);
                after = result.status == OpenTuneAudioProcessor::NoteDraftCommitStatus::NoChange ? before
                    : result.status == OpenTuneAudioProcessor::NoteDraftCommitStatus::Applied ? result.contentSnapshot : nullptr;
            }
        }
    } else if (op == "paste_notes") {
        std::vector<Note> notes;
        auto indices = noteIndices(clip, args);
        std::sort(indices.begin(), indices.end());
        for (const auto index : indices)
            notes.push_back(before->notes[static_cast<std::size_t>(index)]);
        const auto start = editSourceTime(clip, args, "startSeconds");
        require(start + notes.back().endTime - notes.front().startTime <= before->timeGrid->tauInverse(
                    clip.projection.contentStartSeconds + clip.projection.contentDurationSeconds) + 1e-9,
                "Pasted notes must fit inside the placed clip");
        const auto result = processor.pasteNotesAt(key, notes, start, revision, description);
        after = result.status == PasteNotesStatus::Applied ? result.contentSnapshot : nullptr;
    } else if (op == "set_note_gain" || op == "reset_note_gain") {
        const auto indices = noteIndices(clip, args);
        const auto result = op == "set_note_gain"
            ? processor.editVolumeEnvelopeRegions(key, indices, revision,
                static_cast<float>(editNumber(args, "deltaDb", -120, 120)), description)
            : processor.resetVolumeEnvelopeRegion(key, indices.front(), revision, description);
        after = result.status == VolumeEnvelopeRegionEditStatus::NoChange ? before
            : result.status == VolumeEnvelopeRegionEditStatus::Applied ? result.contentSnapshot : nullptr;
    } else if (op == "set_note_eq") {
        const auto result = processor.editSelectedNoteEq(key, noteIndices(clip, args), revision, readEq(args), description);
        after = result.status == SelectedNoteEqEditStatus::NoChange ? before
            : result.status == SelectedNoteEqEditStatus::Applied ? result.contentSnapshot : nullptr;
    } else if (op == "set_pitch_shift") {
        auto settings = before->pitchShiftSettings;
        require(args.hasProperty("semitones") || args.hasProperty("cents") || args.hasProperty("formantSemitones"),
                "Supply at least one pitch shift field");
        if (args.hasProperty("semitones"))
            settings.semitone = integer(args, "semitones", -24, 24);
        if (args.hasProperty("cents"))
            settings.cents = integer(args, "cents", -99, 99);
        if (args.hasProperty("formantSemitones"))
            settings.formantSemitones = integer(args, "formantSemitones", -Formant::kMaxSemitones, Formant::kMaxSemitones);
        if (settings.getTotalCents() != before->pitchShiftSettings.getTotalCents()
            || settings.formantSemitones != before->pitchShiftSettings.formantSemitones)
            after = commands->commitPitchShiftEdit(key, settings) ? processor.getContentSnapshot(key) : nullptr;
    } else if (op == "set_curve_parameter") {
        using Id = AudioEditingScheme::ParameterId;
        const auto parameter = args["parameter"].toString();
        const auto range = frameRange();
        Id id;
        double value;
        if (parameter == "retuneSpeed") {
            id = Id::RetuneSpeed;
            value = editNumber(args, "value", 0, 1);
        } else if (parameter == "vibratoDepth") {
            id = Id::VibratoDepth;
            value = editNumber(args, "value", 0, 100);
        } else if (parameter == "vibratoRateHz") {
            id = Id::VibratoRate;
            value = editNumber(args, "value", 3, 12);
        } else {
            throw std::invalid_argument("Unknown curve parameter");
        }
        const auto noteIndex = before->noteIndex ? *before->noteIndex : NoteIndex::build(before->notes);
        const auto result = ContentEditCommands::commitSegmentParameterEdit(commands.get(), key, before->pitchCurve,
            before->notes, noteIndex, {range}, id, static_cast<float>(value),
            static_cast<float>(before->pitchShiftSettings.getPitchRatio()), description);
        if (result.status == ContentFrameParameterBakeResult::Status::Committed)
            after = result.commit.snapshot;
        else if (result.status == ContentFrameParameterBakeResult::Status::CommitFailed)
            after = nullptr;
    } else if (op == "resegment_notes") {
        auto tuning = params;
        tuning.policy.transitionThresholdCents = static_cast<float>(editNumber(args, "noteSplitCents",
            PitchControlConfig::kMinNoteSplitCents, PitchControlConfig::kMaxNoteSplitCents));
        const auto range = frameRange();
        if (!range.isEmpty()) {
            const auto result = commands->commitAutoTuneRangesUndoable(
                key, {range}, tuning, makeScaleSnapConfig(before->detectedKey), description);
            after = result.status == ContentAutoTuneRangesCommitResult::Status::NothingGenerated ? before
                : result.status == ContentAutoTuneRangesCommitResult::Status::Committed ? result.commit.snapshot : nullptr;
        }
    } else if (op == "set_cleanup_gain") {
        const auto kind = args["kind"].toString();
        require(kind == "breath" || kind == "sibilant", "Unknown cleanup region kind");
        const auto target = kind == "breath" ? VocalCleanup::Kind::Breath : VocalCleanup::Kind::Sibilant;
        const auto gain = static_cast<float>(editNumber(args, "gainDb", -36, 0));
        auto regions = before->vocalCleanup;
        const auto index = args.hasProperty("regionIndex")
            ? integer(args, "regionIndex", 0, static_cast<int>(regions.size()) - 1) : -1;
        const auto& p = clip.projection;
        bool matched = false;
        for (std::size_t i = 0; i < regions.size(); ++i) {
            auto& region = regions[i];
            if ((index < 0 || i == static_cast<std::size_t>(index)) && region.kind == target
                && before->timeGrid->tauForward(region.begin) < p.contentStartSeconds + p.contentDurationSeconds
                && before->timeGrid->tauForward(region.end) > p.contentStartSeconds) {
                region.gainDb = gain;
                matched = true;
            }
        }
        require(matched, "No matching visible cleanup regions");
        if (regions != before->vocalCleanup)
            after = commands->commitVocalCleanup(key, std::move(regions)) ? processor.getContentSnapshot(key) : nullptr;
    } else if (op == "snap_notes") {
        const juce::StringArray scales{"chromatic", "major", "minor", "harmonicMinor", "dorian",
                                      "mixolydian", "pentatonicMajor", "pentatonicMinor"};
        const auto scale = scales.indexOf(args["scale"].toString());
        require(scale >= 0, "Unknown scale");
        const ScaleSnapConfig config{integer(args, "root", 0, 11), static_cast<ScaleMode>(scale)};
        const auto indices = noteIndices(clip, args);
        const auto plan = commands->planAutoSnap(*before, std::vector<std::size_t>(indices.begin(), indices.end()),
            config, params, false, mix);
        if (plan.status == ContentAutoSnapPlan::Status::Commit) {
            const auto& correction = plan.correction;
            const auto result = commands->commitNotesAndSegmentsUndoableInRanges(
                key, plan.notes, correction.segments, correction.writes, correction.noteRanges, description);
            after = result.undoAction ? result.snapshot : nullptr;
        }
    } else if (op == "insert_time_handle" || op == "move_time_handle" || op == "delete_time_handle"
               || op == "reset_timing" || op == "delete_all_time_handles"
               || op == "warp_note_boundary") {
        const auto& grid = before->timeGrid;
        const auto& p = clip.projection;
        const auto outputTime = [&] {
            return p.projectTimelineTimeToContent(
                editNumber(args, "timeSeconds", p.timelineStartSeconds, p.timelineEndSeconds()));
        };
        const auto moveHandle = [&](const std::shared_ptr<const TimeGridSnapshot>& working,
                                    std::uint64_t id, double target) {
            if (clip.trimSourceSeconds)
                return planTimeGridMoveFromTrim(working, id, *clip.trimSourceSeconds,
                    target - p.contentStartSeconds, before->pitchCurve.get());
            return planTimeGridMoves(working, {{id, target}}, before->pitchCurve.get());
        };
        std::shared_ptr<const TimeGridSnapshot> next;
        if (op == "insert_time_handle") {
            next = planTimeGridInsert(grid, outputTime()).snapshot;
            require(next != nullptr, "Cannot insert a manual handle there");
        } else if (op == "move_time_handle" || op == "delete_time_handle") {
            const auto id = args["handleId"];
            const auto& handles = grid->handles();
            const auto handle = std::find_if(handles.begin(), handles.end(), [&](const auto& candidate) {
                return id.isString() && id.toString() == juce::String(static_cast<juce::uint64>(candidate.id));
            });
            require(handle != handles.end() && !handle->isEndpoint()
                    && handle->output_seconds >= p.contentStartSeconds
                    && handle->output_seconds <= p.contentStartSeconds + p.contentDurationSeconds,
                    "Unknown or non-editable handle; read get_time_handles");
            next = op == "move_time_handle"
                ? moveHandle(grid, handle->id, outputTime())
                : planTimeGridDelete(grid, handle->id).snapshot;
        } else {
            const auto range = key.domainKind == DomainKind::ARAAudioModification
                ? std::optional<juce::Range<double>>{{p.contentStartSeconds, p.contentStartSeconds + p.contentDurationSeconds}}
                : std::nullopt;
            if (op == "reset_timing") {
                next = planTimeGridReset(grid, range);
            } else if (op == "delete_all_time_handles") {
                next = planTimeGridDeleteAll(grid, range);
            } else {
                const auto edge = args["edge"].toString();
                require(edge == "start" || edge == "end", "Expected start or end note edge");
                const auto& note = before->notes[static_cast<std::size_t>(noteIndices(clip, args).front())];
                const bool left = edge == "start";
                const auto source = left ? note.startTime : note.endTime;
                const auto current = grid->tauForward(source);
                require(current >= p.contentStartSeconds && current <= p.contentStartSeconds + p.contentDurationSeconds,
                        "Note edge is outside the placed clip");
                const auto target = outputTime();
                if (std::abs(target - current) > 1e-9) {
                    double leftPin = left ? 0.0 : note.startTime;
                    double rightPin = left ? note.endTime : grid->totalDurationSeconds();
                    for (const auto& neighbour : before->notes) {
                        if (left && neighbour.endTime <= source)
                            leftPin = std::max(leftPin, neighbour.startTime);
                        if (!left && neighbour.startTime >= source)
                            rightPin = std::min(rightPin, neighbour.endTime);
                    }
                    const auto plan = planNoteBoundaryDrag(grid, source, leftPin, rightPin);
                    require(plan.grid != nullptr, "Cannot create a handle for this note boundary");
                    next = moveHandle(plan.grid, plan.handleId, target);
                }
            }
        }
        if (next)
            after = processor.applyTimeGridEdit(key, grid, next, description) ? processor.getContentSnapshot(key) : nullptr;
    } else {
        throw std::invalid_argument("Unknown clip edit; automatic timing alignment is not exposed");
    }
    require(after != nullptr, "OpenTune could not commit the edit. Read get_notes before retrying.");
    if (after->timeGrid != before->timeGrid)
        for (auto& placement : catalog.clips)
            if (placement.key == key && placement.trimSourceSeconds)
                placement.projection.contentStartSeconds = after->timeGrid->tauForward(*placement.trimSourceSeconds);
    clip.content = after;
    return object({{"clipId", clip.id}, {"changed", after != before},
                   {"editRevision", noteEditRevision(catalog, clip)}});
}

juce::var editHistory(OpenTuneAudioProcessor& processor, const juce::String& sessionId,
                      const juce::var& args, const EditorHistoryReplay& replay)
{
    auto& history = processor.getUndoManager();
    const auto id = [&](const UndoAction* action) {
        return sessionId + ":" + juce::String(static_cast<juce::uint64>(history.entryIdOf(action)));
    };
    const auto describe = [&](const UndoAction* action) {
        return action ? object({{"id", id(action)}, {"description", action->getDescription()}}) : juce::var();
    };
    const auto op = args["op"].toString();
    bool changed = false;
    if (op != "list") {
        require(op == "undo" || op == "redo", "Expected list, undo or redo");
        const bool undo = op == "undo";
        auto* action = undo ? history.peekUndo() : history.peekRedo();
        require(action && args["expectedId"].isString() && args["expectedId"].toString() == id(action),
                "History has changed; call edit_history with op list before retrying");
        require(replay(undo, action), "OpenTune could not replay this history entry; call edit_history again");
        changed = true;
    }
    return object({{"changed", changed}, {"undo", describe(history.peekUndo())}, {"redo", describe(history.peekRedo())}});
}

} // namespace OpenTune::MCP
