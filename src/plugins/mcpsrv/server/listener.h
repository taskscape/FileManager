// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// In-process loopback MCP server skeleton (mcp-spec.md C.6.1 transport,
// C.5.3 threading). This phase stands up the listener lifecycle only: it binds
// strictly to 127.0.0.1, mints a session token on Start, accepts loopback
// connections on a plug-in-owned worker thread, refuses non-loopback peers, and
// tears down cleanly on Stop and on plug-in unload. HTTP/1.1 + SSE framing and
// MCP tool dispatch are deliberately NOT here yet (later phases: C.3, C.2.3).
//
//****************************************************************************

#pragma once

// winsock2.h before windows.h's legacy winsock.h (precomp.h sets
// WIN32_LEAN_AND_MEAN, so this ordering is safe for PCH-using translation units).
#include <winsock2.h>
#include <ws2tcpip.h>

#include "security.h"

// Single loopback listener. One instance exists (global MCPServer); per C.5.3
// only one listener runs at a time. All public methods are called on the main
// (menu) thread and serialize on an internal critical section; the accept loop
// runs on a CThreadQueue worker so the host message loop is never blocked.
class CMcpServer
{
public:
    CMcpServer();
    ~CMcpServer();

    // Starts the listener: mints a fresh session token, creates the loopback
    // socket, binds 127.0.0.1 (ephemeral or the configured fixed port per
    // 'portMode'/'port', mcp-spec.md C.7), listens, and launches the accept
    // worker. Returns TRUE on success. On failure writes a short human-readable
    // reason into 'errBuf' (may be NULL) and leaves the server stopped.
    // No-op success if already running. Call on the main thread.
    BOOL Start(int portMode, int port, char* errBuf, int errBufSize);

    // Stops the listener: cooperatively signals and joins the accept worker,
    // closes the socket, and clears the session token. Safe to call when already
    // stopped. 'force' is accepted for the Release/critical-shutdown path; the
    // skeleton's single accept worker always stops promptly either way.
    void Stop(BOOL force);

    BOOL IsRunning();

    // Copies "http://127.0.0.1:<port>" of the running endpoint into 'buf'.
    void GetEndpoint(char* buf, int bufSize);

    // Copies the current session token (empty when stopped). The token is a local
    // secret the user hands to their MCP client; it is never persisted (C.7) and
    // never written to logs in full (C.6.2/C.6.4).
    void GetToken(char* buf, int bufSize);

    // Number of loopback connections accepted since Start (diagnostics for the
    // status view; wraps with the process, never persisted).
    unsigned GetAcceptedCount();

private:
    // Accept-loop worker body (CThreadQueueStopBody). 'stopEvent' is a manual-reset
    // event signalled by KillThread so the loop exits without TerminateThread.
    static DWORD WINAPI AcceptLoopBody(void* param, HANDLE stopEvent);
    void RunAcceptLoop(HANDLE stopEvent);

    // Non-blocking socket setup (socket/bind/listen/getsockname). Returns TRUE and
    // sets BoundPort on success, otherwise fills 'errBuf' and closes the socket.
    BOOL OpenListenSocket(int portMode, int port, char* errBuf, int errBufSize);
    void CloseListenSocket();

    CRITICAL_SECTION CS;        // serializes Start/Stop/queries across main + worker
    CThreadQueue Workers;       // owns the accept-loop thread (no raw CreateThread; C.5.3)
    HANDLE WorkerThread;        // handle from CThreadQueue::StartThread (NULL-test + Kill only)
    SOCKET ListenSock;          // loopback listening socket (INVALID_SOCKET when stopped)
    BOOL Running;
    BOOL WsaStarted;            // this instance owns a WSAStartup refcount while TRUE
    int BoundPort;              // actual bound TCP port (resolved for ephemeral mode)
    volatile LONG AcceptedCount;
    char Token[MCP_TOKEN_HEX_LEN + 1];
};

// The one listener instance (defined in listener.cpp), driven by the menu commands.
extern CMcpServer MCPServer;
