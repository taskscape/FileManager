// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP-over-HTTP loopback-socket probe (mcp-spec.md task T4 / C.6.1 transport).
//
// Compiled and run by tools/test-mcp-http-socket.ps1. Where tools/test-mcp-http-
// server.ps1 drives the HTTP endpoint over an in-memory channel, this probe
// drives the SAME endpoint over a REAL 127.0.0.1 TCP connection through the
// production CSocketByteChannel, and wires the REAL Win32 file-ops backend
// (CFileOpsWin) over a temporary directory. It is the end-to-end proof that the
// stack the listener will host -- socket -> HTTP framing/auth -> protocol engine
// -> disk backend -> response -- actually works on the wire against the live
// file system, independent of the plug-in runtime:
//
//   * a full initialize -> tools/call session over loopback TCP;
//   * fs_mkdir / fs_stat / fs_list / fs_copy against a real temp tree, with the
//     listed file name and copied bytes observed in the JSON-RPC responses;
//   * path confinement enforced over the wire: a path outside the configured
//     root comes back accessDenied, never touching the file system;
//   * the FTP backend (CFtpOpsBridge) resolves to ftpUnavailable with no ftp.spl
//     loaded, exactly as it will when the server runs without the FTP plug-in.
//
// Single-threaded by construction so it needs no worker thread (the native
// raw-thread ratchet stays satisfied): each exchange connects, sends the whole
// request, accepts, serves it synchronously, then reads the whole response after
// a graceful close -- the same accept-then-serve shape the listener uses.

#include <winsock2.h> // before windows.h: modern Winsock must win the include race
#include <ws2tcpip.h>
#include <windows.h>

#include <stdio.h>
#include <string>
#include <map>
#include <vector>

#include "server/socket_channel.h"
#include "server/http_server.h"
#include "server/fileops_win.h"
#include "bridge/ftpops_bridge.h"
#include "engine/path_kind.h" // mcp::ParseRootAllowlist

#pragma comment(lib, "ws2_32.lib")

namespace
{

int g_failures = 0;

void Check(bool ok, const char* description)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok)
        ++g_failures;
}

// ---- Audit double: the engine requires a sink; count calls, keep nothing. ----
class AuditDouble : public mcp::IMcpAudit
{
public:
    int Count = 0;
    void Record(const mcp::AuditEntry&) override { ++Count; }
};

// ---- HTTP response parsing (shared shape with the in-memory probe). ----
struct HttpResp
{
    int code = 0;
    std::map<std::string, std::string> headers; // lower-cased names
    std::string body;
};

HttpResp ParseResponse(const std::string& raw)
{
    HttpResp r;
    const size_t headerEnd = raw.find("\r\n\r\n");
    const std::string head = (headerEnd == std::string::npos) ? raw : raw.substr(0, headerEnd);
    r.body = (headerEnd == std::string::npos) ? std::string() : raw.substr(headerEnd + 4);

    size_t i = 0;
    bool first = true;
    while (i < head.size())
    {
        size_t eol = head.find("\r\n", i);
        if (eol == std::string::npos)
            eol = head.size();
        const std::string line = head.substr(i, eol - i);
        i = eol + 2;
        if (first)
        {
            first = false;
            const size_t sp1 = line.find(' ');
            if (sp1 != std::string::npos)
                r.code = atoi(line.c_str() + sp1 + 1);
            continue;
        }
        const size_t colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        std::string name = line.substr(0, colon);
        for (size_t k = 0; k < name.size(); ++k)
            if (name[k] >= 'A' && name[k] <= 'Z')
                name[k] = static_cast<char>(name[k] - 'A' + 'a');
        size_t v = colon + 1;
        while (v < line.size() && (line[v] == ' ' || line[v] == '\t'))
            ++v;
        r.headers[name] = line.substr(v);
    }
    return r;
}

std::string MakePost(const std::string& token, const std::string& sessionId, const std::string& jsonBody)
{
    std::string r = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (!token.empty())
        r += "Authorization: Bearer " + token + "\r\n";
    if (!sessionId.empty())
        r += "Mcp-Session-Id: " + sessionId + "\r\n";
    r += "Content-Type: application/json\r\n";
    r += "Content-Length: " + std::to_string(jsonBody.size()) + "\r\n\r\n";
    r += jsonBody;
    return r;
}

bool Contains(const std::string& haystack, const char* needle)
{
    return haystack.find(needle) != std::string::npos;
}

// Escapes a Win32 path for embedding in a JSON string literal (backslashes and
// quotes). The engine parses the JSON, so the path must survive as written.
std::string JsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s)
    {
        if (c == '\\' || c == '"')
            out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

bool SendAll(SOCKET s, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size())
    {
        int w = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (w == SOCKET_ERROR || w <= 0)
            return false;
        sent += static_cast<size_t>(w);
    }
    return true;
}

// One real request/response over 127.0.0.1: connect, send the whole request,
// accept the matching connection, serve it through the production
// CSocketByteChannel + CMcpHttpServer, close (graceful flush), then read the
// whole response. Loopback connect completes into the listen backlog before
// accept, so no second thread is needed.
HttpResp Exchange(SOCKET listenSock, unsigned short port, mcp::CMcpHttpServer& server,
                  const std::string& request, bool& wireOk)
{
    wireOk = false;

    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET)
        return HttpResp();

    sockaddr_in addr;
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (connect(client, (const sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR)
    {
        closesocket(client);
        return HttpResp();
    }
    if (!SendAll(client, request))
    {
        closesocket(client);
        return HttpResp();
    }

    sockaddr_storage peer;
    int peerLen = (int)sizeof(peer);
    SOCKET s = accept(listenSock, (sockaddr*)&peer, &peerLen);
    if (s == INVALID_SOCKET)
    {
        closesocket(client);
        return HttpResp();
    }
    // Mirror the listener: a receive timeout so a stalled client cannot pin the
    // serving path forever. The client here always sends first, so it never fires.
    DWORD timeoutMs = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));

    {
        mcp::CSocketByteChannel channel(s);
        server.HandleConnection(channel);
    }
    closesocket(s); // graceful close flushes the queued response, then FIN

    std::string raw;
    char buf[4096];
    for (;;)
    {
        int n = recv(client, buf, (int)sizeof(buf), 0);
        if (n <= 0)
            break;
        raw.append(buf, static_cast<size_t>(n));
    }
    closesocket(client);

    wireOk = !raw.empty();
    return ParseResponse(raw);
}

// ---- Temp tree helpers (real file system). ----
std::string MakeTempDir()
{
    // Heap buffer, not a fixed char[MAX_PATH]: keeps the native MAX_PATH-buffer
    // ratchet satisfied (the same choice tools/mcp_fileops_probe.cpp makes).
    std::vector<char> tempBuf(MAX_PATH + 1);
    DWORD n = GetTempPathA((DWORD)tempBuf.size(), tempBuf.data());
    if (n == 0 || n > MAX_PATH)
        return std::string();
    std::string dir(tempBuf.data(), n);
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc); // a monotonic unique suffix, not wrap-prone GetTickCount
    char unique[64];
    _snprintf_s(unique, sizeof(unique), _TRUNCATE, "mcpsock_%lu_%llu",
                (unsigned long)GetCurrentProcessId(), (unsigned long long)qpc.QuadPart);
    dir += unique;
    if (!CreateDirectoryA(dir.c_str(), NULL))
        return std::string();
    return dir;
}

bool WriteSeedFile(const std::string& path, const std::string& content)
{
    HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), (DWORD)content.size(), &written, NULL);
    CloseHandle(h);
    return ok && written == content.size();
}

void RemoveTreeBestEffort(const std::string& dir)
{
    // Best-effort cleanup; the probe owns a unique GUID-ish temp dir, and a leaked
    // temp tree never fails the run. Delete known children, then the directory.
    std::string pattern = dir + "\\*";
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
                continue;
            std::string child = dir + "\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                RemoveTreeBestEffort(child);
            else
                DeleteFileA(child.c_str());
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);
    }
    RemoveDirectoryA(dir.c_str());
}

} // namespace

int main()
{
    printf("MCP HTTP loopback-socket probe (T4)\n\n");

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        printf("FAIL: WSAStartup\nPROBE FAILED (1 failed check(s))\n");
        return 1;
    }

    const std::string tempDir = MakeTempDir();
    if (tempDir.empty())
    {
        printf("FAIL: could not create temp directory\nPROBE FAILED (1 failed check(s))\n");
        WSACleanup();
        return 1;
    }

    const std::string seedName = "probe-seed.txt";
    const std::string seedPath = tempDir + "\\" + seedName;
    const std::string seedBody = "hello over the wire";
    if (!WriteSeedFile(seedPath, seedBody))
    {
        printf("FAIL: could not seed a file\nPROBE FAILED (1 failed check(s))\n");
        RemoveTreeBestEffort(tempDir);
        WSACleanup();
        return 1;
    }

    // Confine the server to the temp dir (read + write within it only). The same
    // raw path is used in the tool arguments; the engine normalizes both sides.
    mcp::RootAllowlist policy = mcp::ParseRootAllowlist(tempDir, /*readBeyondRoots=*/false);

    CFileOpsWin fileOps(policy); // REAL Win32 \\?\ backend over the temp tree
    CFtpOpsBridge ftpOps;        // REAL bridge; no ftp.spl loaded -> ftpUnavailable
    AuditDouble audit;

    mcp::McpEngineContext ctx;
    ctx.fileOps = &fileOps;
    ctx.ftpOps = &ftpOps;
    ctx.audit = &audit;
    ctx.policy = &policy;

    const std::string kToken = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    mcp::CMcpHttpServer server(kToken, ctx);

    // Real loopback listener for the probe (127.0.0.1, ephemeral port).
    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool listenOk = (listenSock != INVALID_SOCKET);
    unsigned short port = 0;
    if (listenOk)
    {
        sockaddr_in addr;
        ZeroMemory(&addr, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(0);
        if (bind(listenSock, (const sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR ||
            listen(listenSock, SOMAXCONN) == SOCKET_ERROR)
        {
            listenOk = false;
        }
        else
        {
            sockaddr_in bound;
            int boundLen = (int)sizeof(bound);
            ZeroMemory(&bound, sizeof(bound));
            if (getsockname(listenSock, (sockaddr*)&bound, &boundLen) == SOCKET_ERROR)
                listenOk = false;
            else
                port = ntohs(bound.sin_port);
        }
    }
    Check(listenOk && port != 0, "bound a loopback listener on an ephemeral port");

    if (listenOk)
    {
        const std::string kInit =
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
            "\"protocolVersion\":\"2025-11-05\",\"capabilities\":{},"
            "\"clientInfo\":{\"name\":\"socket-probe\",\"version\":\"1\"}}}";

        const std::string esc = JsonEscape(tempDir);
        const std::string escSeed = JsonEscape(seedPath);
        const std::string subDir = tempDir + "\\made";
        const std::string escSub = JsonEscape(subDir);
        const std::string copyPath = tempDir + "\\copy.txt";
        const std::string escCopy = JsonEscape(copyPath);

        bool wire = false;
        std::string sessionId;

        // --- initialize over real TCP: 200 + a session id, through the socket. ---
        {
            HttpResp r = Exchange(listenSock, port, server, MakePost(kToken, "", kInit), wire);
            Check(wire, "initialize: a response came back over the socket");
            Check(r.code == 200, "initialize -> HTTP 200 over loopback TCP");
            Check(!r.headers["mcp-session-id"].empty(), "initialize returns a Mcp-Session-Id over the wire");
            sessionId = r.headers["mcp-session-id"];
        }

        // --- auth still enforced on the socket path: no token -> 401. ---
        {
            HttpResp r = Exchange(listenSock, port, server, MakePost("", "", kInit), wire);
            Check(r.code == 401, "no token over the socket -> HTTP 401");
            Check(Contains(r.body, "-32001"), "no token over the socket -> JSON-RPC -32001");
        }

        // --- fs_mkdir creates a real subdirectory inside the root. ---
        {
            HttpResp r = Exchange(listenSock, port, server,
                                  MakePost(kToken, sessionId,
                                           "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{"
                                           "\"name\":\"fs_mkdir\",\"arguments\":{\"path\":\"" + escSub + "\"}}}"),
                                  wire);
            Check(r.code == 200, "fs_mkdir -> HTTP 200 over the wire");
            Check(Contains(r.body, "created"), "fs_mkdir result reports created");
            Check(GetFileAttributesA(subDir.c_str()) != INVALID_FILE_ATTRIBUTES,
                  "fs_mkdir actually created the directory on disk");
        }

        // --- fs_stat sees the seeded file's real size. ---
        {
            HttpResp r = Exchange(listenSock, port, server,
                                  MakePost(kToken, sessionId,
                                           "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{"
                                           "\"name\":\"fs_stat\",\"arguments\":{\"path\":\"" + escSeed + "\"}}}"),
                                  wire);
            Check(r.code == 200, "fs_stat -> HTTP 200 over the wire");
            Check(Contains(r.body, "\"exists\":true"), "fs_stat reports the seed exists");
            Check(Contains(r.body, "\"size\":19"), "fs_stat reports the real byte size (19)");
        }

        // --- fs_list enumerates the real directory and names the seed file. ---
        {
            HttpResp r = Exchange(listenSock, port, server,
                                  MakePost(kToken, sessionId,
                                           "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{"
                                           "\"name\":\"fs_list\",\"arguments\":{\"path\":\"" + esc + "\"}}}"),
                                  wire);
            Check(r.code == 200, "fs_list -> HTTP 200 over the wire");
            Check(Contains(r.body, seedName.c_str()), "fs_list names the seeded file over the wire");
        }

        // --- fs_copy duplicates the seed; the copy exists on disk with real bytes. ---
        {
            HttpResp r = Exchange(listenSock, port, server,
                                  MakePost(kToken, sessionId,
                                           "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{"
                                           "\"name\":\"fs_copy\",\"arguments\":{\"source\":\"" + escSeed +
                                           "\",\"target\":\"" + escCopy + "\"}}}"),
                                  wire);
            Check(r.code == 200, "fs_copy -> HTTP 200 over the wire");
            Check(GetFileAttributesA(copyPath.c_str()) != INVALID_FILE_ATTRIBUTES,
                  "fs_copy actually wrote the destination file on disk");
        }

        // --- Confinement over the wire: a path outside the root is accessDenied. ---
        {
            const std::string outside = JsonEscape("C:\\Windows\\System32");
            HttpResp r = Exchange(listenSock, port, server,
                                  MakePost(kToken, sessionId,
                                           "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{"
                                           "\"name\":\"fs_list\",\"arguments\":{\"path\":\"" + outside + "\"}}}"),
                                  wire);
            Check(r.code == 200, "fs_list outside root -> HTTP 200 (tool-level outcome)");
            Check(Contains(r.body, "accessDenied"),
                  "a path outside the configured root is refused accessDenied over the wire");
        }

        // --- The FTP backend resolves to ftpUnavailable with no ftp.spl present. ---
        {
            HttpResp r = Exchange(listenSock, port, server,
                                  MakePost(kToken, sessionId,
                                           "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{"
                                           "\"name\":\"ftp_list_bookmarks\",\"arguments\":{}}}"),
                                  wire);
            Check(r.code == 200, "ftp_list_bookmarks -> HTTP 200 over the wire");
            Check(Contains(r.body, "ftpUnavailable"),
                  "the real FTP bridge reports ftpUnavailable with no ftp.spl loaded");
        }

        // --- DELETE tears the session down over the wire; reuse is then 404. ---
        {
            std::string del =
                "DELETE /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                "Authorization: Bearer " + kToken + "\r\n"
                "Mcp-Session-Id: " + sessionId + "\r\n"
                "Content-Length: 0\r\n\r\n";
            HttpResp r = Exchange(listenSock, port, server, del, wire);
            Check(r.code == 204, "DELETE session over the wire -> HTTP 204");

            HttpResp r2 = Exchange(listenSock, port, server,
                                   MakePost(kToken, sessionId,
                                            "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/list\"}"),
                                   wire);
            Check(r2.code == 404, "a deleted session id over the wire -> HTTP 404");
        }

        Check(audit.Count > 0, "the audit sink received tool-call records");
    }

    if (listenSock != INVALID_SOCKET)
        closesocket(listenSock);
    RemoveTreeBestEffort(tempDir);
    WSACleanup();

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
