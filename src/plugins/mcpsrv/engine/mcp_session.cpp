// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP session / dispatcher (mcp-spec.md C.3.2), declared in mcp_session.h.
// Engine invariant (T0.2): standard library only, and no dependence on `char`
// signedness.
//
//****************************************************************************

#include "mcp_session.h"

#include "tools.h"

namespace mcp
{

McpSession::McpSession(const McpEngineContext& context) : context_(context) {}

void McpSession::Dispatch(const std::string& requestFrame, IMcpTransport& transport)
{
    JsonRpcRequest request;
    int errorCode = 0;
    std::string errorMessage;
    if (!ParseJsonRpcRequest(requestFrame, request, errorCode, errorMessage))
    {
        // A frame that will not decode has no usable id; answer with a null-id
        // error frame (C.3.1/C.3.5). A parse error on what might have been a
        // notification is still reported, since we cannot tell.
        transport.Send(MakeErrorFrame(JsonValue::Null(), errorCode, errorMessage));
        return;
    }

    const std::string& method = request.method;

    // Notifications (no id) are never answered. The only one T0.2 acts on is the
    // client's `initialized`; others are accepted and ignored. TODO(T1.2): full
    // notification handling (e.g. cancellation).
    if (!request.hasId)
    {
        if (method == "notifications/initialized" || method == "initialized")
            initialized_ = true;
        return;
    }

    if (method == "initialize")
    {
        HandleInitialize(request, transport);
        return;
    }
    if (method == "ping")
    {
        transport.Send(MakeResultFrame(request.id, JsonValue::Object()));
        return;
    }
    if (method == "tools/list")
    {
        transport.Send(MakeResultFrame(request.id, BuildToolsListResult()));
        return;
    }
    if (method == "tools/call")
    {
        HandleToolsCall(request, transport);
        return;
    }
    if (method == "shutdown")
    {
        // Graceful shutdown acknowledgement; the host tears the transport down.
        initialized_ = false;
        transport.Send(MakeResultFrame(request.id, JsonValue::Object()));
        return;
    }

    transport.Send(MakeErrorFrame(request.id, kJsonRpcMethodNotFound, "unknown method: " + method));
}

void McpSession::HandleInitialize(const JsonRpcRequest& request, IMcpTransport& transport)
{
    // Echo the client's requested protocol version when it sent one; otherwise
    // advertise our default. TODO(T1.2): validate against the supported set and
    // return a mismatch without proceeding.
    if (request.params.IsObject())
    {
        const JsonValue* requested = request.params.Find("protocolVersion");
        if (requested != nullptr && requested->IsString() && !requested->AsString().empty())
            negotiatedVersion_ = requested->AsString();
    }

    JsonValue serverInfo = JsonValue::Object();
    serverInfo.Set("name", JsonValue::Str(kServerName));
    serverInfo.Set("version", JsonValue::Str(kServerVersion));

    JsonValue toolsCap = JsonValue::Object();
    toolsCap.Set("listChanged", JsonValue::Bool(false)); // v1: static catalogue (C.3.2)
    JsonValue capabilities = JsonValue::Object();
    capabilities.Set("tools", toolsCap);

    JsonValue result = JsonValue::Object();
    result.Set("protocolVersion", JsonValue::Str(negotiatedVersion_));
    result.Set("serverInfo", serverInfo);
    result.Set("capabilities", capabilities);

    transport.Send(MakeResultFrame(request.id, result));
}

void McpSession::HandleToolsCall(const JsonRpcRequest& request, IMcpTransport& transport)
{
    const JsonValue& params = request.params;
    const JsonValue* name = params.IsObject() ? params.Find("name") : nullptr;
    if (name == nullptr || !name->IsString())
    {
        transport.Send(MakeErrorFrame(request.id, kJsonRpcInvalidParams,
                                      "tools/call requires a string \"name\""));
        return;
    }

    // Arguments are optional; an omitted or null value is an empty object.
    JsonValue arguments = JsonValue::Object();
    const JsonValue* args = params.Find("arguments");
    if (args != nullptr && !args->IsNull())
        arguments = *args;

    ToolCallOutcome outcome = DispatchToolCall(name->AsString(), arguments, context_);
    if (outcome.protocolError)
    {
        transport.Send(MakeErrorFrame(request.id, outcome.errorCode, outcome.errorMessage));
        return;
    }
    transport.Send(MakeResultFrame(request.id, outcome.result));
}

} // namespace mcp
