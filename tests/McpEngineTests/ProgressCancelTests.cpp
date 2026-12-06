// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// Progress reporting, cooperative cancellation, and the overwrite default
// (mcp-spec.md C.5.3, C.7, T2.2). A confinement-passing fs_copy reaches the
// backend, so these cases drive a backend that reports progress and polls for a
// stop and assert: a tools/call with a _meta.progressToken emits
// notifications/progress frames echoing that token before its result; a call
// without one emits none (progress is opt-in); a server stop and a client
// notifications/cancelled each abort the in-flight op with the stable "cancelled"
// tool result. The final cases prove the server's DefaultOverwrite fills ONLY an
// omitted overwrite flag while an explicit client flag always wins.

#include "TestFramework.h"
#include "Doubles.h"

#include "jsonrpc.h"
#include "mcp_session.h"
#include "path_kind.h"

#include <string>

using namespace tests;

namespace
{

// Counts notifications/progress frames in a capture and verifies each echoes the
// expected token and a numeric progress; sets tokensOk false on any deviation.
int ScanProgress(const TransportDouble& t, const char* expectToken, bool& tokensOk)
{
    int n = 0;
    tokensOk = true;
    for (size_t i = 0; i < t.frames.size(); ++i)
    {
        mcp::JsonValue f;
        std::string error;
        if (!mcp::JsonParse(t.frames[i], f, error) || !f.IsObject())
            continue;
        const mcp::JsonValue* method = f.Find("method");
        if (method == nullptr || !method->IsString() || method->AsString() != "notifications/progress")
            continue;
        ++n;
        const mcp::JsonValue* params = f.Find("params");
        const mcp::JsonValue* token = params != nullptr ? params->Find("progressToken") : nullptr;
        const mcp::JsonValue* prog = params != nullptr ? params->Find("progress") : nullptr;
        if (token == nullptr || !token->IsString() || token->AsString() != expectToken || prog == nullptr ||
            !prog->IsNumber())
            tokensOk = false;
    }
    return n;
}

// Returns structuredContent.bytesCopied from a tool result, or -1 if absent.
long long BytesCopied(const std::string& frame)
{
    mcp::JsonValue reply;
    std::string error;
    if (!mcp::JsonParse(frame, reply, error))
        return -1;
    const mcp::JsonValue* result = reply.IsObject() ? reply.Find("result") : nullptr;
    const mcp::JsonValue* sc = result != nullptr ? result->Find("structuredContent") : nullptr;
    const mcp::JsonValue* bytes = sc != nullptr ? sc->Find("bytesCopied") : nullptr;
    return bytes != nullptr ? bytes->AsInt(-1) : -1;
}

} // namespace

ME_TEST(Progress, a_progress_token_yields_progress_frames_then_a_byte_count_result)
{
    EngineHarness h("C:\\work");
    CancelAwareFileOps fileOps;
    h.context.fileOps = &fileOps;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    TransportDouble t;
    s.Dispatch(
        R"({"jsonrpc":"2.0","id":501,"method":"tools/call","params":{"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"},"_meta":{"progressToken":"tok-1"}}})",
        t);
    bool tokensOk = false;
    int n = ScanProgress(t, "tok-1", tokensOk);
    ME_CHECK(n >= 1);
    ME_CHECK(tokensOk);
    ME_CHECK(ToolResultCode(t.frames.back()) == "");
    ME_CHECK(BytesCopied(t.frames.back()) == 100);
}

ME_TEST(Progress, no_token_means_no_progress_frames)
{
    EngineHarness h("C:\\work");
    CancelAwareFileOps fileOps;
    h.context.fileOps = &fileOps;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    TransportDouble t;
    s.Dispatch(
        R"({"jsonrpc":"2.0","id":502,"method":"tools/call","params":{"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"}}})",
        t);
    bool tokensOk = false;
    int n = ScanProgress(t, "", tokensOk);
    ME_CHECK(n == 0);
    ME_CHECK(ToolResultCode(t.frames.back()) == "");
}

ME_TEST(Progress, a_server_stop_cancels_the_inflight_copy)
{
    EngineHarness h("C:\\work");
    CancelAwareFileOps fileOps;
    h.context.fileOps = &fileOps;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    StoppingTransport t;
    s.Dispatch(
        R"({"jsonrpc":"2.0","id":503,"method":"tools/call","params":{"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"},"_meta":{"progressToken":"tok-3"}}})",
        t);
    ME_CHECK(ToolResultCode(t.frames.back()) == "cancelled");
}

ME_TEST(Progress, a_client_cancel_midoperation_cancels_the_inflight_copy)
{
    EngineHarness h("C:\\work");
    CancelAwareFileOps fileOps;
    h.context.fileOps = &fileOps;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    // Model the real host: notifications/cancelled arrives mid-operation (the
    // backend's hook dispatches it into the same session before the second step).
    fileOps.afterFirstReport = [&s]() {
        TransportDouble cancelT;
        s.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":504}})", cancelT);
    };
    TransportDouble t;
    s.Dispatch(
        R"({"jsonrpc":"2.0","id":504,"method":"tools/call","params":{"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"},"_meta":{"progressToken":"tok-4"}}})",
        t);
    fileOps.afterFirstReport = nullptr;
    ME_CHECK(ToolResultCode(t.frames.back()) == "cancelled");
}

ME_TEST(Overwrite, server_default_fills_only_an_omitted_flag_and_an_explicit_flag_wins)
{
    // Runs one initialized, confinement-passing fs_copy under the given server
    // default and returns the overwrite flag the backend actually saw.
    auto overwriteSeen = [](bool defaultOverwrite, const char* argsObject) -> bool {
        EngineHarness h("C:\\work", /*readBeyondRoots*/ false, defaultOverwrite);
        mcp::McpSession s(h.context);
        TransportDouble boot;
        s.Dispatch(
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", boot);
        s.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", boot);
        TransportDouble t;
        std::string frame = std::string(R"({"jsonrpc":"2.0","id":600,"method":"tools/call","params":{"name":"fs_copy","arguments":)") +
                            argsObject + "}}";
        s.Dispatch(frame, t);
        return h.fileOps.lastCopyOverwrite;
    };

    // Omitted flag inherits the server default.
    ME_CHECK(overwriteSeen(false, R"({"source":"C:\\work\\a","target":"C:\\work\\b"})") == false);
    ME_CHECK(overwriteSeen(true, R"({"source":"C:\\work\\a","target":"C:\\work\\b"})") == true);
    // An explicit flag always wins over the default.
    ME_CHECK(overwriteSeen(true, R"({"source":"C:\\work\\a","target":"C:\\work\\b","overwrite":false})") == false);
    ME_CHECK(overwriteSeen(false, R"({"source":"C:\\work\\a","target":"C:\\work\\b","overwrite":true})") == true);
}
