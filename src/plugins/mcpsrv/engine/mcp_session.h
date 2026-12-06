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
// Lifecycle (mcp-spec.md C.3.2, T1.2): `initialize` negotiates the protocol
// version against the server's supported set — a supported request is honored,
// an unsupported one returns the server's preferred version and does NOT proceed
// (the handshake is left incomplete, so tool methods stay refused until a
// supported re-initialize). `initialized` completes the handshake; `ping` is always
// answered; `shutdown` drops the lifecycle state. Tool methods are gated behind
// a successful initialize. The v1 capability set is `tools` only (listChanged
// false); other capabilities are intentionally not advertised yet.
//
// Engine invariant (mcp-spec.md T0.2): standard library only (no precomp.h,
// spl_*.h, dbg.h, WinLib) and no dependence on `char` signedness.
//
//****************************************************************************

#pragma once

#include <string>

#include "jsonrpc.h"
#include "mcp_engine.h"
#include "progress.h"

namespace mcp
{

// Server identity advertised during `initialize` (mcp-spec.md C.3.2).
constexpr const char* kServerName = "FileManager MCP Server";
constexpr const char* kServerVersion = "1.0.0";

// The server's preferred MCP protocol revision: the newest it supports, echoed
// when a client sends no version and returned to a client that requested an
// unsupported one. The full supported set lives in mcp_session.cpp.
// Must be a real published revision (modelcontextprotocol.io): 2025-11-25 is the
// anniversary revision, corrected from a "2025-11-05" typo that no client would
// ever send, so a client on the current revision no longer falls back.
constexpr const char* kPreferredProtocolVersion = "2025-11-25";

class McpSession : public IMcpDispatcher
{
public:
    explicit McpSession(const McpEngineContext& context);

    // IMcpDispatcher: decode one frame and write the reply (if any) to
    // `transport`. A notification (no id) produces no frame. Never throws.
    void Dispatch(const std::string& requestFrame, IMcpTransport& transport) override;

    // Lifecycle observers (diagnostics / tests).
    bool IsInitialized() const { return initialized_; }
    // True once `initialize` has agreed a supported protocol version; tool
    // methods are refused until then (C.3.2 strict gating).
    bool InitializeSucceeded() const { return initializeSucceeded_; }
    const std::string& NegotiatedProtocolVersion() const { return negotiatedVersion_; }

private:
    void HandleInitialize(const JsonRpcRequest& request, IMcpTransport& transport);
    void HandleToolsCall(const JsonRpcRequest& request, IMcpTransport& transport);

    // In-flight ids a client has asked to cancel (notifications/cancelled). An
    // operation worker reads it through the EngineProgress this session builds
    // per tools/call; it outlives any one call so a cancel that races ahead of
    // its operation is still observed (T2.2, C.5.3).
    CancellationRegistry cancels_;

    McpEngineContext context_;
    bool initialized_ = false;
    // Set only when initialize agrees a supported version; a version mismatch
    // leaves it false so the session "does not proceed" (C.3.2).
    bool initializeSucceeded_ = false;
    std::string negotiatedVersion_ = kPreferredProtocolVersion;
};

} // namespace mcp
