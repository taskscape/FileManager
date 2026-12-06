// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// In-process loopback MCP server (mcp-spec.md C.6.1 transport, C.5.3 threading).
// It binds strictly to 127.0.0.1, mints a session token on Start, accepts
// loopback connections on a plug-in-owned worker thread, refuses non-loopback
// peers, and tears down cleanly on Stop and on plug-in unload. Each accepted
// connection is served by the SDK-free MCP-over-HTTP endpoint (CMcpHttpServer)
// over a socket-backed IByteChannel, against the disk backend (confined to the
// configured roots) and the FTP bridge. Each connection runs on its own worker so
// a long operation never blocks the next request -- in particular a client's
// `notifications/cancelled` (C.3.1 concurrency; PR #67 C11); a shutdown aborts any
// in-flight operation cooperatively before joining those workers (T4.6). Still
// later: the text/event-stream (GET) progress channel (C.3.1).
//
//****************************************************************************

#pragma once

// winsock2.h before windows.h's legacy winsock.h (precomp.h sets
// WIN32_LEAN_AND_MEAN, so this ordering is safe for PCH-using translation units).
#include <winsock2.h>
#include <ws2tcpip.h>

#include <memory> // the engine context + endpoint are held by unique_ptr
#include <string> // CMcpServerStartParams carries the configured text values

#include "security.h"

// The SDK-free endpoint, backends, confinement policy, and audit sink the listener
// owns per run are held by pointer so this header does not pull the engine/server
// headers into every host translation unit; listener.cpp includes them and builds
// them.
class CFileOpsWin;
class CFtpOpsBridge;           // FTP backend; marshals its own config-affine steps (T4.2)
class CMainThreadMarshaller;  // host half of the hop (message-only window)
class CMcpAuditLog;
namespace mcp
{
struct RootAllowlist;
class CMcpHttpServer;
} // namespace mcp

// A snapshot of the configuration a Start consumes (mcp-spec.md C.7). The caller
// (menu.cpp) fills it from the persisted CMcpConfig; Start copies what it needs,
// so the string lifetimes only have to span the call.
struct CMcpServerStartParams
{
    int PortMode = 0;         // 0 = ephemeral, 1 = fixed Port
    int Port = 0;             // fixed port when PortMode == 1
    std::string Roots;        // AllowRoots; empty => fail-closed (deny all disk ops)
    bool ReadBeyondRoots = false;
    bool DefaultOverwrite = false; // default for an omitted overwrite flag (C.7 DefaultOverwrite)
    std::string AuditPath;    // AuditPath; empty => the listener picks a writable default
    int AuditMaxKB = 4096;    // AuditMaxKB rotation threshold (0 => no rotation)
};

// Single loopback listener. One instance exists (global MCPServer); per C.5.3
// only one listener runs at a time. Start/Stop are driven from the main (menu)
// thread; the read-only queries (IsRunning/GetEndpoint/GetToken/GetAcceptedCount/
// GetAuditPath) are also called from the status-window UI thread (T4.5). Every
// public method serializes on an internal critical section, so the cross-thread
// reads are safe; the accept loop runs on a CThreadQueue worker so the host
// message loop is never blocked.
class CMcpServer
{
public:
    CMcpServer();
    ~CMcpServer();

    // Starts the listener: mints a fresh session token, creates the loopback
    // socket, binds 127.0.0.1 (ephemeral or the configured fixed port per
    // 'params', mcp-spec.md C.7), builds the MCP endpoint over the disk and FTP
    // backends confined to params.Roots (ReadBeyondRoots relaxes reads only) and
    // the rotating audit log, listens, and launches the accept worker. An empty
    // Roots is fail-closed, so disk operations are denied until the user configures
    // a root. Returns TRUE on success. On failure writes a short human-readable
    // reason into 'errBuf' (may be NULL) and leaves the server stopped. No-op
    // success if already running. Call on the main thread.
    BOOL Start(const CMcpServerStartParams& params, char* errBuf, int errBufSize);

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

    // Resolved audit-log path for the running server (empty when stopped), so the
    // status window tails the same file the log writes to (T4.5). Safe to call from
    // the UI thread: it copies under the listener's critical section.
    void GetAuditPath(std::wstring& out);

    // TRUE while the accept worker is inside a tool-call dispatch (T4.6). Release
    // consults this to refuse a voluntary (force==FALSE) unload while an operation
    // is in flight, rather than cut it off. Lock-free interlocked read, safe from
    // the main thread while the worker updates it.
    BOOL IsOperationInProgress();

private:
    // Accept-loop worker body (CThreadQueueStopBody). 'stopEvent' is a manual-reset
    // event signalled by KillThread so the loop exits without TerminateThread.
    static DWORD WINAPI AcceptLoopBody(void* param, HANDLE stopEvent);
    void RunAcceptLoop(HANDLE stopEvent);

    // Per-connection worker body (CThreadQueueStopBody). The accept loop hands each
    // accepted, loopback-verified socket to one of these on ConnWorkers, so a long
    // operation on one connection never blocks the accept loop from taking the next
    // connection -- which is what lets a client's `notifications/cancelled` arrive
    // and abort a running operation (PR #67 C11). 'param' is a heap ConnContext the
    // body owns and frees; 'stopEvent' is unused (the op aborts cooperatively via
    // the endpoint's RequestStop, set before ConnWorkers is joined on Stop).
    struct ConnContext; // defined in listener.cpp: one accepted connection + the server
    static DWORD WINAPI ConnWorkerBody(void* param, HANDLE stopEvent);

    // Non-blocking socket setup (socket/bind/listen/getsockname). Returns TRUE and
    // sets BoundPort on success, otherwise fills 'errBuf' and closes the socket.
    BOOL OpenListenSocket(int portMode, int port, char* errBuf, int errBufSize);
    void CloseListenSocket();

    CRITICAL_SECTION CS;        // serializes Start/Stop/queries across main + worker
    CThreadQueue Workers;       // owns the accept-loop thread (no raw CreateThread; C.5.3)
    CThreadQueue ConnWorkers;   // owns the per-connection workers (C.3.1 concurrency; PR #67 C11)
    HANDLE WorkerThread;        // handle from CThreadQueue::StartThread (NULL-test + Kill only)
    SOCKET ListenSock;          // loopback listening socket (INVALID_SOCKET when stopped)
    BOOL Running;
    BOOL WsaStarted;            // this instance owns a WSAStartup refcount while TRUE
    int BoundPort;              // actual bound TCP port (resolved for ephemeral mode)
    volatile LONG AcceptedCount;
    volatile LONG OpsInFlight;  // >0 while the worker is dispatching a request (T4.6)
    char Token[MCP_TOKEN_HEX_LEN + 1];
    std::wstring AuditFilePath; // resolved audit log the status window tails (T4.5)

    // Built on Start, destroyed on Stop after the accept worker has joined, so the
    // worker only ever touches a fully-built endpoint. Declared after the fields
    // above and in dependency order so member teardown destroys each object before
    // the ones it points at: the endpoint before the FTP bridge it calls, the bridge
    // before the marshaller its injected runner references, and the backends before
    // the policy they confine against.
    std::unique_ptr<mcp::RootAllowlist> Policy;     // confinement roots for this run
    std::unique_ptr<CFileOpsWin> FileOps;           // disk/UNC backend over Policy
    std::unique_ptr<CMainThreadMarshaller> Marshaller;  // owning-thread hop for FTP config steps (T4.2)
    std::unique_ptr<CFtpOpsBridge> FtpBridge;       // FTP backend; hops its own OpenSession/CloseSession
    std::unique_ptr<CMcpAuditLog> AuditLog;         // rotating audit sink the endpoint records to
    std::unique_ptr<mcp::CMcpHttpServer> Endpoint;  // HTTP/MCP endpoint the worker serves
};

// The one listener instance (defined in listener.cpp), driven by the menu commands.
extern CMcpServer MCPServer;
