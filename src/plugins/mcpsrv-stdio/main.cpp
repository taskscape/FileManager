// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// mcpsrv-stdio.exe -- the stdio proxy for MCP clients that only launch stdio
// servers (mcp-spec.md D-02 / C.6.1 / task T5.1). It is deliberately tiny and
// holds no protocol logic beyond framing and forwarding: it reads newline-
// delimited JSON-RPC messages on stdin, POSTs each verbatim to the File Manager
// MCP server's loopback endpoint with the session token as a bearer credential,
// and writes the server's response(s) back to stdout as newline-delimited JSON.
// It exits when stdin closes.
//
//   mcpsrv-stdio.exe --endpoint http://127.0.0.1:<port>/mcp --token <token>
//
// The server replies with a single application/json body (Content-Length,
// Connection: close) per request today; a text/event-stream reply is parsed into
// its data: payloads for forward compatibility with the SSE (GET) channel. All
// transport is loopback WinSock, matching the server side; no WinINet/WinHTTP and
// no admin. This process never persists or logs the token.
//
//****************************************************************************

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <io.h>
#include <fcntl.h>
#include <stdio.h>

#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace
{

// A parsed --endpoint: loopback host, port, and request path (e.g. "/mcp").
struct Endpoint
{
    std::string host;
    unsigned short port = 0;
    std::string path;
    bool valid = false;
};

// Parse "http://host[:port]/path". Only plain http over a loopback host is
// expected (the server binds 127.0.0.1); https/other schemes are rejected rather
// than silently mishandled, because this proxy speaks plaintext loopback only.
Endpoint ParseEndpoint(const std::string& url)
{
    Endpoint e;
    const std::string scheme = "http://";
    if (url.compare(0, scheme.size(), scheme) != 0)
        return e;
    size_t hostStart = scheme.size();
    size_t pathStart = url.find('/', hostStart);
    std::string authority =
        (pathStart == std::string::npos) ? url.substr(hostStart) : url.substr(hostStart, pathStart - hostStart);
    e.path = (pathStart == std::string::npos) ? "/" : url.substr(pathStart);
    size_t colon = authority.find(':');
    if (colon == std::string::npos)
    {
        e.host = authority;
        e.port = 80;
    }
    else
    {
        e.host = authority.substr(0, colon);
        int p = atoi(authority.substr(colon + 1).c_str());
        if (p <= 0 || p > 65535)
            return e;
        e.port = static_cast<unsigned short>(p);
    }
    if (e.host.empty())
        return e;
    e.valid = true;
    return e;
}

// Read one newline-delimited message from the stdin HANDLE. Returns false at EOF
// (stdin closed) with no further data. A trailing '\r' is trimmed so a client
// that uses CRLF framing still yields clean JSON. Bytes are accumulated across
// reads, so an arbitrarily long message is handled without a fixed cap here (the
// server enforces its own bounded-parse limit, C.6.5).
bool ReadLine(HANDLE in, std::string& pending, std::string& line)
{
    for (;;)
    {
        size_t nl = pending.find('\n');
        if (nl != std::string::npos)
        {
            line.assign(pending, 0, nl);
            pending.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            return true;
        }
        char buf[4096];
        DWORD got = 0;
        if (!ReadFile(in, buf, (DWORD)sizeof(buf), &got, NULL) || got == 0)
        {
            // EOF or a broken pipe: flush any final unterminated message, else stop.
            if (!pending.empty())
            {
                line.swap(pending);
                pending.clear();
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                return true;
            }
            return false;
        }
        pending.append(buf, got);
    }
}

bool SendAll(SOCKET s, const std::string& data)
{
    size_t off = 0;
    while (off < data.size())
    {
        int n = send(s, data.data() + off, (int)(data.size() - off), 0);
        if (n == SOCKET_ERROR || n <= 0)
            return false;
        off += (size_t)n;
    }
    return true;
}

// POST one JSON-RPC message to the endpoint and return the raw HTTP response
// (headers + body) read until the server's Connection: close FIN. Returns false
// on any transport failure (the caller reports it and keeps serving stdin).
// 'sessionId' is the Mcp-Session-Id the server assigned on initialize; it is a
// transport correlator the client must echo on every later request (MCP
// Streamable HTTP), so the proxy carries it -- without it each new connection
// would land on a fresh, uninitialized server session. Empty means "not yet
// known" (the initialize request itself).
bool PostOnce(const Endpoint& ep, const std::string& token, const std::string& sessionId,
              const std::string& body, std::string& rawResponse)
{
    rawResponse.clear();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return false;

    // Resolve the loopback host numerically; the server binds 127.0.0.1 (and
    // optionally ::1). getaddrinfo keeps this correct for either family without
    // assuming IPv4.
    bool connected = false;
    addrinfo hints;
    ZeroMemory(&hints, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    char portText[16];
    _snprintf_s(portText, sizeof(portText), _TRUNCATE, "%u", (unsigned)ep.port);
    addrinfo* res = NULL;
    if (getaddrinfo(ep.host.c_str(), portText, &hints, &res) == 0)
    {
        for (addrinfo* a = res; a != NULL; a = a->ai_next)
        {
            SOCKET c = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (c == INVALID_SOCKET)
                continue;
            if (connect(c, a->ai_addr, (int)a->ai_addrlen) != SOCKET_ERROR)
            {
                closesocket(s);
                s = c;
                connected = true;
                break;
            }
            closesocket(c);
        }
        freeaddrinfo(res);
    }
    if (!connected)
    {
        closesocket(s);
        return false;
    }

    std::string req;
    req.reserve(body.size() + 256);
    req += "POST ";
    req += ep.path;
    req += " HTTP/1.1\r\n";
    req += "Host: ";
    req += ep.host;
    req += ":";
    req += portText;
    req += "\r\n";
    if (!token.empty())
    {
        req += "Authorization: Bearer ";
        req += token;
        req += "\r\n";
    }
    if (!sessionId.empty())
    {
        req += "Mcp-Session-Id: ";
        req += sessionId;
        req += "\r\n";
    }
    req += "Content-Type: application/json\r\n";
    req += "Accept: application/json, text/event-stream\r\n";
    req += "Content-Length: ";
    {
        char n[32];
        _snprintf_s(n, sizeof(n), _TRUNCATE, "%zu", body.size());
        req += n;
    }
    req += "\r\n";
    req += "Connection: close\r\n\r\n";
    req += body;

    if (!SendAll(s, req))
    {
        closesocket(s);
        return false;
    }
    shutdown(s, SD_SEND); // we are done writing; let the server read to EOF

    char buf[4096];
    for (;;)
    {
        int n = recv(s, buf, (int)sizeof(buf), 0);
        if (n <= 0)
            break; // server sent Connection: close -> FIN ends the body
        rawResponse.append(buf, (size_t)n);
    }
    closesocket(s);
    return !rawResponse.empty();
}

// Write one framed JSON message to stdout: the payload on a single line followed
// by '\n', flushed so the client sees it immediately. Any stray CR/LF inside the
// payload is dropped so one server frame maps to exactly one stdio line.
void WriteMessage(HANDLE out, const std::string& payload)
{
    std::string line;
    line.reserve(payload.size() + 1);
    for (char c : payload)
        if (c != '\r' && c != '\n')
            line.push_back(c);
    if (line.empty())
        return;
    line.push_back('\n');
    DWORD written = 0;
    const char* p = line.data();
    size_t left = line.size();
    while (left > 0)
    {
        if (!WriteFile(out, p, (DWORD)left, &written, NULL) || written == 0)
            return;
        p += written;
        left -= written;
    }
    FlushFileBuffers(out);
}

// Case-insensitive header lookup over the raw header block.
bool HeaderContains(const std::string& headers, const char* name, const char* needle)
{
    std::string lower;
    lower.reserve(headers.size());
    for (char c : headers)
        lower.push_back((char)tolower((unsigned char)c));
    std::string lname = name;
    for (char& c : lname)
        c = (char)tolower((unsigned char)c);
    size_t at = lower.find("\n" + lname);
    if (at == std::string::npos && lower.compare(0, lname.size(), lname) == 0)
        at = 0; // header on the very first line (no leading newline)
    if (at == std::string::npos)
        return false;
    size_t eol = lower.find('\n', at + 1);
    std::string valueSpan = lower.substr(at, (eol == std::string::npos ? lower.size() : eol) - at);
    std::string needleLower = needle;
    for (char& c : needleLower)
        c = (char)tolower((unsigned char)c);
    return valueSpan.find(needleLower) != std::string::npos;
}

// Extract the Mcp-Session-Id response header value (empty if absent). Case-
// insensitive on the header name; the value is returned verbatim (trimmed).
std::string ExtractSessionId(const std::string& raw)
{
    size_t sep = raw.find("\r\n\r\n");
    std::string headers = (sep == std::string::npos) ? raw : raw.substr(0, sep);
    std::string lower;
    lower.reserve(headers.size());
    for (char c : headers)
        lower.push_back((char)tolower((unsigned char)c));
    const std::string key = "mcp-session-id:";
    size_t at = lower.find("\n" + key);
    size_t valStart;
    if (at != std::string::npos)
        valStart = at + 1 + key.size();
    else if (lower.compare(0, key.size(), key) == 0)
        valStart = key.size();
    else
        return std::string();
    size_t eol = headers.find('\n', valStart);
    std::string value = headers.substr(valStart, (eol == std::string::npos ? headers.size() : eol) - valStart);
    size_t b = value.find_first_not_of(" \t");
    size_t e = value.find_last_not_of(" \t\r");
    if (b == std::string::npos)
        return std::string();
    return value.substr(b, e - b + 1);
}

// Turn one raw HTTP response into zero or more stdout messages. A JSON body is
// forwarded as a single frame; an empty body (e.g. 202 Accepted for a
// notification) yields nothing; a text/event-stream body is split into its data:
// payloads (forward compatibility with the SSE channel, C.3.1).
void ForwardResponse(HANDLE out, const std::string& raw)
{
    size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos)
        return;
    std::string headers = raw.substr(0, sep);
    std::string bodyData = raw.substr(sep + 4);
    if (bodyData.empty())
        return;

    if (HeaderContains(headers, "content-type", "text/event-stream"))
    {
        // SSE: each event's payload is one or more "data:" lines; a blank line ends
        // an event. Concatenate an event's data lines and emit the result.
        std::string event;
        size_t i = 0;
        while (i < bodyData.size())
        {
            size_t eol = bodyData.find('\n', i);
            std::string ln = bodyData.substr(i, (eol == std::string::npos ? bodyData.size() : eol) - i);
            i = (eol == std::string::npos) ? bodyData.size() : eol + 1;
            if (!ln.empty() && ln.back() == '\r')
                ln.pop_back();
            if (ln.empty())
            {
                if (!event.empty())
                {
                    WriteMessage(out, event);
                    event.clear();
                }
                continue;
            }
            if (ln.compare(0, 5, "data:") == 0)
            {
                std::string d = ln.substr(5);
                if (!d.empty() && d.front() == ' ')
                    d.erase(0, 1);
                event += d;
            }
        }
        if (!event.empty())
            WriteMessage(out, event);
        return;
    }

    // Default: a single JSON-RPC frame.
    WriteMessage(out, bodyData);
}

} // namespace

int main(int argc, char** argv)
{
    std::string endpointArg;
    std::string token;
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a == "--endpoint" && i + 1 < argc)
            endpointArg = argv[++i];
        else if (a == "--token" && i + 1 < argc)
            token = argv[++i];
        else if (a.compare(0, 11, "--endpoint=") == 0)
            endpointArg = a.substr(11);
        else if (a.compare(0, 8, "--token=") == 0)
            token = a.substr(8);
    }

    Endpoint ep = ParseEndpoint(endpointArg);
    if (!ep.valid)
    {
        fprintf(stderr,
                "mcpsrv-stdio: usage: mcpsrv-stdio.exe --endpoint http://127.0.0.1:<port>/mcp --token <token>\n");
        return 2;
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        fprintf(stderr, "mcpsrv-stdio: WSAStartup failed\n");
        return 3;
    }

    // Binary stdio so newline framing is byte-exact (no CRLF translation that would
    // corrupt a JSON frame or split a line).
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);

    std::string pending;
    std::string line;
    std::string sessionId; // assigned by the server on initialize; echoed thereafter
    while (ReadLine(in, pending, line))
    {
        if (line.empty())
            continue; // keep-alive blank line between messages: nothing to forward
        std::string raw;
        if (!PostOnce(ep, token, sessionId, line, raw))
        {
            // Transport failure (server stopped, wrong port): report it out of band
            // and keep serving, rather than inventing a protocol reply. The client
            // observes a missing response for this request and can retry.
            fprintf(stderr, "mcpsrv-stdio: could not reach %s\n", endpointArg.c_str());
            continue;
        }
        // Adopt the session correlator the server hands back on initialize so every
        // later request lands on the same (initialized) server session.
        std::string id = ExtractSessionId(raw);
        if (!id.empty())
            sessionId = id;
        ForwardResponse(out, raw);
    }

    WSACleanup();
    return 0;
}
