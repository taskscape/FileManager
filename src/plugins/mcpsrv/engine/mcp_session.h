// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP session / dispatcher for the protocol engine (mcp-spec.md C.3.2). An
// McpSession is the engine's implementation of the IMcpDispatcher seam: the
// host listener hands it each inbound JSON-RPC frame and a transport to answer
// on, and the session decodes the frame, routes the method, and writes the
// reply. It owns only the lightweight lifecycle state (negotiated protocol
// version, whether `initialized` has arrived); the operation backends live
// behind the McpEngineContext seams.
//
// T0.2 scope: enough of the lifecycle to drive initialize -> initialized ->
// tools/list -> tools/call end to end. TODO(T1.2): full protocol-version
// negotiation and mismatch handling, strict pre-initialize gating, and
// capabilities beyond `tools`.
//
// Engine invariant (mcp-spec.md T0.2): standard library only (no precomp.h,
// spl_*.h, dbg.h, WinLib) and no dependence on `char` signedness.
//
//****************************************************************************

#pragma once

#include <string>

#include "jsonrpc.h"
#include "mcp_engine.h"

namespace mcp
{

// Server identity advertised during `initialize` (mcp-spec.md C.3.2).
constexpr const char* kServerName = "FileManager MCP Server";
constexpr const char* kServerVersion = "1.0.0";

// The MCP protocol revision the server implements. TODO(T1.2): maintain the
// full supported set and negotiate against the client's requested version.
constexpr const char* kDefaultProtocolVersion = "2025-06-18";

class McpSession : public IMcpDispatcher
{
public:
    explicit McpSession(const McpEngineContext& context);

    // IMcpDispatcher: decode one frame and write the reply (if any) to
    // `transport`. A notification (no id) produces no frame. Never throws.
    void Dispatch(const std::string& requestFrame, IMcpTransport& transport) override;

    // Lifecycle observers (diagnostics / tests).
    bool IsInitialized() const { return initialized_; }
    const std::string& NegotiatedProtocolVersion() const { return negotiatedVersion_; }

private:
    void HandleInitialize(const JsonRpcRequest& request, IMcpTransport& transport);
    void HandleToolsCall(const JsonRpcRequest& request, IMcpTransport& transport);

    McpEngineContext context_;
    bool initialized_ = false;
    std::string negotiatedVersion_ = kDefaultProtocolVersion;
};

} // namespace mcp
