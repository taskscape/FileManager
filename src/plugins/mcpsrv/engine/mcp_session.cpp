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

namespace
{

// Supported MCP protocol revisions, newest (preferred) first. A client's
// requested version is honored when it appears here; any other request is a
// mismatch and the handshake reports kPreferredProtocolVersion instead (C.3.2).
const char* const kSupportedProtocolVersions[] = {
    kPreferredProtocolVersion, // 2025-11-25 — the server's preferred revision
    "2025-06-18",
    "2025-03-26",
    "2024-11-05",
};

bool IsSupportedProtocolVersion(const std::string& version)
{
    for (const char* supported : kSupportedProtocolVersions)
    {
        if (version == supported)
            return true;
    }
    return false;
}

} // namespace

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

    // Notifications (no id) are never answered. `initialized` completes the
    // handshake; `cancelled` marks its target request so an in-flight operation
    // aborts cooperatively (T2.2); any other notification is accepted and ignored.
    if (!request.hasId)
    {
        if (method == "notifications/initialized" || method == "initialized")
            initialized_ = true;
        else if (method == "notifications/cancelled" || method == "cancelled")
        {
            // The target is params.requestId (MCP). Keyed on its serialized JSON
            // form so a string or numeric id matches the in-flight tools/call id
            // exactly. The operation's EngineProgress::StopRequested() observes
            // this and unwinds; a cancel that arrives before (or without) a
            // matching operation is simply remembered and later ignored.
            const JsonValue* requestId = request.params.IsObject() ? request.params.Find("requestId") : nullptr;
            if (requestId != nullptr && !requestId->IsNull())
                cancels_.RequestCancel(requestId->Serialize());
        }
        return;
    }

    // `initialize` and `ping` are always available; `shutdown` is always
    // honored. Every other method requires a completed, version-agreed
    // handshake (C.3.2 strict pre-initialize gating).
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
    if (method == "shutdown")
    {
        // Graceful shutdown (C.3.2): acknowledge, then drop the lifecycle state so
        // no further tool call proceeds; the host tears the transport down and any
        // in-flight operation observes the stop through IMcpProgress/IMcpTransport.
        initialized_ = false;
        initializeSucceeded_ = false;
        transport.Send(MakeResultFrame(request.id, JsonValue::Object()));
        return;
    }

    if (method == "tools/list" || method == "tools/call")
    {
        if (!initializeSucceeded_)
        {
            transport.Send(MakeErrorFrame(request.id, kMcpNotInitialized,
                                          "server not initialized: send a supported \"initialize\" first"));
            return;
        }
        if (method == "tools/list")
            transport.Send(MakeResultFrame(request.id, BuildToolsListResult()));
        else
            HandleToolsCall(request, transport);
        return;
    }

    transport.Send(MakeErrorFrame(request.id, kJsonRpcMethodNotFound, "unknown method: " + method));
}

void McpSession::HandleInitialize(const JsonRpcRequest& request, IMcpTransport& transport)
{
    // Negotiate the protocol version (C.3.2). A client that names a supported
    // version has it echoed and the handshake proceeds; one that names an
    // unsupported version gets our preferred version back and the handshake does
    // NOT proceed (initializeSucceeded_ stays false, so tool methods remain
    // refused until a supported re-initialize); an absent version falls back to
    // the preferred revision and proceeds.
    std::string requested;
    bool hasRequested = false;
    if (request.params.IsObject())
    {
        const JsonValue* value = request.params.Find("protocolVersion");
        if (value != nullptr && value->IsString() && !value->AsString().empty())
        {
            requested = value->AsString();
            hasRequested = true;
        }
    }

    if (!hasRequested)
    {
        negotiatedVersion_ = kPreferredProtocolVersion;
        initializeSucceeded_ = true;
    }
    else if (IsSupportedProtocolVersion(requested))
    {
        negotiatedVersion_ = requested;
        initializeSucceeded_ = true;
    }
    else
    {
        // Mismatch: report the version we support but leave the handshake
        // incomplete so the session "does not proceed" (C.3.2).
        negotiatedVersion_ = kPreferredProtocolVersion;
        initializeSucceeded_ = false;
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

    // Progress is opt-in (MCP): a client that wants notifications passes
    // params._meta.progressToken, which the engine echoes on each
    // notifications/progress. Absent, EngineProgress emits nothing but still
    // reports cancellation (T2.2). The cancellation key is this request's id.
    JsonValue progressToken; // Null unless the client supplied one
    const JsonValue* meta = params.Find("_meta");
    if (meta != nullptr && meta->IsObject())
    {
        const JsonValue* token = meta->Find("progressToken");
        if (token != nullptr && !token->IsNull())
            progressToken = *token;
    }
    const std::string idKey = request.id.Serialize();
    EngineProgress progress(transport, cancels_, idKey, progressToken);

    ToolCallOutcome outcome = DispatchToolCall(name->AsString(), arguments, context_, progress);
    // The operation has finished (success, failure, or cancel); drop its id so a
    // late cancel for it cannot linger and affect a future call that reuses the id.
    cancels_.Forget(idKey);
    if (outcome.protocolError)
    {
        transport.Send(MakeErrorFrame(request.id, outcome.errorCode, outcome.errorMessage));
        return;
    }
    transport.Send(MakeResultFrame(request.id, outcome.result));
}

} // namespace mcp
