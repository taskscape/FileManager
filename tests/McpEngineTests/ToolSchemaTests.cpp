// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// tools/list catalogue shape and tools/call argument validation (mcp-spec.md
// C.3.3, C.3.5, T1.3). The catalogue is the single authoritative registry: every
// advertised tool must carry a name, a description, and an object inputSchema,
// and that same schema gates every tools/call -- a schema-valid call must NOT be
// rejected as -32602 (it reaches a tool result, which may itself be a backend/
// notImplemented result, fine here), a schema-invalid call MUST be rejected as
// -32602 before dispatch, and an unknown tool maps to -32601. This proves the
// schema is an enforced contract, not documentation.

#include "TestFramework.h"
#include "Doubles.h"

#include "jsonrpc.h"
#include "mcp_session.h"

#include <string>

using namespace tests;

namespace
{

// Drives one tools/call "params" body on an initialized session and returns the
// JSON-RPC error code of the reply (0 for a tool result, whatever its tool code).
int CallCode(mcp::McpSession& session, const std::string& params, int id)
{
    TransportDouble t;
    std::string frame = std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(id) +
                        R"(,"method":"tools/call","params":)" + params + "}";
    session.Dispatch(frame, t);
    return ReplyErrorCode(t.frames.back());
}

} // namespace

ME_TEST(ToolSchema, tools_list_advertises_a_wellformed_catalogue)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    TransportDouble t;
    s.Dispatch(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", t);

    mcp::JsonValue reply;
    std::string error;
    ME_CHECK(mcp::JsonParse(t.frames.back(), reply, error));
    const mcp::JsonValue* result = reply.IsObject() ? reply.Find("result") : nullptr;
    const mcp::JsonValue* tools = result != nullptr ? result->Find("tools") : nullptr;
    ME_CHECK(tools != nullptr && tools->IsArray());
    if (tools == nullptr || !tools->IsArray())
        return;

    // Every advertised tool carries name + description + an object inputSchema.
    ME_CHECK(tools->Size() >= 7); // fs_list/stat/copy/move/delete/mkdir + ftp_* (v1 set)
    bool everyToolWellformed = true;
    bool sawFsList = false;
    for (size_t i = 0; i < tools->Size(); ++i)
    {
        const mcp::JsonValue& tool = tools->At(i);
        const mcp::JsonValue* name = tool.IsObject() ? tool.Find("name") : nullptr;
        const mcp::JsonValue* desc = tool.IsObject() ? tool.Find("description") : nullptr;
        const mcp::JsonValue* schema = tool.IsObject() ? tool.Find("inputSchema") : nullptr;
        const mcp::JsonValue* schemaType = schema != nullptr ? schema->Find("type") : nullptr;
        if (name == nullptr || !name->IsString() || name->AsString().empty() || desc == nullptr ||
            !desc->IsString() || schema == nullptr || !schema->IsObject() || schemaType == nullptr ||
            !schemaType->IsString() || schemaType->AsString() != "object")
        {
            everyToolWellformed = false;
        }
        if (name != nullptr && name->IsString() && name->AsString() == "fs_list")
            sawFsList = true;
    }
    ME_CHECK(everyToolWellformed);
    ME_CHECK(sawFsList);
}

ME_TEST(ToolSchema, schema_valid_calls_are_not_rejected_as_invalid_params)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    int id = 100;
    ME_CHECK(CallCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\work"}})", id++) !=
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_stat","arguments":{"path":"C:\\work"}})", id++) !=
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_copy","arguments":{"source":"C:\\a","target":"C:\\b"}})", id++) !=
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_move","arguments":{"source":"C:\\a","target":"C:\\b"}})", id++) !=
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_delete","arguments":{"path":"C:\\a","allowDelete":true}})", id++) !=
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_mkdir","arguments":{"path":"C:\\a"}})", id++) !=
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"ftp_list_bookmarks","arguments":{}})", id++) !=
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"ftp_open","arguments":{"handle":1}})", id++) !=
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"ftp_list","arguments":{"handle":1,"remotePath":"/pub"}})", id++) !=
             mcp::kJsonRpcInvalidParams);
}

ME_TEST(ToolSchema, schema_invalid_calls_are_rejected_as_invalid_params)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    int id = 200;
    // Missing required argument.
    ME_CHECK(CallCode(s, R"({"name":"fs_list","arguments":{}})", id++) == mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_stat","arguments":{}})", id++) == mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_copy","arguments":{"source":"C:\\a"}})", id++) ==
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_move","arguments":{"target":"C:\\b"}})", id++) ==
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_mkdir","arguments":{}})", id++) == mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"ftp_open","arguments":{}})", id++) == mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"ftp_list","arguments":{"handle":1}})", id++) ==
             mcp::kJsonRpcInvalidParams);
    // Wrong value type.
    ME_CHECK(CallCode(s, R"({"name":"fs_list","arguments":{"path":123}})", id++) == mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_copy","arguments":{"source":"C:\\a","target":"C:\\b","overwrite":"yes"}})",
                      id++) == mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"fs_delete","arguments":{"path":"C:\\a","allowDelete":"true"}})", id++) ==
             mcp::kJsonRpcInvalidParams);
    // Undeclared argument.
    ME_CHECK(CallCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\w","bogus":1}})", id++) ==
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"ftp_list_bookmarks","arguments":{"foo":1}})", id++) ==
             mcp::kJsonRpcInvalidParams);
    // Out-of-range / fractional bookmark handle.
    ME_CHECK(CallCode(s, R"({"name":"ftp_open","arguments":{"handle":1.5}})", id++) ==
             mcp::kJsonRpcInvalidParams);
    ME_CHECK(CallCode(s, R"({"name":"ftp_open","arguments":{"handle":4294967296}})", id++) ==
             mcp::kJsonRpcInvalidParams);
}

ME_TEST(ToolSchema, an_unknown_tool_maps_to_method_not_found)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);
    ME_CHECK(CallCode(s, R"({"name":"fs_teleport","arguments":{}})", 300) == mcp::kJsonRpcMethodNotFound);
}
