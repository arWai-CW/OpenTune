#include "MCP/LocalServer.h"
#include "MCP/EditTools.h"
#include "ContentEditCommandsStub.h"
#include "Content/ContentPatchGeometry.h"
#include "Utils/PianoRollEditAction.h"

#include <juce_events/juce_events.h>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace OpenTune;
using namespace OpenTune::MCP;
using juce::String;
using juce::var;

float hz(double cents)
{
    return static_cast<float>(440 * std::exp2(cents / 1200));
}

bool closeTo(const var& value, double expected, double tolerance = 0.001)
{
    return value.isDouble() && std::abs(double(value) - expected) < tolerance;
}

Catalog session()
{
    auto vocal = std::make_shared<EditableContentSnapshot>();
    vocal->timeGrid = TimeGridSnapshot::makeIdentity(1);
    Note note;
    note.startTime = 0.1;
    note.endTime = 0.6;
    note.pitch = 440;
    vocal->notes = {note};
    std::vector<float> original(100), corrected(100);
    for (int i = 10; i < 60; ++i) {
        original[static_cast<size_t>(i)] = hz(i % 2 ? 40 : -40);
        corrected[static_cast<size_t>(i)] = hz(i < 16 ? -40 : i < 54 ? 50 : -50);
    }
    vocal->pitchCurve = std::make_shared<PitchCurveSnapshot>(
        std::move(original), std::vector<float>{},
        std::vector<PitchCorrectionSegment>{{0, 100, corrected}}, 160, 16000);
    auto reference = std::make_shared<EditableContentSnapshot>(*vocal);
    reference->notes.front().startTime = 0.04;
    reference->notes.front().endTime = 0.55;
    reference->pitchCurve = std::make_shared<PitchCurveSnapshot>(
        std::vector<float>(100, 440), std::vector<float>{}, std::vector<PitchCorrectionSegment>{}, 160, 16000);
    return {"ara", {{"vocal", "VOCAL"}, {"reference", "REF", true}, {"inst", "INST"}},
        {{"vocal-clip", "vocal", "V", {4, 1, 0, 1}, vocal, {}},
         {"ref-clip", "reference", "R", {4, 1, 0, 1}, reference, reference->pitchCurve}}};
}

bool testCheck(const Catalog& catalog)
{
    const auto details = callTool(catalog, "check", juce::JSON::parse(R"({"clipId":"vocal-clip"})"));
    const auto notes = details["notes"];
    if (!notes.isArray() || notes.size() != 1)
        return false;
    const auto note = notes[0];
    const auto ref = note["reference"];
    if (!closeTo(note["bodyDeviationCents"], 50) || !bool(note["offPitch"]) || !bool(note["overCorrected"])
        || !closeTo(note["originalVariationCents"], 40, 0.2) || !bool(note["oddOnset"])
        || !bool(note["oddTail"]) || !closeTo(ref["pitchDeltaCents"], 50)
        || !closeTo(ref["onsetDeltaMs"], 60) || !closeTo(ref["offsetDeltaMs"], 50)
        || !bool(ref["pitchMismatch"]) || !bool(ref["timingMismatch"]))
        return false;

    const auto relaxed = callTool(catalog, "check", juce::JSON::parse(
        R"({"clipId":"vocal-clip","offPitchCents":80,"edgeCents":120,"referenceCents":70,"referenceMs":80})"));
    const auto item = relaxed["notes"][0];
    return !bool(item["offPitch"]) && !bool(item["oddTail"]) && !bool(item["oddOnset"])
        && !bool(item["reference"]["pitchMismatch"]) && !bool(item["reference"]["timingMismatch"]);
}

bool testWindowedReferenceMatch(Catalog catalog)
{
    auto reference = std::make_shared<EditableContentSnapshot>(*catalog.clips[1].content);
    reference->notes.front().endTime = 0.4;
    auto later = reference->notes.front();
    later.startTime = 0.53;
    later.endTime = 0.63;
    reference->notes.push_back(later);
    catalog.clips[1].content = std::move(reference);
    const auto full = callTool(catalog, "check", juce::JSON::parse(
        R"({"clipId":"vocal-clip","referenceMatchMs":20})"));
    const auto windowed = callTool(catalog, "check", juce::JSON::parse(
        R"({"clipId":"vocal-clip","referenceMatchMs":20,"startSeconds":4.58,"endSeconds":4.59})"));
    return closeTo(full["notes"][0]["reference"]["onsetDeltaMs"], 60)
        && closeTo(windowed["notes"][0]["reference"]["onsetDeltaMs"], 60);
}

bool testTools(Catalog catalog)
{
    const auto list = callTool(catalog, "list_tracks", juce::JSON::parse("{}"));
    const auto inst = callTool(catalog, "get_inst", juce::JSON::parse(R"({"trackId":"inst"})"));
    const auto ref = callTool(catalog, "get_reference", juce::JSON::parse(R"({"clipId":"ref-clip","limit":1})"));
    const auto notes = callTool(catalog, "get_notes", juce::JSON::parse(R"({"clipId":"vocal-clip"})"));
    const auto args = juce::JSON::parse(R"({"clipId":"vocal-clip","startSeconds":4.1,"endSeconds":4.2,"frameHop":3,"limit":2})");
    const auto original = callTool(catalog, "get_original_f0", args);
    const auto corrected = callTool(catalog, "get_corrected_f0", args);
    catalog.clips[1].referenceCurve = std::make_shared<PitchCurveSnapshot>(
        std::vector<float>(100, 330), std::vector<float>{}, std::vector<PitchCorrectionSegment>{}, 160, 16000);
    const auto isolated = callTool(catalog, "get_reference", juce::JSON::parse(R"({"clipId":"ref-clip","limit":1})"));
    return list["tracks"].size() == 3 && list["clips"].size() == 2
        && inst["tracks"][0]["name"] == "INST"
        && closeTo(ref["frames"][0][1], 440)
        && ref["variant"] == "original" && isolated["variant"] == "isolated_lead"
        && closeTo(isolated["frames"][0][1], 330)
        && closeTo(notes["notes"][0]["startSeconds"], 4.1)
        && closeTo(notes["notes"][0]["targetHz"], 440)
        && closeTo(original["frames"][1][0], 4.13) && closeTo(original["frames"][0][1], hz(-40))
        && closeTo(corrected["frames"][1][1], hz(-40)) && closeTo(corrected["nextStartSeconds"], 4.16);
}

String post(int port, String body, const String& headers = {}, const String& host = {})
{
    juce::StreamingSocket client;
    if (!client.connect("127.0.0.1", port, 1000))
        return {};
    const auto bytes = ("POST /mcp HTTP/1.1\r\n"
        "Host: " + (host.isEmpty() ? "127.0.0.1:" + String(port) : host) +
        "\r\nContent-Type: application/json\r\n"
        "Accept: application/json, text/event-stream\r\n" + headers +
        "Content-Length: " + String(body.getNumBytesAsUTF8()) + "\r\n\r\n" + body).toStdString();
    if (client.write(bytes.data(), static_cast<int>(bytes.size())) != static_cast<int>(bytes.size()))
        return {};
    juce::MemoryOutputStream response;
    char buffer[4096];
    while (client.waitUntilReady(true, 1000) == 1) {
        const auto count = client.read(buffer, sizeof(buffer), false);
        if (count <= 0)
            break;
        response.write(buffer, static_cast<size_t>(count));
    }
    return response.toString();
}

int findAvailablePort()
{
    juce::StreamingSocket reservation;
    return reservation.createListener(0, "127.0.0.1") ? reservation.getBoundPort() : -1;
}

bool testOccupiedPort()
{
    juce::StreamingSocket reservation;
    if (!reservation.createListener(0, "127.0.0.1"))
        return false;
    const auto port = reservation.getBoundPort();
    LocalServer server({});
    return !server.start(0) && !server.start(port) && server.port() == -1;
}

bool testProtocol(const Catalog& catalog)
{
    std::atomic<int> calls{0};
    LocalServer server([&] { ++calls; return catalog; });
    const auto port = findAvailablePort();
    if (!server.start(port) || server.port() != port)
        return false;
    const auto request = [port](const String& body) {
        const auto response = post(port, body);
        return juce::JSON::parse(response.fromFirstOccurrenceOf("\r\n\r\n", false, false));
    };
    const auto init = request(R"({"jsonrpc":"2.0","method":"initialize","id":"first","params":{"protocolVersion":"2025-06-18"}})");
    const auto tools = request(R"({"jsonrpc":"2.0","method":"tools/list","id":2})");
    const auto result = request(R"({"jsonrpc":"2.0","method":"tools/call","id":3,"params":{"name":"list_tracks"}})");
    const auto invalid = request(R"({"jsonrpc":"2.0","method":"tools/call","id":4,"params":{"name":"get_original_f0","arguments":{"clipId":"vocal-clip","limit":1001}}})");
    const auto unknown = request(R"({"jsonrpc":"2.0","method":"tools/call","id":5,"params":{"name":"unknown_tool"}})");
    const auto malformed = request("{");
    const auto notification = post(port, R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    const auto origin = post(port, "{}", "Origin: https://invalid.example\r\n");
    const auto badHost = post(port, "{}", {}, "invalid.example");
    return init["id"] == "first" && init["result"]["protocolVersion"] == "2025-06-18"
        && tools["result"]["tools"].size() == 9 && result["result"]["structuredContent"]["tracks"].size() == 3
        && bool(invalid["result"]["isError"]) && int(unknown["error"]["code"]) == -32602
        && int(malformed["error"]["code"]) == -32700 && notification.startsWith("HTTP/1.1 202")
        && origin.startsWith("HTTP/1.1 403") && badHost.startsWith("HTTP/1.1 403") && calls == 2;
}

bool testProtocolBatch(const Catalog& catalog)
{
    LocalServer server([&] { return catalog; });
    if (!server.start(findAvailablePort()))
        return false;
    const auto request = [&server](const String& body) {
        return post(server.port(), body, "MCP-Protocol-Version: 2025-03-26\r\n");
    };
    const auto mixed = request(R"([
        {"jsonrpc":"2.0","method":"ping","id":11},
        {"jsonrpc":"2.0","method":"notifications/initialized"},
        12,
        {"jsonrpc":"2.0","method":"ping","id":"last"}
    ])");
    const auto empty = request("[]");
    const auto notifications = request(R"([
        {"jsonrpc":"2.0","method":"notifications/initialized"},
        {"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":11}}
    ])");
    const auto body = [](const String& response) {
        return response.fromFirstOccurrenceOf("\r\n\r\n", false, false);
    };
    const auto responses = juce::JSON::parse(body(mixed));
    const auto error = juce::JSON::parse(body(empty));
    return mixed.startsWith("HTTP/1.1 200") && responses.isArray() && responses.size() == 3
        && int(responses[0]["id"]) == 11 && responses[0]["result"].isObject()
        && int(responses[1]["error"]["code"]) == -32600 && responses[1]["id"].isVoid()
        && responses[2]["id"] == "last" && responses[2]["result"].isObject()
        && empty.startsWith("HTTP/1.1 200") && error.isObject() && int(error["error"]["code"]) == -32600
        && notifications.startsWith("HTTP/1.1 202") && body(notifications).isEmpty();
}
bool testEditAccess(const Catalog& catalog)
{
    bool allowed = false;
    int calls = 0;
    const EditAccess access{[&] { return allowed; }, [&](const String& name, const var&) -> std::optional<var> {
        ++calls;
        auto result = juce::JSON::parse(R"({"changed":true})");
        result.getDynamicObject()->setProperty("tool", name);
        return result;
    }};
    const auto provider = [&] { return std::optional<Catalog>{catalog}; };
    const auto list = [&] {
        return (*dispatch(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})", provider, access))["result"]["tools"];
    };
    const auto call = [&](const char* name) {
        return (*dispatch(String(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":")")
                          + name + R"("}})", provider, access))["result"];
    };
    const auto readCount = list().size();
    const auto denied = call("edit_notes");
    if (readCount != 9 || !bool(denied["isError"]) || !denied["content"][0]["text"].toString().contains("Allow edits")
        || !bool(call("edit_clip")["isError"]) || !bool(call("edit_history")["isError"])
        || !call("list_tracks")["structuredContent"].isObject() || calls != 0)
        return false;
    allowed = true;
    const auto tools = list();
    if (!(tools.size() == readCount + 3 && tools[readCount]["name"] == "edit_notes"
        && juce::JSON::toString(tools[readCount]).contains("Retune Speed")
        && bool(call("edit_notes")["structuredContent"]["changed"])
        && juce::JSON::toString(tools[readCount + 1]).contains("draw_pitch")
        && juce::JSON::toString(tools[readCount + 1]).contains("reset_note_edits")
        && !juce::JSON::toString(tools[readCount + 1]).contains("\"align\"")
        && call("edit_clip")["structuredContent"]["tool"] == "edit_clip"
        && call("edit_history")["structuredContent"]["tool"] == "edit_history" && calls == 3))
        return false;
    allowed = false;
    return list().size() == readCount && bool(call("edit_notes")["isError"]) && calls == 3;
}

bool testDrawPitch(Catalog catalog)
{
    auto& clip = catalog.clips.front();
    clip.projection = {4, 2, 0, 1};
    const auto args = juce::JSON::parse(R"({"op":"draw_pitch","startSeconds":4.1,"endSeconds":4.5,
        "points":[{"timeSeconds":4.1,"pitchHz":440},{"timeSeconds":4.3,"pitchHz":880},
                  {"timeSeconds":4.5,"pitchHz":440}]})");
    const auto scheme = AudioEditingScheme::Scheme::Mix;
    const auto ops = planCurveEdit(clip, args, scheme, {});
    if (ops.size() != 1 || ops.front().startFrame != 10 || ops.front().endFrameExclusive != 25
        || ops.front().source != PitchCorrectionSegment::Source::HandDraw
        || std::abs(ops.front().f0Data[5] - 880.0f) > 0.01f
        || std::abs(ops.front().f0Data[0] - 440.0f * std::sqrt(2.0f)) > 0.01f)
        return false;
    const auto bad = juce::JSON::parse(R"({"op":"draw_pitch","startSeconds":4.1,"endSeconds":4.5,
        "points":[{"timeSeconds":4.1,"pitchHz":440},{"timeSeconds":4.1,"pitchHz":880}]})");
    try {
        planCurveEdit(clip, bad, scheme, {});
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

class EditingContent final : public TestSupport::ContentEditCommandsStub {
public:
    ContentCommitSnapshot commitNotesAndSegmentsInRanges(
        ContentKey, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
        const std::vector<F0FrameRange>& writes, std::vector<NoteRangeSeconds> ranges) override
    {
        const auto intersects = [&](const Note& note) {
            return std::any_of(ranges.begin(), ranges.end(), [&](auto range) {
                return note.endTime > range.startSeconds && note.startTime < range.endSeconds;
            });
        };
        auto next = std::make_shared<EditableContentSnapshot>(*snapshot);
        next->notes.erase(std::remove_if(next->notes.begin(), next->notes.end(), intersects), next->notes.end());
        std::copy_if(notes.begin(), notes.end(), std::back_inserter(next->notes), intersects);
        std::sort(next->notes.begin(), next->notes.end(), [](const Note& a, const Note& b) {
            return a.startTime < b.startTime;
        });
        auto curve = PitchCurve::fromSnapshot(snapshot->pitchCurve);
        auto corrected = snapshot->pitchCurve->getCorrectionSegments();
        for (const auto range : writes)
            corrected = replaceSegmentsInFrameRange(corrected, segments, range.startFrame, range.endFrameExclusive);
        curve->replaceCorrectionSegments(std::move(corrected));
        next->pitchCurve = curve->getSnapshot();
        ++next->notesRevision;
        return snapshot = std::move(next);
    }

    ContentCommitSnapshot snapshot;
};

bool testEditNotes(Catalog catalog)
{
    juce::MessageManager::getInstance();
    auto content = std::make_shared<EditingContent>();
    auto& clip = catalog.clips.front();
    clip.key = {DomainKind::ARAAudioModification, 1};
    catalog.sessionId = "test-editor";
    content->snapshot = clip.content;
    UndoManager undo;
    int commits = 0;
    const NoteEditCommit commit = [&](ContentKey key, std::vector<Note> notes, std::vector<PitchCorrectionSegment> segments,
                                     const std::vector<F0FrameRange>& writes, std::vector<NoteRangeSeconds> ranges,
                                     const String& description) {
        const auto before = content->snapshot;
        const auto after = content->commitNotesAndSegmentsInRanges(key, std::move(notes), std::move(segments), writes, ranges);
        undo.addAction(std::make_unique<PianoRollEditAction>(content, key, description, before->notes, after->notes,
            before->pitchCurve->getCorrectionSegments(), after->pitchCurve->getCorrectionSegments(), writes, ranges, ranges));
        ++commits;
        return after;
    };
    const auto call = [&](const String& operations, const String& revision, const String& id = "vocal-clip") {
        const auto args = juce::JSON::parse(String(R"({"clipId":")") + id + R"(","editRevision":")"
                                           + revision + R"(","operations":)" + operations + "}");
        return editNotes(catalog, args, 0.5f, false, commit);
    };
    const auto revision = callTool(catalog, "get_notes", juce::JSON::parse(R"({"clipId":"vocal-clip"})"))["editRevision"].toString();
    const String pitch = R"([{"op":"set_target_pitch","noteIndex":0,"targetMidi":72}])";
    const auto rejects = [&](const String& operations, const String& token, const String& id = "vocal-clip") {
        try {
            call(operations, token, id);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };
    if (!rejects(pitch, revision, "gone") || !rejects(pitch, "")
        || !rejects(R"([{"op":"set_target_pitch","noteIndex":1,"targetMidi":72}])", revision)
        || !rejects(R"([{"op":"set_target_pitch","noteIndex":0,"targetMidi":128}])", revision)
        || !rejects(R"([{"op":"set_target_pitch","noteIndex":0,"targetMidi":72},
                       {"op":"set_correction_strength","noteIndex":0,"retuneSpeed":1.01}])", revision)
        || !rejects(R"([{"op":"split_note","noteIndex":0,"splitSeconds":4.11}])", revision)
        || !rejects(R"([{"op":"set_note_bounds","noteIndex":0,"endSeconds":5.1}])", revision))
        return false;
    clip.projection.timelineStartSeconds += 0.1;
    if (!rejects(pitch, revision) || commits != 0)
        return false;
    clip.projection.timelineStartSeconds = 4;

    const auto originalContent = clip.content;
    auto keyedContent = std::make_shared<EditableContentSnapshot>(*originalContent);
    keyedContent->detectedKey = {Key::D, Scale::Minor, 1.0f, Origin::Manual};
    clip.content = keyedContent;
    const auto staleResegment = juce::JSON::parse(String(R"({"clipId":"vocal-clip","op":"resegment_notes","editRevision":")")
        + revision + R"(","startSeconds":4.1,"endSeconds":4.6,"noteSplitCents":80})");
    bool rejectedKeyChange = false;
    try {
        checkedEditClip(catalog, staleResegment);
    } catch (const std::invalid_argument&) {
        rejectedKeyChange = true;
    }
    if (!rejectedKeyChange) {
        std::fputs("FAIL: MCP accepted a stale resegment after a manual key change\n", stderr);
        return false;
    }
    clip.content = originalContent;

    const auto response = call(R"([{"op":"set_target_pitch","noteIndex":0,"targetMidi":72},
        {"op":"set_correction_strength","noteIndex":0,"retuneSpeed":0.4},
        {"op":"set_note_parameters","noteIndex":0,"vibratoDepth":30,"pitchDriftScale":0.5},
        {"op":"set_note_bounds","noteIndex":0,"endSeconds":4.65}])", revision);
    if (!bool(response["changed"]) || response["before"].size() != 1 || response["after"].size() != 1
        || response["check"]["notes"].size() != 1 || response["editRevision"] == revision
        || commits != 1 || !undo.peekUndo() || undo.peekUndo()->getDescription() != "AI (MCP): edit_notes"
        || std::abs(content->snapshot->notes[0].retuneSpeed - 0.4) > 0.001
        || content->snapshot->notes[0].vibratoDepth != 30 || content->snapshot->notes[0].pitchDriftScale != 0.5
        || std::abs(content->snapshot->notes[0].endTime - 0.65) > 0.001)
        return false;
    clip.content = content->snapshot;
    if (!rejects(pitch, revision) || !undo.undo() || undo.canUndo()
        || content->snapshot->notes[0].pitch != 440 || content->snapshot->notes[0].endTime != 0.6
        || !undo.redo() || content->snapshot->notes[0].retuneSpeed < 0.39)
        return false;

    clip.content = content->snapshot;
    const auto split = call(R"([{"op":"split_note","noteIndex":0,"splitSeconds":4.4}])", noteEditRevision(catalog, clip));
    if (split["after"].size() != 2 || split["check"]["notes"].size() != 2)
        return false;
    clip.content = content->snapshot;
    const auto merge = call(R"([{"op":"merge_notes","noteIndex":0,"nextNoteIndex":1}])", noteEditRevision(catalog, clip));
    return merge["before"].size() == 2 && merge["after"].size() == 1 && commits == 3;
}
var editTestClip(Catalog catalog, const String& operations, bool hybrid, const NoteEditCommit& commit)
{
    auto& clip = catalog.clips.front();
    clip.key = {DomainKind::ARAAudioModification, 1};
    catalog.sessionId = "test-editor";
    const auto args = juce::JSON::parse(String(R"({"clipId":"vocal-clip","editRevision":")")
        + noteEditRevision(catalog, clip) + R"(","operations":)" + operations + "}");
    return editNotes(std::move(catalog), args, 0.5f, hybrid, commit);
}

bool testHybridTargetPitch(Catalog catalog)
{
    auto before = std::make_shared<EditableContentSnapshot>(*catalog.clips.front().content);
    before->notes[0].pitchOffset = 2;
    before->pitchCurve = std::make_shared<PitchCurveSnapshot>(
        std::vector<float>(100, 440), std::vector<float>{},
        std::vector<PitchCorrectionSegment>{{30, 40, std::vector<float>(10, 440),
                                             PitchCorrectionSegment::Source::LineAnchor}}, 160, 16000);
    catalog.clips.front().content = before;
    EditingContent content;
    content.snapshot = before;
    const auto result = editTestClip(catalog, R"([{"op":"set_target_pitch","noteIndex":0,"targetMidi":72}])",
        true, [&](ContentKey key, auto notes, auto segments, const auto& writes, auto ranges, const String&) {
            return content.commitNotesAndSegmentsInRanges(key, std::move(notes), std::move(segments), writes, std::move(ranges));
        });
    const auto& note = content.snapshot->notes[0];
    const auto& segments = content.snapshot->pitchCurve->getCorrectionSegments();
    return bool(result["changed"]) && note.pitch == 440 && std::abs(note.pitchOffset - 3) < 0.001
        && std::any_of(segments.begin(), segments.end(), [](const PitchCorrectionSegment& segment) {
            return segment.source == PitchCorrectionSegment::Source::LineAnchor && segment.startFrame == 30
                && segment.endFrame == 40 && std::abs(segment.f0Data.front() - hz(100)) < 0.01;
        });
}
bool testDisjointBounds(Catalog catalog)
{
    auto before = std::make_shared<EditableContentSnapshot>(*catalog.clips.front().content);
    before->notes[0].endTime = 0.2;
    before->pitchCurve = std::make_shared<PitchCurveSnapshot>(
        std::vector<float>(100, 440), std::vector<float>{}, std::vector<PitchCorrectionSegment>{}, 160, 16000);
    catalog.clips.front().content = before;
    EditingContent content;
    content.snapshot = before;
    bool writesGap = false;
    const auto result = editTestClip(catalog,
        R"([{"op":"set_note_bounds","noteIndex":0,"startSeconds":4.7,"endSeconds":4.8}])",
        false, [&](ContentKey key, auto notes, auto segments, const auto& writes, auto ranges, const String&) {
            writesGap = std::any_of(writes.begin(), writes.end(), [](F0FrameRange range) {
                return range.startFrame <= 45 && 45 < range.endFrameExclusive;
            });
            return content.commitNotesAndSegmentsInRanges(key, std::move(notes), std::move(segments), writes, std::move(ranges));
        });
    return bool(result["changed"]) && !writesGap && content.snapshot->notes.size() == 1
        && std::abs(content.snapshot->notes[0].startTime - 0.7) < 0.001
        && std::abs(content.snapshot->notes[0].endTime - 0.8) < 0.001;
}
bool testTrimmedBounds(Catalog catalog)
{
    auto& clip = catalog.clips.front();
    clip.projection = {4, 0.3, 0.2, 0.3};
    EditingContent content;
    content.snapshot = clip.content;
    int commits = 0;
    const NoteEditCommit commit = [&](ContentKey key, auto notes, auto segments, const auto& writes, auto ranges, const String&) {
        ++commits;
        return content.commitNotesAndSegmentsInRanges(key, std::move(notes), std::move(segments), writes, std::move(ranges));
    };
    const auto unchanged = editTestClip(catalog,
        R"([{"op":"set_note_bounds","noteIndex":0,"startSeconds":4,"endSeconds":4.3}])", false, commit);
    if (bool(unchanged["changed"]) || commits != 0)
        return false;
    const auto changed = editTestClip(catalog,
        R"([{"op":"set_note_bounds","noteIndex":0,"startSeconds":4,"endSeconds":4.25}])", false, commit);
    return bool(changed["changed"]) && commits == 1 && content.snapshot->notes.size() == 1
        && content.snapshot->notes[0].startTime == 0.1
        && std::abs(content.snapshot->notes[0].endTime - 0.45) < 0.001;
}
} // namespace

bool runMcpTests()
{
    const auto catalog = session();
    if (!testCheck(catalog)) {
        std::fputs("FAIL: MCP check cent and time deviations or thresholds\n", stderr);
        return false;
    }
    if (!testWindowedReferenceMatch(catalog)) {
        std::fputs("FAIL: MCP windowed analysis must keep the full note's reference match\n", stderr);
        return false;
    }
    if (!testTools(catalog)) {
        std::fputs("FAIL: MCP read tools, range or pagination\n", stderr);
        return false;
    }
    if (!testProtocol(catalog)) {
        std::fputs("FAIL: MCP localhost transport or JSON-RPC\n", stderr);
        return false;
    }
    if (!testProtocolBatch(catalog)) {
        std::fputs("FAIL: MCP JSON-RPC batch handling\n", stderr);
        return false;
    }
    if (!testOccupiedPort()) {
        std::fputs("FAIL: MCP must not fall back to another port\n", stderr);
        return false;
    }
    if (!testEditAccess(catalog)) {
        std::fputs("FAIL: MCP edit opt-in or tool schema\n", stderr);
        return false;
    }
    if (!testDrawPitch(catalog)) {
        std::fputs("FAIL: MCP freehand F0 projection, interpolation, UV filtering or validation\n", stderr);
        return false;
    }
    if (!testEditNotes(catalog)) {
        std::fputs("FAIL: MCP edit validation, response, or undo transaction\n", stderr);
        return false;
    }
    if (!testHybridTargetPitch(catalog)) {
        std::fputs("FAIL: MCP target pitch must shift hybrid manual curves by the pitch delta\n", stderr);
        return false;
    }
    if (!testDisjointBounds(catalog)) {
        std::fputs("FAIL: MCP bounds edit must not retune the gap between old and new bounds\n", stderr);
        return false;
    }
    if (!testTrimmedBounds(catalog)) {
        std::fputs("FAIL: MCP bounds edits must preserve unchanged trimmed edges\n", stderr);
        return false;
    }
    return true;
}
