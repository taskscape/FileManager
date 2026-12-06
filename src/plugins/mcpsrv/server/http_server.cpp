// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP-over-HTTP endpoint implementation (mcp-spec.md C.3.1/C.3.2/C.6.2). See
// http_server.h for the design and the request/response (non-SSE) scope. SDK-free
// so the same source compiles into mcpsrv.spl and into the T4 probe.
//
//****************************************************************************

#include "server/http_server.h"

#include <cctype>
#include <vector>

#include "engine/jsonrpc.h" // JsonParse, MakeErrorFrame, error codes

namespace mcp
{

namespace
{

char ToLowerAscii(char c)
{
    // Read through unsigned char so the classification does not depend on char
    // signedness (the plug-in builds with /J); only ASCII letters are folded.
    unsigned char u = static_cast<unsigned char>(c);
    if (u >= 'A' && u <= 'Z')
        u = static_cast<unsigned char>(u - 'A' + 'a');
    return static_cast<char>(u);
}

// Compare two strings without a data-dependent early exit, so a timing side
// channel cannot reveal how many leading bytes of the token matched (mcp-spec.md
// C.6.2). The length difference is mixed into the accumulator, and the loop runs
// over the longer input, so a mismatched length also fails without leaking which
// was shorter.
bool ConstantTimeEquals(const std::string& a, const std::string& b)
{
    const size_t n = (a.size() > b.size()) ? a.size() : b.size();
    unsigned diff = static_cast<unsigned>(a.size() ^ b.size());
    for (size_t i = 0; i < n; ++i)
    {
        const unsigned char ca = (i < a.size()) ? static_cast<unsigned char>(a[i]) : 0u;
        const unsigned char cb = (i < b.size()) ? static_cast<unsigned char>(b[i]) : 0u;
        diff |= static_cast<unsigned>(ca ^ cb);
    }
    return diff == 0u;
}

std::string TrimAsciiSpace(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r'))
        --e;
    return s.substr(b, e - b);
}

// Extract the token from an "Authorization: Bearer <token>" value. The scheme is
// matched case-insensitively; the remainder (trimmed) is the presented token.
bool ExtractBearerToken(const std::string& authHeader, std::string& tokenOut)
{
    const char* kScheme = "bearer ";
    if (authHeader.size() < 7)
        return false;
    for (int i = 0; i < 7; ++i)
        if (ToLowerAscii(authHeader[static_cast<size_t>(i)]) != kScheme[i])
            return false;
    tokenOut = TrimAsciiSpace(authHeader.substr(7));
    return !tokenOut.empty();
}

// Read the request line and headers into 'buf' until the CRLFCRLF terminator, or
// fail if none arrives within kMaxHeaderBytes or the peer closes first. On
// success 'headerEnd' indexes the first body byte (just past the terminator); any
// body bytes already read stay in 'buf'.
bool ReadHeaders(IByteChannel& channel, std::string& buf, size_t& headerEnd)
{
    char chunk[2048];
    for (;;)
    {
        // Scan the whole accumulated buffer each pass. The header block is bounded
        // by kMaxHeaderBytes, so this is cheap, and it avoids any fragile "search
        // only the newly read tail" bookkeeping that could miss a terminator that
        // arrived earlier in a single large read.
        const size_t pos = buf.find("\r\n\r\n");
        if (pos != std::string::npos)
        {
            headerEnd = pos + 4;
            return true;
        }
        if (buf.size() > static_cast<size_t>(CMcpHttpServer::kMaxHeaderBytes))
            return false; // headers too large: refuse rather than grow unbounded
        const int got = channel.Read(chunk, static_cast<int>(sizeof(chunk)));
        if (got <= 0)
            return false; // orderly close or error before the headers completed
        buf.append(chunk, static_cast<size_t>(got));
    }
}

// Split the header block [0, headerEnd) into the request line (method, target)
// and a lower-cased header map. Malformed lines are skipped rather than fatal;
// the engine and the auth/route checks reject anything that matters.
void ParseRequestHead(const std::string& buf, size_t headerEnd, std::string& method,
                      std::string& target, std::map<std::string, std::string>& headers)
{
    size_t i = 0;
    bool firstLine = true;
    while (i < headerEnd)
    {
        size_t eol = buf.find("\r\n", i);
        if (eol == std::string::npos || eol > headerEnd)
            eol = headerEnd;
        const std::string line = buf.substr(i, eol - i);
        i = eol + 2;
        if (line.empty())
            break; // end of headers (the terminating blank line)

        if (firstLine)
        {
            firstLine = false;
            const size_t sp1 = line.find(' ');
            if (sp1 != std::string::npos)
            {
                method = line.substr(0, sp1);
                const size_t sp2 = line.find(' ', sp1 + 1);
                target = (sp2 == std::string::npos) ? line.substr(sp1 + 1)
                                                    : line.substr(sp1 + 1, sp2 - sp1 - 1);
            }
            continue;
        }

        const size_t colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        std::string name = line.substr(0, colon);
        for (size_t k = 0; k < name.size(); ++k)
            name[k] = ToLowerAscii(name[k]);
        headers[name] = TrimAsciiSpace(line.substr(colon + 1));
    }
}

std::string HeaderValue(const std::map<std::string, std::string>& headers, const char* lowerName)
{
    auto it = headers.find(lowerName);
    return (it == headers.end()) ? std::string() : it->second;
}

// Parse Content-Length. Returns -1 when absent or not a non-negative integer.
long long ParseContentLength(const std::map<std::string, std::string>& headers)
{
    const std::string v = HeaderValue(headers, "content-length");
    if (v.empty())
        return -1;
    long long n = 0;
    for (char c : v)
    {
        if (c < '0' || c > '9')
            return -1;
        n = n * 10 + (c - '0');
        if (n > (long long)CMcpHttpServer::kMaxBodyBytes + 1) // clamp; caller rejects over-cap
            return (long long)CMcpHttpServer::kMaxBodyBytes + 1;
    }
    return n;
}

// Read until 'body' holds at least 'contentLength' bytes (it may start with bytes
// already read past the headers). Returns false if the peer closes early.
bool ReadBody(IByteChannel& channel, std::string& body, size_t contentLength)
{
    char chunk[4096];
    while (body.size() < contentLength)
    {
        const size_t remaining = contentLength - body.size();
        const int want = (remaining < sizeof(chunk)) ? static_cast<int>(remaining)
                                                      : static_cast<int>(sizeof(chunk));
        const int got = channel.Read(chunk, want);
        if (got <= 0)
            return false;
        body.append(chunk, static_cast<size_t>(got));
    }
    return true;
}

void WriteResponse(IByteChannel& channel, int code, const char* reason, const char* contentType,
                   const std::string& body, const std::string& sessionId, bool wwwAuthenticate)
{
    std::string resp;
    resp.reserve(body.size() + 256);
    resp += "HTTP/1.1 ";
    resp += std::to_string(code);
    resp += ' ';
    resp += reason;
    resp += "\r\n";
    if (contentType != nullptr && contentType[0] != '\0')
    {
        resp += "Content-Type: ";
        resp += contentType;
        resp += "\r\n";
    }
    resp += "Content-Length: ";
    resp += std::to_string(body.size());
    resp += "\r\n";
    if (!sessionId.empty())
    {
        resp += "Mcp-Session-Id: ";
        resp += sessionId;
        resp += "\r\n";
    }
    if (wwwAuthenticate)
        resp += "WWW-Authenticate: Bearer\r\n";
    // One request per connection: tell the client not to reuse it, which also
    // makes the body length unambiguous without chunked encoding.
    resp += "Connection: close\r\n\r\n";
    resp += body;
    channel.WriteAll(resp.data(), static_cast<int>(resp.size()));
}

// Collects the frames the engine emits during one Dispatch. The JSON-RPC response
// is the single id-bearing frame; progress notifications (no id) are not streamed
// in this increment, so they are simply dropped here. StopRequested reflects the
// server-wide shutdown flag, so a long operation unwinds cooperatively when the
// listener begins teardown (PR #67 C11 / T4.6); a client cancel reaches the same
// operation through the session's cancellation registry, not this transport.
class CBufferingTransport : public IMcpTransport
{
public:
    explicit CBufferingTransport(const std::atomic<bool>& stopping) : Stopping(stopping) {}

    void Send(const std::string& frame) override { Frames.push_back(frame); }
    bool StopRequested() override { return Stopping.load(); }

    bool TakeResponse(std::string& out) const
    {
        for (const std::string& f : Frames)
        {
            JsonValue v;
            std::string err;
            if (JsonParse(f, v, err) && v.IsObject() && v.Has("id"))
            {
                out = f;
                return true;
            }
        }
        return false;
    }

private:
    const std::atomic<bool>& Stopping;
    std::vector<std::string> Frames;
};

// True iff 'body' is a cancellation notification (method "notifications/cancelled"
// or "cancelled", and no id -- a notification). The engine's cancel handler touches
// only the session's thread-safe CancellationRegistry, so such a frame is dispatched
// WITHOUT the per-session Busy lock; that is what lets a cancel reach a long
// operation holding Busy on another connection instead of queuing behind it (PR #67
// C11). A frame that does not cleanly parse as a cancellation falls through to the
// normal, Busy-serialized path, so the classifier is deliberately strict.
bool IsCancellationNotification(const std::string& body)
{
    JsonValue v;
    std::string err;
    if (!JsonParse(body, v, err) || !v.IsObject())
        return false;
    if (v.Has("id")) // a cancellation is a notification: it carries no id
        return false;
    const JsonValue* method = v.Find("method");
    if (method == nullptr || !method->IsString())
        return false;
    const std::string& m = method->AsString();
    return m == "notifications/cancelled" || m == "cancelled";
}

} // namespace

CMcpHttpServer::CMcpHttpServer(const std::string& token, const McpEngineContext& context)
    : Token(token), Context(context), NextSessionSeq(0)
{
}

std::shared_ptr<CMcpHttpServer::SessionSlot>
CMcpHttpServer::GetOrCreateSession(const std::string& sessionId, std::string& assignedId)
{
    std::lock_guard<std::mutex> lock(SessionsMutex);
    if (!sessionId.empty())
    {
        auto it = Sessions.find(sessionId);
        if (it == Sessions.end())
            return nullptr; // unknown/expired id: the caller answers 404
        assignedId = sessionId;
        return it->second;
    }
    // No id yet (the client's first request, normally `initialize`): mint a fresh
    // session. The id is an opaque correlator, not a credential -- every request
    // is still authenticated by the bearer token -- so a per-start counter is
    // sufficient and reveals nothing useful (mcp-spec.md C.6.2).
    std::string id = "mcp-" + std::to_string(++NextSessionSeq);
    auto slot = std::make_shared<SessionSlot>(Context);
    Sessions.emplace(id, slot);
    assignedId = id;
    return slot;
}

void CMcpHttpServer::DeleteSession(const std::string& sessionId)
{
    if (sessionId.empty())
        return;
    std::lock_guard<std::mutex> lock(SessionsMutex);
    // Erasing drops the map's reference; an in-flight dispatch holds its own
    // shared_ptr, so the session stays alive until that dispatch returns.
    Sessions.erase(sessionId);
}

void CMcpHttpServer::HandleConnection(IByteChannel& channel)
{
    std::string buf;
    size_t headerEnd = 0;
    if (!ReadHeaders(channel, buf, headerEnd))
    {
        const std::string body =
            MakeErrorFrame(JsonValue::Null(), kJsonRpcInvalidRequest, "malformed or oversized HTTP request");
        WriteResponse(channel, 400, "Bad Request", "application/json", body, std::string(), false);
        return;
    }

    std::string method, target;
    std::map<std::string, std::string> headers;
    ParseRequestHead(buf, headerEnd, method, target, headers);

    // Strip any query string before matching the endpoint path.
    std::string path = target;
    const size_t q = path.find('?');
    if (q != std::string::npos)
        path.erase(q);

    // Authenticate before reading the body, so an unauthenticated peer cannot
    // push a large body at us (mcp-spec.md C.6.2). Fail closed when no token is
    // configured. A miss is HTTP 401 plus a JSON-RPC -32001 body (C.3.5).
    bool authed = false;
    {
        std::string presented;
        if (!Token.empty() && ExtractBearerToken(HeaderValue(headers, "authorization"), presented))
            authed = ConstantTimeEquals(presented, Token);
    }
    if (!authed)
    {
        const std::string body =
            MakeErrorFrame(JsonValue::Null(), kMcpAuthError, "missing or invalid session token");
        WriteResponse(channel, 401, "Unauthorized", "application/json", body, std::string(), true);
        return;
    }

    if (path != "/mcp")
    {
        const std::string body =
            MakeErrorFrame(JsonValue::Null(), kJsonRpcMethodNotFound, "unknown endpoint");
        WriteResponse(channel, 404, "Not Found", "application/json", body, std::string(), false);
        return;
    }

    const std::string sessionId = HeaderValue(headers, "mcp-session-id");

    if (method == "DELETE")
    {
        // Explicit session teardown (MCP Streamable HTTP): drop the session and
        // acknowledge. Unknown ids are a no-op success.
        DeleteSession(sessionId);
        WriteResponse(channel, 204, "No Content", nullptr, std::string(), std::string(), false);
        return;
    }
    if (method != "POST")
    {
        // GET (the text/event-stream channel) is a later increment; nothing else
        // is valid on /mcp.
        const std::string body =
            MakeErrorFrame(JsonValue::Null(), kJsonRpcInvalidRequest, "only POST is supported on /mcp");
        WriteResponse(channel, 405, "Method Not Allowed", "application/json", body, std::string(), false);
        return;
    }

    long long contentLength = ParseContentLength(headers);
    if (contentLength < 0)
        contentLength = 0; // a POST with no body yields a JSON-RPC parse error below
    if (static_cast<size_t>(contentLength) > kMaxBodyBytes)
    {
        const std::string body =
            MakeErrorFrame(JsonValue::Null(), kJsonRpcInvalidRequest, "request body too large");
        WriteResponse(channel, 413, "Payload Too Large", "application/json", body, std::string(), false);
        return;
    }

    std::string body = buf.substr(headerEnd); // bytes already read past the headers
    if (!ReadBody(channel, body, static_cast<size_t>(contentLength)))
    {
        const std::string eb =
            MakeErrorFrame(JsonValue::Null(), kJsonRpcInvalidRequest, "incomplete request body");
        WriteResponse(channel, 400, "Bad Request", "application/json", eb, std::string(), false);
        return;
    }
    // One request per connection: ignore anything beyond the declared length.
    body.resize(static_cast<size_t>(contentLength));

    std::string assignedId;
    std::shared_ptr<SessionSlot> slot = GetOrCreateSession(sessionId, assignedId);
    if (!slot)
    {
        const std::string eb =
            MakeErrorFrame(JsonValue::Null(), kJsonRpcInvalidRequest, "unknown or expired session");
        WriteResponse(channel, 404, "Not Found", "application/json", eb, std::string(), false);
        return;
    }

    // Hand the raw body to the engine. All JSON parsing, batch rejection, lifecycle
    // gating, tool dispatch, and confinement happen there; tool-level failures come
    // back as ordinary results (isError:true) in the response frame.
    //
    // Serialize dispatch on this session (a single MCP session is logically
    // single-threaded) EXCEPT a cancellation notification, which is dispatched
    // without Busy so it can reach a long operation that is holding Busy on another
    // connection. The engine's cancel path touches only the thread-safe
    // CancellationRegistry, so concurrent cancel + operation dispatch on one session
    // is safe by design (PR #67 C11; progress.h T2.2).
    CBufferingTransport transport(Stopping);
    if (IsCancellationNotification(body))
    {
        slot->Session.Dispatch(body, transport);
    }
    else
    {
        std::lock_guard<std::mutex> lock(slot->Busy);
        slot->Session.Dispatch(body, transport);
    }

    std::string responseFrame;
    if (transport.TakeResponse(responseFrame))
        WriteResponse(channel, 200, "OK", "application/json", responseFrame, assignedId, false);
    else
        // A notification (e.g. `initialized`) produces no response frame.
        WriteResponse(channel, 202, "Accepted", nullptr, std::string(), assignedId, false);
}

} // namespace mcp
