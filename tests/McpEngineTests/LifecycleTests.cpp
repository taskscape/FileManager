// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP lifecycle and version negotiation (mcp-spec.md C.3.2, T1.2). Each case runs
// against a FRESH session so pre-initialize gating and negotiation start from a
// clean state: tool methods are strictly gated behind a successful initialize
// (-32002 before, flowing after); a supported requested version is echoed and
// proceeds; an omitted version falls back to the server's preferred revision; an
// unsupported version returns the preferred revision as a RESULT (not an error)
// and does NOT complete the handshake; ping is answered even before initialize;
// and shutdown drops the lifecycle state, re-gating tool methods. This is the
// error-mapping half of the engine's protocol contract.

#include "TestFramework.h"
#include "Doubles.h"

#include "jsonrpc.h"
#include "mcp_session.h"

#include <string>

using namespace tests;

namespace
{

// Pulls a string-valued member out of a reply's top-level `result` object, or ""
// when absent, so a negotiation assertion reads in one line.
std::string ResultString(const std::string& frame, const char* key)
{
    mcp::JsonValue reply;
    std::string error;
    if (!mcp::JsonParse(frame, reply, error))
        return std::string();
    const mcp::JsonValue* result = reply.IsObject() ? reply.Find("result") : nullptr;
    const mcp::JsonValue* member = result != nullptr ? result->Find(key) : nullptr;
    return (member != nullptr && member->IsString()) ? member->AsString() : std::string();
}

// True when the reply's `result` carries an array member `key` (e.g. tools/list).
bool ResultHasArray(const std::string& frame, const char* key)
{
    mcp::JsonValue reply;
    std::string error;
    if (!mcp::JsonParse(frame, reply, error))
        return false;
    const mcp::JsonValue* result = reply.IsObject() ? reply.Find("result") : nullptr;
    const mcp::JsonValue* member = result != nullptr ? result->Find(key) : nullptr;
    return member != nullptr && member->IsArray();
}

} // namespace

ME_TEST(Lifecycle, tools_list_before_initialize_is_refused)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    TransportDouble t;
    s.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})", t);
    ME_CHECK(ReplyErrorCode(t.frames.back()) == mcp::kMcpNotInitialized);
}

ME_TEST(Lifecycle, tools_call_before_initialize_is_refused_and_leaves_session_down)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    TransportDouble t;
    s.Dispatch(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"fs_list","arguments":{"path":"C:\\x"}}})",
        t);
    ME_CHECK(ReplyErrorCode(t.frames.back()) == mcp::kMcpNotInitialized);
    ME_CHECK(!s.InitializeSucceeded());
}

ME_TEST(Lifecycle, ping_is_answered_before_initialize)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    TransportDouble t;
    s.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"ping"})", t);
    ME_CHECK(ReplyIsResult(t.frames.back()));
}

ME_TEST(Lifecycle, a_supported_requested_version_is_echoed_and_proceeds)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    TransportDouble t;
    s.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05"}})", t);
    ME_CHECK(ResultString(t.frames.back(), "protocolVersion") == "2024-11-05");
    ME_CHECK(s.InitializeSucceeded());
    ME_CHECK(s.NegotiatedProtocolVersion() == "2024-11-05");

    // Tool methods flow once the handshake succeeds.
    TransportDouble t2;
    s.Dispatch(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", t2);
    ME_CHECK(ResultHasArray(t2.frames.back(), "tools"));
}

ME_TEST(Lifecycle, an_omitted_version_negotiates_the_preferred_revision)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    TransportDouble t;
    s.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})", t);
    ME_CHECK(ResultString(t.frames.back(), "protocolVersion") == mcp::kPreferredProtocolVersion);
    ME_CHECK(s.InitializeSucceeded());
}

ME_TEST(Lifecycle, an_unsupported_version_returns_preferred_and_does_not_proceed)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    TransportDouble t;
    s.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"1999-01-01"}})", t);
    // A mismatch is a RESULT carrying the server's version, not a JSON-RPC error.
    ME_CHECK(ReplyErrorCode(t.frames.back()) == 0);
    ME_CHECK(ResultString(t.frames.back(), "protocolVersion") == mcp::kPreferredProtocolVersion);
    ME_CHECK(!s.InitializeSucceeded());

    // The session does not proceed: tool methods stay refused.
    TransportDouble t2;
    s.Dispatch(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", t2);
    ME_CHECK(ReplyErrorCode(t2.frames.back()) == mcp::kMcpNotInitialized);
}

ME_TEST(Lifecycle, shutdown_drops_the_lifecycle_state_and_regates_tools)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);
    ME_CHECK(s.InitializeSucceeded() && s.IsInitialized());

    TransportDouble t;
    s.Dispatch(R"({"jsonrpc":"2.0","id":2,"method":"shutdown"})", t);
    ME_CHECK(ReplyIsResult(t.frames.back()));
    ME_CHECK(!s.InitializeSucceeded() && !s.IsInitialized());

    TransportDouble t2;
    s.Dispatch(R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})", t2);
    ME_CHECK(ReplyErrorCode(t2.frames.back()) == mcp::kMcpNotInitialized);
}
