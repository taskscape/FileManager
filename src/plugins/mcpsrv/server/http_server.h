// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP-over-HTTP endpoint for the loopback listener (mcp-spec.md C.3.1 framing,
// C.3.2 lifecycle, C.6.2 auth). It implements the transport-level concerns that
// sit above the protocol engine: read one HTTP/1.1 request, enforce the bearer
// token (HTTP 401 + JSON-RPC -32001 on a miss), bound the header and body sizes,
// correlate the request to a live MCP session via the Mcp-Session-Id header, and
// hand the raw JSON-RPC body to an McpSession. The engine owns everything below
// the body: JSON parsing, batch rejection (-32600), unknown-method/invalid-params
// errors, the initialize/initialized/ping/shutdown lifecycle, tool dispatch, and
// confinement. Tool-level failures come back as normal JSON-RPC results with
// isError:true and ride out as HTTP 200 (C.3.5); only a bad/absent token is an
// HTTP-level error.
//
// Streamable HTTP, request/response form: the client POSTs a single request
// object to /mcp and receives a single response object (application/json). The
// optional text/event-stream (GET) for server->client progress notifications is
// a later increment; a long operation still returns its final result here, only
// its intermediate progress frames are not streamed yet.
//
// Testability: all socket specifics live behind IByteChannel, so the exact same
// server logic runs against a real loopback socket (the listener wraps one) and
// against an in-memory channel in the T4 probe, with no plug-in runtime. The
// unit is SDK-free (standard library + the host-independent engine headers only)
// and builds with PrecompiledHeader=NotUsing, like the engine and the FTP bridge.
// Do not add precomp.h, winsock, or SDK includes here.
//
//****************************************************************************

#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "engine/mcp_engine.h"  // mcp::McpEngineContext
#include "engine/mcp_session.h" // mcp::McpSession

namespace mcp
{

// Byte transport for one connection. The listener backs this with a loopback
// socket; the probe backs it with an in-memory buffer. Read/Write are blocking.
struct IByteChannel
{
    virtual ~IByteChannel() = default;
    // Read up to 'len' bytes into 'buf'. Returns the count read (>0), 0 on an
    // orderly peer close, or <0 on error.
    virtual int Read(char* buf, int len) = 0;
    // Write exactly 'len' bytes. Returns true only when all were written.
    virtual bool WriteAll(const char* buf, int len) = 0;
};

// One loopback MCP-over-HTTP endpoint. It holds the session bearer token, the
// engine context (operation backends + confinement policy, all host-owned and
// outliving the server), and the live MCP sessions keyed by Mcp-Session-Id. One
// instance serves every connection; HandleConnection is safe to call from
// several connection workers at once (the session map and each session are
// guarded), so the listener never has to serialize connections itself.
class CMcpHttpServer
{
public:
    // 'token' is the current session token (CMcpServer mints it on Start); an
    // empty token makes every request fail auth (fail-closed). The context's
    // backends and policy must outlive this server.
    CMcpHttpServer(const std::string& token, const McpEngineContext& context);

    // Serve exactly one HTTP request on 'channel' and write exactly one HTTP
    // response, then return (the caller closes the connection: Connection: close).
    // Never throws. Safe to call from several connection workers at once (PR #67
    // C11): the session map and each session's dispatch are guarded, and a
    // `notifications/cancelled` frame is routed WITHOUT the per-session dispatch
    // lock so it can reach a long operation running on another connection.
    void HandleConnection(IByteChannel& channel);

    // Ask every in-flight and future operation to stop cooperatively (the listener
    // calls this as it begins shutdown, before it joins the connection workers): a
    // running tool call observes it through its transport and unwinds, so a long FTP
    // transfer cannot hold teardown hostage (PR #67 C11 / T4.6). Thread-safe;
    // one-way (there is no resume -- the server is torn down and rebuilt on restart).
    void RequestStop() { Stopping.store(true); }

    // Transport limits (mcp-spec.md C.3.1): bound the request so a hostile or
    // buggy local client cannot make the server over-allocate. The body cap also
    // bounds the JSON frame the engine then parses under its own JsonLimits.
    static const int kMaxHeaderBytes = 16 * 1024;              // request line + headers
    static const size_t kMaxBodyBytes = 1u * 1024u * 1024u;    // JSON-RPC frame (1 MiB)

private:
    // One live MCP session plus a mutex that serializes dispatch on it (a single
    // MCP session is logically single-threaded). Held by shared_ptr so an
    // in-flight dispatch keeps the session alive even if a concurrent DELETE
    // removes it from the map.
    struct SessionSlot
    {
        explicit SessionSlot(const McpEngineContext& context) : Session(context) {}
        McpSession Session;
        std::mutex Busy;
    };

    // Returns the slot for 'sessionId', creating a new one (and a fresh id in
    // 'assignedId') when 'sessionId' is empty. Returns nullptr when a non-empty
    // 'sessionId' names no live session (the caller answers 404).
    std::shared_ptr<SessionSlot> GetOrCreateSession(const std::string& sessionId,
                                                    std::string& assignedId);
    void DeleteSession(const std::string& sessionId);

    std::string Token;
    McpEngineContext Context;

    // Set by RequestStop at shutdown; read by each connection's transport so a
    // running operation aborts cooperatively (PR #67 C11 / T4.6). atomic because the
    // listener's main thread sets it while operation workers read it.
    std::atomic<bool> Stopping{false};

    std::mutex SessionsMutex;
    std::map<std::string, std::shared_ptr<SessionSlot>> Sessions;
    unsigned long long NextSessionSeq;
};

} // namespace mcp
