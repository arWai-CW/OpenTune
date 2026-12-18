#include "MCP/LocalServer.h"

#include <cmath>
#include <cstdio>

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

bool testTools(const Catalog& catalog)
{
    const auto list = callTool(catalog, "list_tracks", juce::JSON::parse("{}"));
    const auto inst = callTool(catalog, "get_inst", juce::JSON::parse(R"({"trackId":"inst"})"));
    const auto ref = callTool(catalog, "get_reference", juce::JSON::parse(R"({"clipId":"ref-clip","limit":1})"));
    const auto notes = callTool(catalog, "get_notes", juce::JSON::parse(R"({"clipId":"vocal-clip"})"));
    const auto args = juce::JSON::parse(R"({"clipId":"vocal-clip","startSeconds":4.1,"endSeconds":4.2,"frameHop":3,"limit":2})");
    const auto original = callTool(catalog, "get_original_f0", args);
    const auto corrected = callTool(catalog, "get_corrected_f0", args);
    return list["tracks"].size() == 3 && list["clips"].size() == 2
        && inst["tracks"][0]["name"] == "INST"
        && closeTo(ref["frames"][0][1], 440)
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
    const auto unknown = request(R"({"jsonrpc":"2.0","method":"tools/call","id":5,"params":{"name":"edit_notes"}})");
    const auto malformed = request("{");
    const auto notification = post(port, R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    const auto origin = post(port, "{}", "Origin: https://invalid.example\r\n");
    const auto badHost = post(port, "{}", {}, "invalid.example");
    return init["id"] == "first" && init["result"]["protocolVersion"] == "2025-06-18"
        && tools["result"]["tools"].size() == 7 && result["result"]["structuredContent"]["tracks"].size() == 3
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
    return true;
}
