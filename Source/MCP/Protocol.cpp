#include "Protocol.h"
#include "EditTools.h"

#include <stdexcept>

namespace OpenTune::MCP {
namespace {

using juce::String;
using juce::var;

constexpr auto currentVersion = "2025-11-25";

bool boundedJsonEnvelope(const String& json)
{
    int depth = 0;
    bool inString = false, escaped = false, finished = false;
    for (auto ch : json) {
        if (inString) {
            if (escaped)
                escaped = false;
            else if (ch == '\\')
                escaped = true;
            else if (ch == '"')
                inString = false;
        } else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        } else if (finished || (depth == 0 && ch != '{' && ch != '[')) {
            return false;
        } else if (ch == '{' || ch == '[') {
            if (++depth > 16)
                return false;
        } else if (ch == '}' || ch == ']') {
            finished = --depth == 0;
        } else if (ch == '"') {
            inString = true;
        }
    }
    return finished;
}

var object(std::initializer_list<std::pair<const char*, var>> fields)
{
    auto value = std::make_unique<juce::DynamicObject>();
    for (const auto& field : fields)
        value->setProperty(field.first, field.second);
    return var(value.release());
}

var error(const var& id, int code, const String& message)
{
    return object({{"jsonrpc", "2.0"}, {"id", id},
                   {"error", object({{"code", code}, {"message", message}})}});
}

var result(const var& id, const var& body)
{
    return object({{"jsonrpc", "2.0"}, {"id", id}, {"result", body}});
}

var toolResult(const var& data, bool failed = false)
{
    const auto text = failed ? data.toString() : juce::JSON::toString(data, true);
    const juce::Array<var> content{object({{"type", "text"}, {"text", text}})};
    return failed ? object({{"content", content}, {"isError", true}})
                  : object({{"content", content}, {"structuredContent", data}});
}

std::optional<var> dispatchRequest(const var& request, const CatalogProvider& provider, const EditAccess& edits)
{
    const auto* fields = request.getDynamicObject();
    const auto methodValue = request.getProperty("method", {});
    const auto version = request.getProperty("jsonrpc", {});
    const auto id = request.getProperty("id", {});
    if (!fields || !version.isString() || version.toString() != "2.0" || !methodValue.isString()
        || (fields->hasProperty("id") && !(id.isString() || id.isInt() || id.isInt64() || id.isDouble() || id.isVoid())))
        return error({}, -32600, "Invalid Request");
    if (!fields->hasProperty("id"))
        return std::nullopt;

    const auto method = methodValue.toString();
    const auto params = request.getProperty("params", object({}));
    if (!params.isObject())
        return error(id, -32602, "params must be an object");
    if (method == "initialize") {
        const auto requested = params.getProperty("protocolVersion", {});
        if (!requested.isString())
            return error(id, -32602, "protocolVersion is required");
        return result(id, object({
            {"protocolVersion", supportsProtocolVersion(requested.toString()) ? requested : var(currentVersion)},
            {"capabilities", object({{"tools", object({{"listChanged", false}})}})},
            {"serverInfo", object({{"name", "OpenTune"}, {"version", "1.0.0"}})},
            {"instructions", "Call list_tracks first. All musical times are on the editor timeline. Edit tools require explicit opt-in in OpenTune."}}));
    }
    if (method == "ping")
        return result(id, object({}));
    if (method == "tools/list") {
        auto tools = listTools();
        if (edits.allowed && edits.allowed() && edits.run) {
            auto* exposed = tools.getDynamicObject()->getProperty("tools").getArray();
            exposed->add(noteEditTool());
            exposed->add(clipEditTool());
            exposed->add(historyTool());
        }
        return result(id, tools);
    }
    if (method != "tools/call")
        return error(id, -32601, "Method not found");

    const auto name = params.getProperty("name", {});
    const auto arguments = params.getProperty("arguments", object({}));
    if (!name.isString() || !arguments.isObject())
        return error(id, -32602, "tools/call requires a name and optional arguments object");
    const bool isEdit = name == editNotesToolName || name == editClipToolName || name == historyToolName;
    if (isEdit && (!edits.allowed || !edits.allowed() || !edits.run))
        return result(id, toolResult("MCP edits are off. Enable Allow edits in OpenTune Preferences → MCP.", true));
    if (!(name == "list_tracks" || name == "get_notes" || name == "get_original_f0"
          || name == "get_corrected_f0" || name == "get_reference" || name == "get_inst"
          || name == "get_time_handles" || name == "get_cleanup_regions" || name == "check" || isEdit))
        return error(id, -32602, "Unknown tool");
    try {
        if (isEdit) {
            if (const auto changed = edits.run(name.toString(), arguments))
                return result(id, toolResult(*changed));
            return result(id, toolResult("The OpenTune editor is unavailable. Read get_notes before retrying.", true));
        }
        if (const auto catalog = provider())
            return result(id, toolResult(callTool(*catalog, name.toString(), arguments)));
        return result(id, toolResult("The OpenTune editor snapshot is unavailable. Try again.", true));
    } catch (const std::invalid_argument& e) {
        return result(id, toolResult(String(e.what()), true));
    } catch (...) {
        return error(id, -32603, "Internal error");
    }
}

} // namespace

bool supportsProtocolVersion(const String& version)
{
    return version == currentVersion || version == "2025-06-18" || version == "2025-03-26";
}

std::optional<var> dispatch(const String& json, const CatalogProvider& provider, const EditAccess& edits)
{
    var request;
    if (!boundedJsonEnvelope(json) || juce::JSON::parse(json, request).failed())
        return error({}, -32700, "Parse error");
    if (const auto* batch = request.getArray()) {
        if (batch->isEmpty())
            return error({}, -32600, "Invalid Request");
        juce::Array<var> responses;
        for (const auto& item : *batch)
            if (const auto response = dispatchRequest(item, provider, edits))
                responses.add(*response);
        if (responses.isEmpty())
            return std::nullopt;
        return var(std::move(responses));
    }
    return dispatchRequest(request, provider, edits);
}

} // namespace OpenTune::MCP
