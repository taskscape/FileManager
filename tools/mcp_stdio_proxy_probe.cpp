// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// End-to-end acceptance probe for mcpsrv-stdio.exe (mcp-spec.md task T5.1 /
// D-02). Where the engine and HTTP-socket probes drive the server in-process,
// this one exercises the REAL stdio proxy executable as a separate process:
//
//   * it stands up the production MCP endpoint (CMcpHttpServer over the real
//     CSocketByteChannel) on a 127.0.0.1 ephemeral port with a known token,
//     confined to a temp directory, exactly as the listener hosts it;
//   * it spawns mcpsrv-stdio.exe --endpoint http://127.0.0.1:<port>/mcp
//     --token <token> with its stdin/stdout redirected to pipes;
//   * it writes newline-delimited JSON-RPC on the child's stdin and reads the
//     forwarded responses on its stdout, proving a stdio-only client completes
//     initialize and a tools/call through the proxy;
//   * it confirms the proxy adopts and echoes the Mcp-Session-Id so a post-
//     initialize tool call lands on the initialized session, and that the proxy
//     exits when stdin closes.
//
// The probe path argument (argv[1]) is the built proxy executable; the test
// script builds it first and passes it here. SDK-free and PrecompiledHeader=
// NotUsing, like the other probes, so the same server sources compile in.
//
//****************************************************************************

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stdio.h>
#include <string>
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

bool Contains(const std::string& haystack, const char* needle)
{
    return haystack.find(needle) != std::string::npos;
}

// Audit sink the engine requires; this probe keeps nothing.
class AuditDouble : public mcp::IMcpAudit
{
public:
    void Record(const mcp::AuditEntry&) override {}
};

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

// ---- Temp tree helpers (real file system; heap buffer, no fixed MAX_PATH). ----
std::string MakeTempDir()
{
    std::vector<char> tempBuf(MAX_PATH + 1);
    DWORD n = GetTempPathA((DWORD)tempBuf.size(), tempBuf.data());
    if (n == 0 || n > MAX_PATH)
        return std::string();
    std::string dir(tempBuf.data(), n);
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    char unique[64];
    _snprintf_s(unique, sizeof(unique), _TRUNCATE, "mcpstdio_%lu_%llu",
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

// Accept one loopback connection and serve it through the production channel +
// server, then close (graceful flush), mirroring the listener's accept-then-serve
// shape. The proxy's POST has already landed in the listen backlog by the time we
// accept, so no second thread is needed.
bool ServeOneConnection(SOCKET listenSock, mcp::CMcpHttpServer& server)
{
    sockaddr_storage peer;
    int peerLen = (int)sizeof(peer);
    SOCKET s = accept(listenSock, (sockaddr*)&peer, &peerLen);
    if (s == INVALID_SOCKET)
        return false;
    DWORD timeoutMs = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));
    {
        mcp::CSocketByteChannel channel(s);
        server.HandleConnection(channel);
    }
    closesocket(s);
    return true;
}

// ---- Child-process (proxy) plumbing ----
struct Child
{
    PROCESS_INFORMATION pi;
    HANDLE toChild = NULL;   // parent writes -> child stdin
    HANDLE fromChild = NULL; // parent reads  <- child stdout
};

bool SpawnProxy(const std::string& exe, const std::string& endpoint, const std::string& token, Child& out)
{
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = NULL;

    HANDLE inRd = NULL, inWr = NULL, outRd = NULL, outWr = NULL;
    if (!CreatePipe(&inRd, &inWr, &sa, 0))
        return false;
    if (!CreatePipe(&outRd, &outWr, &sa, 0))
    {
        CloseHandle(inRd);
        CloseHandle(inWr);
        return false;
    }
    // The parent's ends must not be inherited by the child, or the child would keep
    // them open and the EOF/close signalling would never complete.
    SetHandleInformation(inWr, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outRd, HANDLE_FLAG_INHERIT, 0);

    // STARTF_USESTDHANDLES requires every passed handle to be inheritable; the
    // parent's own stderr may be a non-inheritable pipe when the test redirects
    // output, so hand the child an inheritable duplicate (falling back to the raw
    // handle, which is fine for a console). The child only writes stderr on a
    // transport failure, so this path never fires in a passing run.
    HANDLE childErr = NULL;
    HANDLE parentErr = GetStdHandle(STD_ERROR_HANDLE);
    if (parentErr && parentErr != INVALID_HANDLE_VALUE)
        DuplicateHandle(GetCurrentProcess(), parentErr, GetCurrentProcess(), &childErr, 0, TRUE,
                        DUPLICATE_SAME_ACCESS);

    STARTUPINFOA si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inRd;
    si.hStdOutput = outWr;
    si.hStdError = childErr ? childErr : parentErr; // child diagnostics flow to ours

    std::string cmd = "\"" + exe + "\" --endpoint " + endpoint + " --token " + token;
    std::vector<char> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    BOOL ok = CreateProcessA(NULL, cmdBuf.data(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);

    // The child owns its ends now; the parent must drop them so its EOF is real.
    CloseHandle(inRd);
    CloseHandle(outWr);
    if (childErr)
        CloseHandle(childErr);
    if (!ok)
    {
        CloseHandle(inWr);
        CloseHandle(outRd);
        return false;
    }
    out.pi = pi;
    out.toChild = inWr;
    out.fromChild = outRd;
    return true;
}

bool WriteLineToChild(HANDLE h, const std::string& line)
{
    std::string framed = line + "\n";
    const char* p = framed.data();
    size_t left = framed.size();
    DWORD w = 0;
    while (left > 0)
    {
        if (!WriteFile(h, p, (DWORD)left, &w, NULL) || w == 0)
            return false;
        p += w;
        left -= (size_t)w;
    }
    return true;
}

// Read one '\n'-terminated line from the child, buffering any extra bytes in
// 'pending' for the next call. Returns false at child-stdout EOF.
bool ReadLineFromChild(HANDLE h, std::string& pending, std::string& line)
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
        if (!ReadFile(h, buf, (DWORD)sizeof(buf), &got, NULL) || got == 0)
            return false;
        pending.append(buf, got);
    }
}

} // namespace

int main(int argc, char** argv)
{
    printf("MCP stdio-proxy end-to-end probe (T5.1)\n\n");

    if (argc < 2)
    {
        printf("FAIL: usage: mcp_stdio_proxy_probe <path-to-mcpsrv-stdio.exe>\n"
               "PROBE FAILED (1 failed check(s))\n");
        return 1;
    }
    const std::string proxyExe = argv[1];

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
    const std::string seedPath = tempDir + "\\probe-seed.txt";
    const std::string seedBody = "hello over the wire"; // 19 bytes
    if (!WriteSeedFile(seedPath, seedBody))
    {
        printf("FAIL: could not seed a file\nPROBE FAILED (1 failed check(s))\n");
        RemoveTreeBestEffort(tempDir);
        WSACleanup();
        return 1;
    }

    mcp::RootAllowlist policy = mcp::ParseRootAllowlist(tempDir, /*readBeyondRoots=*/false);
    CFileOpsWin fileOps(policy);
    CFtpOpsBridge ftpOps; // no ftp.spl -> ftpUnavailable; not exercised here
    AuditDouble audit;

    mcp::McpEngineContext ctx;
    ctx.fileOps = &fileOps;
    ctx.ftpOps = &ftpOps;
    ctx.audit = &audit;
    ctx.policy = &policy;

    const std::string kToken = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    mcp::CMcpHttpServer server(kToken, ctx);

    // Real loopback listener on an ephemeral port.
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
        char endpoint[64];
        _snprintf_s(endpoint, sizeof(endpoint), _TRUNCATE, "http://127.0.0.1:%u/mcp", (unsigned)port);

        Child child;
        bool spawned = SpawnProxy(proxyExe, endpoint, kToken, child);
        Check(spawned, "spawned mcpsrv-stdio.exe with redirected stdin/stdout");

        if (spawned)
        {
            std::string pending, resp;

            // 1) initialize -> a result with the handshake fields, over the proxy.
            const std::string kInit =
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
                "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
                "\"clientInfo\":{\"name\":\"stdio-proxy-probe\",\"version\":\"1\"}}}";
            Check(WriteLineToChild(child.toChild, kInit), "wrote initialize to the proxy's stdin");
            Check(ServeOneConnection(listenSock, server), "served the proxied initialize POST");
            bool gotInit = ReadLineFromChild(child.fromChild, pending, resp);
            Check(gotInit, "proxy forwarded an initialize response to stdout");
            Check(gotInit && Contains(resp, "\"result\""), "initialize response carries a result");
            Check(gotInit && (Contains(resp, "protocolVersion") || Contains(resp, "serverInfo")),
                  "initialize result carries the handshake fields");
            Check(gotInit && Contains(resp, "\"id\":1"), "initialize response echoes the request id");

            // 2) notifications/initialized -> 202, no stdout frame expected.
            const std::string kInitialized =
                "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}";
            Check(WriteLineToChild(child.toChild, kInitialized),
                  "wrote notifications/initialized to the proxy's stdin");
            Check(ServeOneConnection(listenSock, server),
                  "served the proxied initialized notification (202, no body)");

            // 3) tools/call fs_stat -> proves a tool call lands on the SAME,
            //    initialized session (the proxy echoed the Mcp-Session-Id). A fresh
            //    session would answer "server not initialized" instead.
            const std::string kStat =
                "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{"
                "\"name\":\"fs_stat\",\"arguments\":{\"path\":\"" +
                JsonEscape(seedPath) + "\"}}}";
            Check(WriteLineToChild(child.toChild, kStat), "wrote a tools/call (fs_stat) to the proxy's stdin");
            Check(ServeOneConnection(listenSock, server), "served the proxied fs_stat POST");
            bool gotStat = ReadLineFromChild(child.fromChild, pending, resp);
            Check(gotStat, "proxy forwarded the fs_stat response to stdout");
            Check(gotStat && !Contains(resp, "not initialized"),
                  "the tool call reached the initialized session (proxy echoed Mcp-Session-Id)");
            Check(gotStat && Contains(resp, "\"exists\":true") && Contains(resp, "\"size\":19"),
                  "fs_stat over the proxy reports the real seed file (exists, 19 bytes)");
            Check(gotStat && Contains(resp, "\"id\":2"), "fs_stat response echoes the request id");

            // 4) Closing the proxy's stdin makes it exit (D-02: exits when stdin closes).
            CloseHandle(child.toChild);
            child.toChild = NULL;
            DWORD waited = WaitForSingleObject(child.pi.hProcess, 5000);
            Check(waited == WAIT_OBJECT_0, "proxy exits when its stdin closes");
            if (waited != WAIT_OBJECT_0)
                TerminateProcess(child.pi.hProcess, 1); // never leave a probe child behind
            DWORD exitCode = 1;
            GetExitCodeProcess(child.pi.hProcess, &exitCode);
            Check(exitCode == 0, "proxy exits cleanly (code 0)");

            if (child.toChild)
                CloseHandle(child.toChild);
            CloseHandle(child.fromChild);
            CloseHandle(child.pi.hThread);
            CloseHandle(child.pi.hProcess);
        }
    }

    if (listenSock != INVALID_SOCKET)
        closesocket(listenSock);
    RemoveTreeBestEffort(tempDir);
    WSACleanup();

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
