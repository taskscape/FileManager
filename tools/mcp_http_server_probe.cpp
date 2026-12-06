// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP-over-HTTP endpoint probe (mcp-spec.md task T4 / C.3.1, C.3.2, C.6.2).
//
// Compiled and run by tools/test-mcp-http-server.ps1. It builds mcpsrv's REAL
// HTTP endpoint (src/plugins/mcpsrv/server/http_server.cpp) together with the
// protocol engine it drives, and exercises the whole transport layer against an
// in-memory byte channel and in-memory operation doubles -- no socket, no plug-in
// runtime. It proves the transport-level contract that sits above the engine:
//
//   * bearer-token auth: a missing or wrong token is HTTP 401 + JSON-RPC -32001,
//     and the body is never dispatched;
//   * the Streamable-HTTP request/response lifecycle: initialize returns a result
//     and a Mcp-Session-Id; the notifications/initialized notification is 202 with
//     no body; subsequent tools/list and tools/call on that session return 200;
//   * routing and limits: a wrong path is 404, an over-cap Content-Length is 413
//     (without reading the body), a JSON-RPC batch comes back 200 with -32600 from
//     the engine, an unknown session id is 404, and DELETE tears a session down.
//
// The engine itself (parsing, gating, tool dispatch) is covered by
// tools/test-mcp-engine.ps1; here the doubles only need to let a dispatch
// complete so the transport behaviour around it can be observed.

#include <atomic>
#include <chrono>
#include <cstring>
#include <stdio.h>
#include <string>
#include <map>
#include <thread>

#include "server/http_server.h"
#include "engine/jsonrpc.h"
#include "engine/path_kind.h" // mcp::ParseRootAllowlist for the C11 concurrent-cancel test

namespace
{

int g_failures = 0;

void Check(bool ok, const char* description)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok)
        ++g_failures;
}

// ---- In-memory byte channel: serves a fixed request, captures the response. ----
class MemChannel : public mcp::IByteChannel
{
public:
    std::string Input;
    size_t Pos = 0;
    std::string Output;

    int Read(char* buf, int len) override
    {
        if (Pos >= Input.size() || len <= 0)
            return 0; // orderly close once the request bytes are exhausted
        size_t n = Input.size() - Pos;
        if (n > static_cast<size_t>(len))
            n = static_cast<size_t>(len);
        memcpy(buf, Input.data() + Pos, n);
        Pos += n;
        return static_cast<int>(n);
    }
    bool WriteAll(const char* buf, int len) override
    {
        Output.append(buf, static_cast<size_t>(len));
        return true;
    }
};

// ---- Minimal operation doubles so a dispatch can complete. ----
class FileOpsDouble : public mcp::IFileOps
{
public:
    mcp::ListResult List(const mcp::PathSpec&) override { mcp::ListResult r; r.ok = true; return r; }
    mcp::StatResult Stat(const mcp::PathSpec&) override { mcp::StatResult r; r.ok = true; r.exists = false; return r; }
    mcp::OpResult Copy(const mcp::PathSpec&, const mcp::PathSpec&, const mcp::OpFlags&, mcp::IMcpProgress&) override { mcp::OpResult r; r.ok = true; return r; }
    mcp::OpResult Move(const mcp::PathSpec&, const mcp::PathSpec&, const mcp::OpFlags&, mcp::IMcpProgress&) override { mcp::OpResult r; r.ok = true; return r; }
    mcp::OpResult Delete(const mcp::PathSpec&, const mcp::OpFlags&, mcp::IMcpProgress&) override { mcp::OpResult r; r.ok = true; return r; }
    mcp::OpResult MakeDir(const mcp::PathSpec&) override { mcp::OpResult r; r.ok = true; return r; }
};

class FtpOpsDouble : public mcp::IFtpOps
{
public:
    mcp::BookmarkList ListBookmarks() override
    {
        mcp::BookmarkList r;
        r.ok = true;
        mcp::BookmarkInfo b;
        b.handle = 1;
        b.name = "Probe Host";
        b.host = "ftp.example.org";
        b.port = 21;
        b.user = "anonymous";
        b.protocol = 0;
        b.savePassword = true;
        r.items.push_back(b);
        return r;
    }
    mcp::OpenResult Open(mcp::BookmarkHandle) override { mcp::OpenResult r; r.ok = false; r.errorCode = "notImplemented"; return r; }
    mcp::ListResult List(mcp::BookmarkHandle, const std::string&) override { mcp::ListResult r; r.ok = false; r.errorCode = "notImplemented"; return r; }
    mcp::OpResult Download(mcp::BookmarkHandle, const std::string&, const mcp::PathSpec&, const mcp::OpFlags&, mcp::IMcpProgress&) override { mcp::OpResult r; r.errorCode = "notImplemented"; return r; }
    mcp::OpResult Upload(mcp::BookmarkHandle, const mcp::PathSpec&, const std::string&, const mcp::OpFlags&, mcp::IMcpProgress&) override { mcp::OpResult r; r.errorCode = "notImplemented"; return r; }
    mcp::OpResult Delete(mcp::BookmarkHandle, const std::string&, const mcp::OpFlags&, mcp::IMcpProgress&) override { mcp::OpResult r; r.errorCode = "notImplemented"; return r; }
    mcp::OpResult MakeDir(mcp::BookmarkHandle, const std::string&) override { mcp::OpResult r; r.errorCode = "notImplemented"; return r; }
};

class AuditDouble : public mcp::IMcpAudit
{
public:
    // atomic so the C11 concurrent-cancel test (two connection threads on one
    // server) records without a data race.
    std::atomic<int> Count{0};
    void Record(const mcp::AuditEntry&) override { ++Count; }
};

// FileOps double whose Copy BLOCKS, polling StopRequested until it is cancelled or a
// safety timeout elapses -- it stands in for a long operation so the C11 test can
// race a cancel against it. All other methods complete trivially.
class BlockingCopyFileOps : public mcp::IFileOps
{
public:
    std::atomic<bool> entered{false}; // set once Copy is actually running
    std::atomic<bool> sawStop{false}; // set iff Copy observed the cancel

    mcp::ListResult List(const mcp::PathSpec&) override { mcp::ListResult r; r.ok = true; return r; }
    mcp::StatResult Stat(const mcp::PathSpec&) override { mcp::StatResult r; r.ok = true; r.exists = false; return r; }
    mcp::OpResult Copy(const mcp::PathSpec&, const mcp::PathSpec&, const mcp::OpFlags&,
                       mcp::IMcpProgress& progress) override
    {
        entered.store(true);
        // Up to ~5 s; the cancel lands within a few ms when it is not blocked on Busy.
        for (int i = 0; i < 5000; ++i)
        {
            if (progress.StopRequested())
            {
                sawStop.store(true);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        mcp::OpResult r;
        if (sawStop.load())
        {
            r.ok = false;
            r.errorCode = "cancelled";
        }
        else
            r.ok = true;
        return r;
    }
    mcp::OpResult Move(const mcp::PathSpec&, const mcp::PathSpec&, const mcp::OpFlags&, mcp::IMcpProgress&) override { mcp::OpResult r; r.ok = true; return r; }
    mcp::OpResult Delete(const mcp::PathSpec&, const mcp::OpFlags&, mcp::IMcpProgress&) override { mcp::OpResult r; r.ok = true; return r; }
    mcp::OpResult MakeDir(const mcp::PathSpec&) override { mcp::OpResult r; r.ok = true; return r; }
};

// ---- HTTP request/response helpers for the probe. ----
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

HttpResp Run(mcp::CMcpHttpServer& server, const std::string& request)
{
    MemChannel ch;
    ch.Input = request;
    server.HandleConnection(ch);
    return ParseResponse(ch.Output);
}

bool Contains(const std::string& haystack, const char* needle)
{
    return haystack.find(needle) != std::string::npos;
}

} // namespace

int main()
{
    printf("MCP HTTP server probe (T4)\n\n");

    const std::string kToken = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    FileOpsDouble fileOps;
    FtpOpsDouble ftpOps;
    AuditDouble audit;
    mcp::RootAllowlist policy; // empty: fine for the transport-level checks here

    mcp::McpEngineContext ctx;
    ctx.fileOps = &fileOps;
    ctx.ftpOps = &ftpOps;
    ctx.audit = &audit;
    ctx.policy = &policy;

    mcp::CMcpHttpServer server(kToken, ctx);

    const std::string kInit =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"probe\",\"version\":\"1\"}}}";

    // --- Auth: no token, then a wrong token -> 401 + -32001, no dispatch. ---
    {
        HttpResp r = Run(server, MakePost("", "", kInit));
        Check(r.code == 401, "no token -> HTTP 401");
        Check(Contains(r.body, "-32001"), "no token -> JSON-RPC auth error (-32001)");
    }
    {
        HttpResp r = Run(server, MakePost("wrong-token", "", kInit));
        Check(r.code == 401, "wrong token -> HTTP 401");
    }

    // --- Lifecycle: initialize -> session id + result. ---
    std::string sessionId;
    {
        HttpResp r = Run(server, MakePost(kToken, "", kInit));
        Check(r.code == 200, "initialize -> HTTP 200");
        Check(!r.headers["mcp-session-id"].empty(), "initialize returns a Mcp-Session-Id header");
        Check(Contains(r.body, "\"result\"") && Contains(r.body, "protocolVersion"),
              "initialize body carries a result with protocolVersion");
        sessionId = r.headers["mcp-session-id"];
    }

    // --- notifications/initialized (a notification) -> 202, no response body. ---
    {
        HttpResp r = Run(server, MakePost(kToken, sessionId,
                                          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));
        Check(r.code == 202, "initialized notification -> HTTP 202");
        Check(r.body.empty(), "202 has no body");
    }

    // --- tools/list on the initialized session -> 200 with a tools array. ---
    {
        HttpResp r = Run(server, MakePost(kToken, sessionId,
                                          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}"));
        Check(r.code == 200, "tools/list -> HTTP 200");
        Check(Contains(r.body, "\"tools\"") && Contains(r.body, "fs_list"),
              "tools/list body lists the tool catalogue");
    }

    // --- tools/call reaches the wired backend (ftp_list_bookmarks via the double). ---
    {
        HttpResp r = Run(server, MakePost(kToken, sessionId,
                                          "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{"
                                          "\"name\":\"ftp_list_bookmarks\",\"arguments\":{}}}"));
        Check(r.code == 200, "tools/call ftp_list_bookmarks -> HTTP 200");
        Check(Contains(r.body, "Probe Host"),
              "tools/call reaches the wired IFtpOps backend (bookmark name in result)");
    }

    // --- A JSON-RPC batch is rejected by the engine as -32600, still HTTP 200. ---
    {
        HttpResp r = Run(server, MakePost(kToken, sessionId,
                                          "[{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"ping\"}]"));
        Check(r.code == 200, "batch -> HTTP 200 (JSON-RPC level error)");
        Check(Contains(r.body, "-32600"), "batch -> JSON-RPC invalid-request (-32600)");
    }

    // --- Over-cap Content-Length is refused with 413 before the body is read. ---
    {
        std::string req =
            "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n"
            "Authorization: Bearer " + kToken + "\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: 2000000\r\n\r\n"; // > kMaxBodyBytes, no body sent
        HttpResp r = Run(server, req);
        Check(r.code == 413, "over-cap Content-Length -> HTTP 413");
    }

    // --- An unknown session id is a clean 404. ---
    {
        HttpResp r = Run(server, MakePost(kToken, "mcp-does-not-exist",
                                          "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/list\"}"));
        Check(r.code == 404, "unknown session id -> HTTP 404");
    }

    // --- A non-/mcp path (authenticated) is 404. ---
    {
        std::string req =
            "POST /nope HTTP/1.1\r\nHost: 127.0.0.1\r\n"
            "Authorization: Bearer " + kToken + "\r\n"
            "Content-Length: 0\r\n\r\n";
        HttpResp r = Run(server, req);
        Check(r.code == 404, "unknown path -> HTTP 404");
    }

    // --- DELETE tears the session down; reusing its id afterwards is 404. ---
    {
        std::string req =
            "DELETE /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n"
            "Authorization: Bearer " + kToken + "\r\n"
            "Mcp-Session-Id: " + sessionId + "\r\n"
            "Content-Length: 0\r\n\r\n";
        HttpResp r = Run(server, req);
        Check(r.code == 204, "DELETE session -> HTTP 204");

        HttpResp r2 = Run(server, MakePost(kToken, sessionId,
                                           "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/list\"}"));
        Check(r2.code == 404, "a deleted session id -> HTTP 404");
    }

    // --- C11: a cancel on a second connection reaches a running operation without
    //     waiting on the per-session Busy lock. One server, one session; thread A
    //     runs a long fs_copy (holding Busy inside Dispatch), and while it runs this
    //     thread POSTs notifications/cancelled on its own connection. If the cancel
    //     were serialized behind Busy it could not be delivered until the copy had
    //     already finished, so the copy would never observe the stop. ---
    {
        BlockingCopyFileOps blockOps;
        AuditDouble blockAudit;
        // Allow a disk root so fs_copy passes confinement and reaches the backend.
        mcp::RootAllowlist blockPolicy = mcp::ParseRootAllowlist("C:\\probe", false);
        mcp::McpEngineContext bctx;
        bctx.fileOps = &blockOps;
        bctx.ftpOps = &ftpOps;
        bctx.audit = &blockAudit;
        bctx.policy = &blockPolicy;
        mcp::CMcpHttpServer bserver(kToken, bctx);

        HttpResp ir = Run(bserver, MakePost(kToken, "", kInit));
        const std::string sid = ir.headers["mcp-session-id"];
        Run(bserver, MakePost(kToken, sid, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));

        const std::string copyCall =
            "{\"jsonrpc\":\"2.0\",\"id\":77,\"method\":\"tools/call\",\"params\":{"
            "\"name\":\"fs_copy\",\"arguments\":{\"source\":\"C:\\\\probe\\\\a.txt\","
            "\"target\":\"C:\\\\probe\\\\b.txt\"}}}";
        HttpResp copyResp;
        std::thread worker([&]() { copyResp = Run(bserver, MakePost(kToken, sid, copyCall)); });

        // Wait until the op is actually running (bounded), so the cancel truly races it.
        for (int i = 0; i < 5000 && !blockOps.entered.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Check(blockOps.entered.load(), "the blocking fs_copy entered the backend and holds Busy");

        const std::string cancel =
            "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":77}}";
        HttpResp cancelResp = Run(bserver, MakePost(kToken, sid, cancel));
        Check(cancelResp.code == 202,
              "the cancel is accepted (202) while the op runs -- not queued behind Busy");

        worker.join();
        Check(blockOps.sawStop.load(),
              "the running op observed the cancel (reached the registry without waiting on Busy) -- C11");
        Check(Contains(copyResp.body, "cancel"),
              "the cancelled fs_copy returns a cancelled result");
    }

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
