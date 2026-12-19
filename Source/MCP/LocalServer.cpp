#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <winsock2.h>
#else
 #include <fcntl.h>
 #include <sys/socket.h>
#endif

#include "LocalServer.h"

#include <array>
#include <charconv>
#include <chrono>

namespace OpenTune::MCP {
namespace {

using Clock = std::chrono::steady_clock;
constexpr size_t maxHeaderBytes = 8192;
constexpr size_t maxBodyBytes = 32768;

bool setNonBlocking(juce::StreamingSocket& socket)
{
    const auto handle = socket.getRawSocketHandle();
   #if JUCE_WINDOWS
    u_long nonblocking = 1;
    return ::ioctlsocket(static_cast<SOCKET>(handle), FIONBIO, &nonblocking) == 0;
   #else
    const auto flags = ::fcntl(handle, F_GETFL);
    return flags >= 0 && ::fcntl(handle, F_SETFL, flags | O_NONBLOCK) == 0;
   #endif
}

int writeSocket(juce::StreamingSocket& socket, const char* data, int length)
{
   #if JUCE_WINDOWS
    return socket.write(data, length);
   #else
    return static_cast<int>(::send(socket.getRawSocketHandle(), data, static_cast<size_t>(length),
                                   MSG_DONTWAIT
    #if defined(MSG_NOSIGNAL)
                                   | MSG_NOSIGNAL
    #endif
                                   ));
   #endif
}

} // namespace

LocalServer::LocalServer(CatalogProvider provider, EditAccess edits)
    : juce::Thread("OpenTune MCP"), provider_(std::move(provider)), edits_(std::move(edits))
{}

LocalServer::~LocalServer()
{
    signalThreadShouldExit();
    waitForThreadToExit(-1);
}

bool LocalServer::start(int port)
{
    if (port < 1024 || port > 65535 || !listener_.createListener(port, "127.0.0.1"))
        return false;
    if (setNonBlocking(listener_) && startThread())
        return true;
    listener_.close();
    return false;
}

void LocalServer::run()
{
    while (!threadShouldExit()) {
        const auto ready = listener_.waitUntilReady(true, 50);
        if (ready < 0)
            break;
        if (ready == 1 && !threadShouldExit()) {
            std::unique_ptr<juce::StreamingSocket> socket(listener_.waitForNextConnection());
            if (socket)
                serve(*socket);
        }
    }
}

void LocalServer::serve(juce::StreamingSocket& socket)
{
    if (!setNonBlocking(socket))
        return;
   #if defined(SO_NOSIGPIPE)
    const int one = 1;
    if (::setsockopt(socket.getRawSocketHandle(), SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0)
        return;
   #endif

    const auto send = [&](const char* status, const juce::String& body = {}, const char* extra = "") {
        const auto utf8 = body.toStdString();
        const auto response = std::string("HTTP/1.1 ") + status
            + "\r\nConnection: close\r\nCache-Control: no-store\r\n" + extra
            + (utf8.empty() ? "" : "Content-Type: application/json\r\n")
            + "Content-Length: " + std::to_string(utf8.size()) + "\r\n\r\n" + utf8;
        auto sent = size_t{0};
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        while (sent < response.size() && !threadShouldExit() && Clock::now() < deadline) {
            const auto ready = socket.waitUntilReady(false, 50);
            if (ready < 0)
                return;
            if (ready == 1) {
                const auto count = writeSocket(socket, response.data() + sent,
                    static_cast<int>(std::min<size_t>(4096, response.size() - sent)));
                if (count <= 0)
                    return;
                sent += static_cast<size_t>(count);
            }
        }
    };

    std::array<char, 4096> buffer;
    std::string data;
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    const auto read = [&] {
        while (!threadShouldExit() && Clock::now() < deadline) {
            const auto ready = socket.waitUntilReady(true, 50);
            if (ready < 0)
                break;
            if (ready == 1) {
                const auto count = socket.read(buffer.data(), static_cast<int>(buffer.size()), false);
                if (count <= 0)
                    break;
                data.append(buffer.data(), static_cast<size_t>(count));
                return true;
            }
        }
        return false;
    };

    auto headerEnd = std::string::npos;
    while ((headerEnd = data.find("\r\n\r\n")) == std::string::npos) {
        if (data.size() > maxHeaderBytes)
            return send("431 Request Header Fields Too Large");
        if (!read())
            return;
    }
    if (headerEnd > maxHeaderBytes)
        return send("431 Request Header Fields Too Large");
    if (data.find('\0') < headerEnd)
        return send("400 Bad Request");
    const auto lines = juce::StringArray::fromLines(juce::String::fromUTF8(data.data(), static_cast<int>(headerEnd)));
    const auto requestLine = juce::StringArray::fromTokens(lines[0], " ", "");
    if (requestLine.size() != 3 || requestLine[2] != "HTTP/1.1")
        return send("400 Bad Request");

    juce::StringPairArray headers(false);
    for (int i = 1; i < lines.size(); ++i) {
        const auto colon = lines[i].indexOfChar(':');
        if (colon <= 0 || lines[i].substring(0, colon).containsAnyOf(" \t"))
            return send("400 Bad Request");
        const auto key = lines[i].substring(0, colon).toLowerCase();
        if (headers.containsKey(key))
            return send("400 Bad Request");
        headers.set(key, lines[i].substring(colon + 1).trim());
    }
    const auto expectedHost = "127.0.0.1:" + juce::String(port());
    if (headers["host"] != expectedHost || headers.containsKey("origin"))
        return send("403 Forbidden");
    if (requestLine[1] != "/mcp")
        return send("404 Not Found");
    if (requestLine[0] != "POST")
        return send("405 Method Not Allowed", {}, "Allow: POST\r\n");
    if (headers.containsKey("mcp-protocol-version") && !supportsProtocolVersion(headers["mcp-protocol-version"]))
        return send("400 Bad Request");
    if (headers.containsKey("transfer-encoding"))
        return send("400 Bad Request");
    if (headers["content-type"].upToFirstOccurrenceOf(";", false, false).trim().toLowerCase() != "application/json")
        return send("415 Unsupported Media Type");

    const auto length = headers["content-length"].toStdString();
    size_t contentLength = 0;
    const auto parsed = std::from_chars(length.data(), length.data() + length.size(), contentLength);
    if (parsed.ec == std::errc::result_out_of_range || contentLength > maxBodyBytes)
        return send("413 Content Too Large");
    if (parsed.ec != std::errc{} || parsed.ptr != length.data() + length.size())
        return send("400 Bad Request");
    const auto bodyStart = headerEnd + 4;
    while (data.size() < bodyStart + contentLength)
        if (!read())
            return;
    if (data.find('\0', bodyStart) < bodyStart + contentLength)
        return send("400 Bad Request");

    const auto body = juce::String::fromUTF8(data.data() + bodyStart, static_cast<int>(contentLength));
    if (const auto response = dispatch(body, provider_, edits_))
        send("200 OK", juce::JSON::toString(*response, true));
    else
        send("202 Accepted");
}

} // namespace OpenTune::MCP
