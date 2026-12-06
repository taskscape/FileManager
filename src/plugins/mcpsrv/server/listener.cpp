// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Loopback MCP server listener skeleton. See listener.h for the phase scope.
// Threading model follows mcp-spec.md C.5.3: public methods run on the main
// (menu) thread; the blocking accept loop runs on a CThreadQueue worker so the
// host message loop never blocks, and the worker is stopped cooperatively
// (manual-reset stop event) and joined without TerminateThread.
//
//****************************************************************************

#include "precomp.h"

#include <functional> // the main-thread runner handed to CMarshalledFtpOps
#include <string>
#include <vector>

#include "server/listener.h"

// The SDK-free endpoint stack the listener now serves each loopback connection
// through. These headers are standard-library + engine only (no precomp/SDK), so
// including them in this PCH-using TU is safe; winsock2.h is already in via
// listener.h before any windows.h (precomp sets WIN32_LEAN_AND_MEAN).
#include "server/socket_channel.h" // mcp::CSocketByteChannel (+ mcp::CMcpHttpServer via http_server.h)
#include "server/fileops_win.h"    // CFileOpsWin
#include "server/audit.h"          // CMcpAuditLog
#include "server/main_thread_marshaller.h" // CMainThreadMarshaller (the owning-thread hop)
#include "bridge/ftpops_bridge.h"  // CFtpOpsBridge
#include "bridge/ftpops_marshalled.h" // CMarshalledFtpOps (decorator the endpoint sees)
#include "engine/path_kind.h"      // mcp::ParseRootAllowlist, mcp::RootAllowlist

// ws2_32.lib (sockets) and bcrypt.lib (CNG, via security.cpp) are also added to
// the project link inputs; the pragma keeps the dependency visible at the use site.
// shell32.lib is for SHGetKnownFolderPath (the default audit-path resolver below).
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")

namespace
{

// Resolves the audit-log path for a run. A configured path (UTF-8, from C.7
// AuditPath) is converted to wide as-is; an empty one falls back to a writable
// default under %LOCALAPPDATA%\FileManager (mcp-spec.md C.7 "profile path"), then
// to the temp directory. SHGetKnownFolderPath allocates its buffer, so a long
// profile path is handled and no fixed MAX_PATH array is introduced.
std::wstring ResolveAuditPath(const std::string& configured)
{
    if (!configured.empty())
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, configured.c_str(), -1, NULL, 0);
        if (wlen > 1)
        {
            std::wstring w(static_cast<size_t>(wlen - 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, configured.c_str(), -1, &w[0], wlen);
            return w;
        }
        // fall through to the default on a conversion failure
    }

    PWSTR known = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, NULL, &known)) && known != NULL)
    {
        std::wstring dir = std::wstring(known) + L"\\FileManager";
        CoTaskMemFree(known);
        CreateDirectoryW(dir.c_str(), NULL); // ignore ERROR_ALREADY_EXISTS
        return dir + L"\\mcp-audit.log";
    }
    if (known != NULL)
        CoTaskMemFree(known);

    std::vector<wchar_t> temp(MAX_PATH + 1); // heap buffer: no fixed MAX_PATH array
    DWORD n = GetTempPathW(static_cast<DWORD>(temp.size()), temp.data());
    if (n > 0 && n <= MAX_PATH)
        return std::wstring(temp.data(), n) + L"mcp-audit.log";
    return L"mcp-audit.log"; // last resort: the process's current directory
}

// A short, non-secret prefix of the session token for the audit log: enough to
// correlate a run's entries, never enough to authenticate (mcp-spec.md C.6.2).
std::string TokenPrefix(const char* token)
{
    std::string t = (token != NULL) ? std::string(token) : std::string();
    return t.substr(0, 8);
}

} // namespace

// The single listener instance; menu commands (menu.cpp) and Release (mcpsrv.cpp)
// drive it. Constructed at load, destroyed at unload (idempotent Stop guards both).
CMcpServer MCPServer;

CMcpServer::CMcpServer()
    : Workers("MCPServer Listener"), WorkerThread(NULL), ListenSock(INVALID_SOCKET),
      Running(FALSE), WsaStarted(FALSE), BoundPort(0), AcceptedCount(0), OpsInFlight(0)
{
    InitializeCriticalSection(&CS);
    Token[0] = 0;
}

CMcpServer::~CMcpServer()
{
    // Release() stops us during normal unload, so in that case there is nothing to
    // do here. Only if that path was somehow skipped do we fall back to Stop() to
    // avoid leaking the socket/worker; guarding on Running keeps the common case
    // free of CALL_STACK/host calls, which a global destructor must not rely on
    // once the host debug interface may be gone.
    if (Running)
        Stop(TRUE);
    DeleteCriticalSection(&CS);
}

BOOL CMcpServer::OpenListenSocket(int portMode, int port, char* errBuf, int errBufSize)
{
    // Loopback-only bind (mcp-spec.md C.6.1): INADDR_LOOPBACK, never INADDR_ANY,
    // so the port is unreachable from any non-local interface.
    sockaddr_in addr;
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // PortMode 1 = fixed configured port (C.7); otherwise ephemeral (OS picks via 0).
    unsigned short wantPort = 0;
    if (portMode == 1 && port > 0 && port <= 65535)
        wantPort = (unsigned short)port;
    addr.sin_port = htons(wantPort);

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
    {
        if (errBuf != NULL)
            _snprintf_s(errBuf, errBufSize, _TRUNCATE, "Could not create a socket (WSA error %d).", WSAGetLastError());
        return FALSE;
    }

    // Intentionally no SO_REUSEADDR: on Windows it would let another local process
    // hijack the bound loopback port, defeating the single-owner security model.
    if (bind(s, (const sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR)
    {
        int e = WSAGetLastError();
        closesocket(s);
        if (errBuf != NULL)
            _snprintf_s(errBuf, errBufSize, _TRUNCATE, "Could not bind 127.0.0.1:%u (WSA error %d).", wantPort, e);
        return FALSE;
    }

    if (listen(s, SOMAXCONN) == SOCKET_ERROR)
    {
        int e = WSAGetLastError();
        closesocket(s);
        if (errBuf != NULL)
            _snprintf_s(errBuf, errBufSize, _TRUNCATE, "Could not listen on the loopback socket (WSA error %d).", e);
        return FALSE;
    }

    // Resolve the effective port (ephemeral mode binds port 0, so the real port is
    // only known after bind) for display in Start/Status and the endpoint URL.
    sockaddr_in bound;
    int boundLen = (int)sizeof(bound);
    ZeroMemory(&bound, sizeof(bound));
    if (getsockname(s, (sockaddr*)&bound, &boundLen) == SOCKET_ERROR)
    {
        int e = WSAGetLastError();
        closesocket(s);
        if (errBuf != NULL)
            _snprintf_s(errBuf, errBufSize, _TRUNCATE, "Could not read the bound port (WSA error %d).", e);
        return FALSE;
    }

    BoundPort = (int)ntohs(bound.sin_port);
    ListenSock = s;
    return TRUE;
}

void CMcpServer::CloseListenSocket()
{
    if (ListenSock != INVALID_SOCKET)
    {
        closesocket(ListenSock);
        ListenSock = INVALID_SOCKET;
    }
    BoundPort = 0;
}

BOOL CMcpServer::Start(const CMcpServerStartParams& params, char* errBuf, int errBufSize)
{
    CALL_STACK_MESSAGE3("CMcpServer::Start(%d, %d, ,)", params.PortMode, params.Port);
    if (errBuf != NULL && errBufSize > 0)
        errBuf[0] = 0;

    EnterCriticalSection(&CS);

    // Single-instance (C.5.3): a second Start is a success no-op; the caller
    // focuses/reports the existing endpoint instead of binding twice.
    if (Running)
    {
        LeaveCriticalSection(&CS);
        return TRUE;
    }

    // Mint the session token first: fail closed if CNG cannot produce one, so the
    // listener never comes up without a valid credential (C.6.2).
    if (!McpMintSessionToken(Token, sizeof(Token)))
    {
        Token[0] = 0;
        if (errBuf != NULL)
            _snprintf_s(errBuf, errBufSize, _TRUNCATE, "Could not generate a session token.");
        LeaveCriticalSection(&CS);
        return FALSE;
    }

    if (!WsaStarted)
    {
        WSADATA wsaData;
        int r = WSAStartup(MAKEWORD(2, 2), &wsaData);
        if (r != 0)
        {
            SecureZeroMemory(Token, sizeof(Token));
            Token[0] = 0;
            if (errBuf != NULL)
                _snprintf_s(errBuf, errBufSize, _TRUNCATE, "Winsock initialization failed (error %d).", r);
            LeaveCriticalSection(&CS);
            return FALSE;
        }
        WsaStarted = TRUE;
    }

    if (!OpenListenSocket(params.PortMode, params.Port, errBuf, errBufSize))
    {
        WSACleanup();
        WsaStarted = FALSE;
        SecureZeroMemory(Token, sizeof(Token));
        Token[0] = 0;
        LeaveCriticalSection(&CS);
        return FALSE;
    }

    AcceptedCount = 0;

    // Build the MCP endpoint this run will serve BEFORE launching the worker, so
    // the accept loop only ever touches a fully-constructed endpoint. The policy
    // is parsed from the configured roots (empty => fail-closed); the backends,
    // policy, and audit sink are owned here and outlive the endpoint that points at
    // them. The audit log records only the token PREFIX, never the token itself
    // (C.6.2/C.6.4); the engine redacts any URL userinfo before it reaches Record.
    Policy = std::make_unique<mcp::RootAllowlist>(
        mcp::ParseRootAllowlist(params.Roots, params.ReadBeyondRoots));
    FileOps = std::make_unique<CFileOpsWin>(*Policy);
    // FTP state (bookmark config, and later the socket pump) is owned by this main
    // thread, but the endpoint calls IFtpOps on the accept worker. So the real
    // bridge is only ever invoked through a main-thread hop: the marshaller owns a
    // message-only window created here on the main thread, and the decorator the
    // endpoint sees forwards every FTP call across it (mcp-spec.md C.4 / T4.2). If
    // the hop window cannot be created the decorator simply yields "ftpUnavailable",
    // so disk operations still come up normally.
    Marshaller = std::make_unique<CMainThreadMarshaller>(DLLInstance);
    FtpBridge = std::make_unique<CFtpOpsBridge>();
    CMainThreadMarshaller* marshaller = Marshaller.get();
    const unsigned int ftpHopTimeoutMs = 15000; // bounded hop; shutdown returns false, never hangs
    FtpOps = std::make_unique<CMarshalledFtpOps>(
        *FtpBridge, [marshaller, ftpHopTimeoutMs](const std::function<void()>& fn) {
            return marshaller->Run(fn, ftpHopTimeoutMs);
        });
    const unsigned long long auditMaxBytes =
        (params.AuditMaxKB > 0) ? static_cast<unsigned long long>(params.AuditMaxKB) * 1024ull : 0ull;
    // Resolve once and remember it, so the status window can tail the very file the
    // log writes to (T4.5), not re-derive a path that might differ.
    AuditFilePath = ResolveAuditPath(params.AuditPath);
    AuditLog = std::make_unique<CMcpAuditLog>(AuditFilePath, auditMaxBytes,
                                              TokenPrefix(Token));

    mcp::McpEngineContext endpointContext;
    endpointContext.fileOps = FileOps.get();
    endpointContext.ftpOps = FtpOps.get();
    endpointContext.audit = AuditLog.get();
    endpointContext.policy = Policy.get();
    // Server default for an omitted overwrite flag (C.7); the guard still requires
    // the effective flag true to replace an existing target.
    endpointContext.defaultOverwrite = params.DefaultOverwrite;
    // Scratch directory for bounded ftp<->ftp staging (T3.3). The engine is
    // std-lib only and never calls Win32, so the host resolves the process temp
    // directory for it; an ftp->ftp transfer stages one file here and removes it.
    // Encode it as UTF-8 to match the automation ABI's path encoding (so the ftp
    // transfer legs and the engine's std::filesystem cleanup agree even for a
    // non-ASCII temp path). If it cannot be resolved, tempDir stays empty and the
    // engine disables ftp->ftp rather than staging in an unexpected place.
    DWORD tempNeedW = GetTempPathW(0, NULL); // required length incl. terminator; no fixed MAX_PATH buffer
    if (tempNeedW > 0)
    {
        std::wstring tempPathW(tempNeedW, L'\0');
        DWORD tempGotW = GetTempPathW(tempNeedW, &tempPathW[0]);
        if (tempGotW > 0 && tempGotW < tempNeedW)
        {
            int need = WideCharToMultiByte(CP_UTF8, 0, tempPathW.c_str(), static_cast<int>(tempGotW), NULL, 0, NULL, NULL);
            if (need > 0)
            {
                std::string utf8(static_cast<size_t>(need), '\0');
                WideCharToMultiByte(CP_UTF8, 0, tempPathW.c_str(), static_cast<int>(tempGotW), &utf8[0], need, NULL, NULL);
                endpointContext.tempDir = std::move(utf8); // keeps the trailing separator
            }
        }
    }
    Endpoint = std::make_unique<mcp::CMcpHttpServer>(std::string(Token), endpointContext);

    // Launch the accept loop on a CThreadQueue worker (no raw CreateThread; C.5.3).
    WorkerThread = Workers.StartThread(AcceptLoopBody, this);
    if (WorkerThread == NULL)
    {
        Endpoint.reset();
        AuditLog.reset();
        FtpOps.reset();       // decorator first: it references the marshaller + bridge below
        Marshaller.reset();
        FtpBridge.reset();
        FileOps.reset();
        Policy.reset();
        CloseListenSocket();
        WSACleanup();
        WsaStarted = FALSE;
        SecureZeroMemory(Token, sizeof(Token));
        Token[0] = 0;
        AuditFilePath.clear(); // never left dangling after a failed Start (T4.5)
        if (errBuf != NULL)
            _snprintf_s(errBuf, errBufSize, _TRUNCATE, "Could not start the listener thread.");
        LeaveCriticalSection(&CS);
        return FALSE;
    }

    Running = TRUE;
    LeaveCriticalSection(&CS);
    return TRUE;
}

void CMcpServer::Stop(BOOL force)
{
    CALL_STACK_MESSAGE2("CMcpServer::Stop(%d)", force);
    // 'force' is reserved for the Release/critical-shutdown contract (C.5.3 #5).
    // The skeleton has only the accept worker, which always stops promptly via the
    // cooperative stop event, so forced operation-abort (CThreadQueue::KillAll)
    // is not needed until long-running operations exist (T4.6).
    (void)force;

    EnterCriticalSection(&CS);
    if (!Running)
    {
        LeaveCriticalSection(&CS);
        return;
    }
    // Report stopped immediately and hand off the worker handle, then release the
    // lock before the blocking join so no query stalls behind it (the worker never
    // takes CS, so there is no lock-ordering hazard either way).
    Running = FALSE;
    HANDLE worker = WorkerThread;
    WorkerThread = NULL;
    LeaveCriticalSection(&CS);

    if (worker != NULL)
        Workers.KillThread(worker); // signals the stop event, then safe-joins (no TerminateThread)

    EnterCriticalSection(&CS);
    // The worker has fully exited (KillThread joined it), so the accept loop no
    // longer touches the endpoint; tear it down before the backends/policy/audit
    // sink it points at (reverse of the build order in Start). The marshalling
    // decorator is released before the marshaller and real bridge it references,
    // and the marshaller's window is destroyed here on the main thread that created
    // it. Because the worker is already joined, no in-flight hop can target the
    // window as it is destroyed.
    Endpoint.reset();
    AuditLog.reset();
    // Releasing the bridge drops its lazily-resolved IFTPAutomation pointer; the
    // bridge holds no open FTP session or credential of its own (sessions, when the
    // headless C.4.3 operations land, are owned and closed by the FTP plug-in), so
    // there is no FTP session to close here beyond letting the pointer go (T4.6).
    FtpOps.reset();
    Marshaller.reset();
    FtpBridge.reset();
    FileOps.reset();
    Policy.reset();
    CloseListenSocket();
    if (WsaStarted)
    {
        WSACleanup();
        WsaStarted = FALSE;
    }
    // The session token dies with the server (C.6.2); clear it from memory.
    SecureZeroMemory(Token, sizeof(Token));
    Token[0] = 0;
    AcceptedCount = 0;
    OpsInFlight = 0; // the worker has joined, so no dispatch can be in flight (T4.6)
    AuditFilePath.clear(); // no file to tail once stopped (T4.5)
    LeaveCriticalSection(&CS);
}

BOOL CMcpServer::IsRunning()
{
    EnterCriticalSection(&CS);
    BOOL r = Running;
    LeaveCriticalSection(&CS);
    return r;
}

void CMcpServer::GetEndpoint(char* buf, int bufSize)
{
    if (buf == NULL || bufSize <= 0)
        return;
    EnterCriticalSection(&CS);
    // Loopback host is fixed; only the port varies (C.6.1).
    _snprintf_s(buf, bufSize, _TRUNCATE, "http://127.0.0.1:%d", BoundPort);
    LeaveCriticalSection(&CS);
}

void CMcpServer::GetToken(char* buf, int bufSize)
{
    if (buf == NULL || bufSize <= 0)
        return;
    EnterCriticalSection(&CS);
    lstrcpynA(buf, Token, bufSize);
    LeaveCriticalSection(&CS);
}

unsigned CMcpServer::GetAcceptedCount()
{
    // Interlocked counter; a plain read is sufficient for a diagnostics display.
    return (unsigned)AcceptedCount;
}

void CMcpServer::GetAuditPath(std::wstring& out)
{
    // The resolved log file the status window tails (T4.5); empty when stopped.
    // Copied under the lock so a concurrent Stop cannot free it mid-read.
    EnterCriticalSection(&CS);
    out = AuditFilePath;
    LeaveCriticalSection(&CS);
}

BOOL CMcpServer::IsOperationInProgress()
{
    // Lock-free read of the worker-maintained counter (T4.6): no CS, so this never
    // blocks behind an in-flight dispatch that holds work but not the lock.
    return InterlockedCompareExchange(&OpsInFlight, 0, 0) > 0;
}

DWORD WINAPI CMcpServer::AcceptLoopBody(void* param, HANDLE stopEvent)
{
    ((CMcpServer*)param)->RunAcceptLoop(stopEvent);
    return 0;
}

void CMcpServer::RunAcceptLoop(HANDLE stopEvent)
{
    CALL_STACK_MESSAGE1("CMcpServer::RunAcceptLoop()");

    // Wait on the stop event and socket readiness together so shutdown is prompt
    // and there is never an unbounded, non-stop-aware wait (mcp-spec.md C.6.5).
    WSAEVENT acceptEvent = WSACreateEvent();
    if (acceptEvent == WSA_INVALID_EVENT)
        return;
    // WSAEventSelect(FD_ACCEPT) also switches the listening socket to non-blocking.
    if (WSAEventSelect(ListenSock, acceptEvent, FD_ACCEPT) == SOCKET_ERROR)
    {
        WSACloseEvent(acceptEvent);
        return;
    }

    HANDLE waits[2];
    waits[0] = stopEvent;
    waits[1] = (HANDLE)acceptEvent;

    for (;;)
    {
        DWORD w = WSAWaitForMultipleEvents(2, waits, FALSE, WSA_INFINITE, FALSE);
        if (w == WSA_WAIT_EVENT_0) // stop requested
            break;
        if (w != WSA_WAIT_EVENT_0 + 1) // WSA_WAIT_FAILED or anything unexpected
            break;

        WSANETWORKEVENTS netEvents;
        if (WSAEnumNetworkEvents(ListenSock, acceptEvent, &netEvents) == SOCKET_ERROR)
            break;
        if ((netEvents.lNetworkEvents & FD_ACCEPT) == 0)
            continue;

        // FD_ACCEPT is edge-triggered, so drain every connection queued since the
        // last signal; re-check the stop event so an accept flood cannot delay stop.
        for (;;)
        {
            if (WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0)
                break;

            sockaddr_storage peer;
            int peerLen = (int)sizeof(peer);
            SOCKET client = accept(ListenSock, (sockaddr*)&peer, &peerLen);
            if (client == INVALID_SOCKET)
                break; // WSAEWOULDBLOCK: no more pending connections

            // Loopback-only enforcement (C.6.1): refuse any non-loopback peer at once.
            if (!McpIsLoopbackSockAddr((sockaddr*)&peer, peerLen))
            {
                closesocket(client);
                continue;
            }

            InterlockedIncrement(&AcceptedCount);

            // The listening socket is non-blocking (WSAEventSelect above put it in
            // FD_ACCEPT mode for the stop-aware accept wait), and accept() returns a
            // socket that INHERITS that non-blocking attribute. HandleConnection does
            // ordinary blocking recv/send bounded by the SO_RCVTIMEO set below -- but
            // SO_RCVTIMEO has no effect on a non-blocking socket, where recv instead
            // fails immediately with WSAEWOULDBLOCK whenever no data is buffered yet.
            // That races a perfectly well-formed request whose bytes have not quite
            // landed into a spurious -1 read, which the channel reports as a broken
            // request and the endpoint answers with a bogus 400. Restore blocking mode
            // on the accepted socket (clearing any inherited event-select association
            // first, which FIONBIO requires) so the receive timeout governs instead.
            WSAEventSelect(client, NULL, 0);
            u_long blockingMode = 0;
            ioctlsocket(client, FIONBIO, &blockingMode);

            // Serve exactly one MCP-over-HTTP request on this loopback connection
            // through the shared endpoint, then close it (the endpoint sends
            // Connection: close). A receive timeout bounds a client that connects
            // and then stalls mid-request so it cannot pin this worker; it does not
            // bound a legitimate long operation, which runs inside dispatch after
            // the body is read.
            //
            // Connections are served synchronously on this one accept worker for
            // now: a single trusted local client issues one request at a time.
            // Per-connection workers and the text/event-stream (GET) progress
            // channel are a later increment (mcp-spec.md C.3.1, C.5.3).
            DWORD rcvTimeoutMs = 15000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeoutMs,
                       sizeof(rcvTimeoutMs));
            // Bound send() with the same policy: a client that stalls while reading
            // the response would otherwise keep the TCP window full and pin this
            // worker in WriteAll forever. On timeout send fails with WSAETIMEDOUT,
            // which WriteAll already reports as a dropped connection -- the same
            // stalled-peer guarantee SO_RCVTIMEO gives recv.
            DWORD sndTimeoutMs = 15000;
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sndTimeoutMs,
                       sizeof(sndTimeoutMs));
            if (Endpoint != NULL)
            {
                mcp::CSocketByteChannel channel(client);
                // Mark the request in flight for the whole dispatch so a voluntary
                // (force==FALSE) unload defers to it rather than cutting it off
                // (T4.6). HandleConnection reports failures by status, never by
                // throwing, so the paired decrement always runs.
                InterlockedIncrement(&OpsInFlight);
                Endpoint->HandleConnection(channel);
                InterlockedDecrement(&OpsInFlight);
            }
            // Graceful close so the loopback client is guaranteed to receive the
            // complete response and a clean FIN: half-close the send side, then
            // briefly drain the peer's FIN / any trailing bytes before the hard
            // close. Calling closesocket() while the socket still holds unread
            // inbound data makes Windows abort the connection with an RST, which a
            // conformant HTTP client surfaces as a lost response / "connection reset"
            // instead of the real status line. A bounded drain keeps a client that
            // fails to close after Connection: close from pinning this worker.
            shutdown(client, SD_SEND);
            DWORD drainTimeoutMs = 2000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&drainTimeoutMs,
                       sizeof(drainTimeoutMs));
            char drain[512];
            while (recv(client, drain, (int)sizeof(drain), 0) > 0)
            {
                // Discard: after Connection: close we expect only the peer's FIN.
            }
            closesocket(client);
        }
    }

    WSACloseEvent(acceptEvent);
}
