// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Private FTP automation interface exported by ftp.spl (mcp-spec.md C.4).
//
// This is NOT part of the published Salamander SDK: it is a private, versioned,
// in-process C++ contract consumed only by first-party plug-ins (the MCP Server
// plug-in in particular). It lets a first-party consumer drive the FTP plug-in
// without the FTP plug-in exposing its bookmark list or stored credentials
// through the public SDK. v1 was the T0.4 version-reporting spike; v2 (T3.1)
// appends bookmark enumeration (C.4.2); v3 (T3.1) appends headless operations
// (C.4.3: session open/close, list, download, upload, delete, make-dir), which
// drive the FTP operation engine (operats*.cpp) with no UI.
//
//****************************************************************************

#pragma once

// The contract is in-process and Windows-only: it needs WINAPI (__stdcall).
// Pull <windows.h> only when a translation unit has not already provided it, so
// this header stays usable standalone (e.g. from the T0.4 proof harness) yet is
// a no-op after a plug-in's precomp.h.
#ifndef WINAPI
#include <windows.h>
#endif

// === Interface identity and versioning (mcp-spec.md C.4.1) ===
//
// ABI-FREEZE INVARIANT: IFTPAutomation is shared between two SEPARATELY BUILT
// DLLs (ftp.spl and a first-party consumer such as mcpsrv.spl), so it must stay
// binary-compatible across independent builds. New methods are only ever
// APPENDED to the end of the vtable; existing methods are NEVER reordered,
// removed, or changed in signature. Bump FTP_AUTOMATION_VERSION_CURRENT in the
// same commit that appends a method. A consumer built for an older version then
// keeps working against a newer ftp.spl (its methods are a prefix of the newer
// vtable), and a consumer built for a newer version is rejected cleanly by an
// older ftp.spl (see GetFTPAutomationInterface).

// v1 is the T0.4 spike surface: a single version-reporting method.
#define FTP_AUTOMATION_VERSION_1 1

// v2 (T3.1) appends bookmark enumeration (mcp-spec.md C.4.2): EnumBookmarks and
// ResolveBookmark, plus the FTPBookmarkInfo record they fill.
#define FTP_AUTOMATION_VERSION_2 2

// v3 (T3.1) appends headless operations (mcp-spec.md C.4.3): OpenSession /
// CloseSession plus List, Download, Upload, Delete and MakeDir, together with the
// FTPAutoResult status codes, the FTP_AUTO_FLAG_* operation flags, and the two
// consumer-implemented callback interfaces (IFTPAutoProgress, IFTPListSink).
#define FTP_AUTOMATION_VERSION_3 3

// The highest interface version THIS build of ftp.spl implements. It is the
// consumer's promise of which methods are safe to call (see GetInterfaceVersion).
// The v3 vtable slots and types below were frozen ahead of the bump so the engine
// wiring could land and be validated method-by-method; CURRENT is raised to
// FTP_AUTOMATION_VERSION_3 here so each v3 method can be exercised live on this
// branch as it is wired. A v3 method not yet wired still returns
// ftpAutoNotImplemented until its commit lands. This is safe because the whole
// Phase-3 branch does NOT ship until every v3 method is functional (one final PR):
// no RELEASED consumer ever sees a partial v3 interface.
#define FTP_AUTOMATION_VERSION_CURRENT FTP_AUTOMATION_VERSION_3

// === Bookmark descriptor (mcp-spec.md C.4.2) ===
//
// A privacy-filtered, value-only view of one FTP bookmark that EnumBookmarks /
// ResolveBookmark hand back across the DLL boundary. It carries ONLY the
// non-secret, descriptive fields; it deliberately has NO field able to hold a
// password, encrypted or decrypted, so a stored credential can never cross the
// automation boundary (C.4.2). All strings are fixed-size, NUL-terminated, and
// written into the caller's own buffer, so nothing in it outlives the call or
// depends on the FTP plug-in's allocator.
//
// ABI-FREEZE: this struct is shared between separately built DLLs together with
// IFTPAutomation. Only ever APPEND fields at the end, in the same commit that
// bumps FTP_AUTOMATION_VERSION_CURRENT; never reorder, resize, or remove a
// field, and never add a password field. The char-array sizes are frozen and
// chosen to exceed the FTP plug-in's current maxima (bookmark name 101, host
// 201, user 101) with headroom; an over-long value is truncated on copy.
struct FTPBookmarkInfo
{
    int handle;       // 1-based, stable within a session; 0 is never a valid handle
    char name[128];   // bookmark display name (CFTPServer::ItemName)
    char host[256];   // host or IP (CFTPServer::Address)
    int port;         // control-connection TCP port
    char user[128];   // login user; "anonymous" for an anonymous bookmark
    int protocol;     // 0 = plain FTP, 1 = FTPS (explicit TLS on the control connection)
    int savePassword; // 1 = a headless (non-interactive) open is possible (anonymous,
                      // or a password is stored); 0 = the login needs the user. Derived
                      // from the PRESENCE of a stored password, never from its value.
};

// === v3 status codes (mcp-spec.md C.4.3) ===
//
// Every v3 method returns one of these as an int. The set is ABI-frozen: only
// ever APPEND new codes at the end (before ftpAutoResultCount), never renumber,
// so a consumer built against an older list still reads every code it knows.
// None of these, and no error text a v3 method produces, ever carries a
// password or other decrypted secret -- credentials never leave the plug-in.
enum FTPAutoResult
{
    ftpAutoOK = 0,              // the operation completed in full
    ftpAutoPartial,            // finished, but some items were skipped or failed (not all transferred)
    ftpAutoInteractiveRequired, // the login (or password decryption) needs the user; NOTHING was sent to the server
    ftpAutoAuthFailed,         // the server rejected the credentials
    ftpAutoConnectFailed,      // could not establish the control connection (DNS, TCP, or TLS handshake)
    ftpAutoAccessDenied,       // the server refused the request for lack of permission
    ftpAutoNotFound,           // the remote path does not exist
    ftpAutoAlreadyExists,      // the target already exists and no overwrite/already-made semantics applied
    ftpAutoLocalIOError,       // a local file or directory operation failed
    ftpAutoTimeout,            // an overall or no-progress deadline elapsed before completion
    ftpAutoCancelled,          // IFTPAutoProgress::StopRequested() asked the operation to stop
    ftpAutoProtocolError,      // the server behaved in a way the engine could not parse or does not support
    ftpAutoInvalidArg,         // a bad session handle, NULL buffer, or malformed path
    ftpAutoNotImplemented,     // the method exists in the vtable but is not wired in this build (see VERSION_CURRENT)
    ftpAutoInternalError,      // an unexpected engine or allocation failure
    ftpAutoResultCount         // not a status: the count of codes defined by THIS build; keep last
};

// === v3 operation flags (mcp-spec.md C.4.3) ===
//
// Bit flags OR-ed into the 'flags' argument of Download / Upload / Delete. The
// guard bits (OVERWRITE, RECURSIVE) mirror the MCP tool's own guarded-destructive
// contract: the consumer only sets them once its caller has explicitly opted in,
// so the engine never overwrites or recurses by default. ABI-frozen: append new
// bits only; never reuse a bit's meaning.
#define FTP_AUTO_FLAG_OVERWRITE 0x0001 // Download/Upload: replace an existing target file
#define FTP_AUTO_FLAG_RESUME 0x0002    // Download: resume into an existing partial local file instead of failing
#define FTP_AUTO_FLAG_RECURSIVE 0x0004 // Delete: descend into and remove a non-empty directory

// === v3 callback interfaces (mcp-spec.md C.4.3) ===
//
// Implemented by the CONSUMER (the mcpsrv bridge) and passed into v3 methods.
// They are plain abstract structs, so -- exactly like IFTPAutomation -- they are
// a binary contract between two separately built DLLs: their method sets are
// ABI-frozen and only ever grow by appended methods. The FTP plug-in calls them
// from its OWN threads (the operation driver and the socket/worker threads), so a
// consumer implementation MUST be thread-safe and MUST NOT block or re-enter the
// automation interface.
struct IFTPAutoProgress
{
    // Polled frequently while an operation runs. Returning true asks the engine to
    // stop cooperatively; the operation then unwinds and its method returns
    // ftpAutoCancelled. Must be cheap and non-blocking.
    virtual bool WINAPI StopRequested() = 0;

    // Advisory byte progress for the transfer in flight. 'total' is 0 when the
    // size is unknown (e.g. the server reported no SIZE); 'done' never exceeds a
    // known 'total'. Purely informational -- the engine does not act on it.
    virtual void WINAPI OnProgress(unsigned __int64 done, unsigned __int64 total) = 0;
};

struct IFTPListSink
{
    // Called once per direct child of the listed directory, on the thread that
    // called List(), before List() returns. 'nameUtf8' is the entry's own name
    // (no path), UTF-8, NUL-terminated, valid only for the duration of the call.
    // 'size' is the byte size, or -1 when unknown (a directory, or a server that
    // omits it). 'modifiedUnixTime' is seconds since the Unix epoch in UTC, or 0
    // when the server did not supply a usable timestamp.
    virtual void WINAPI AddEntry(const char* nameUtf8, bool isDir,
                                 __int64 size, __int64 modifiedUnixTime) = 0;
};

struct IFTPAutomation
{
    // v1 (frozen) -- reports the interface version actually implemented by this
    // ftp.spl build. Because methods are only appended, this value is always
    // <= the version the consumer requested, and it tells the consumer which
    // methods are safe to call. Must not require full plug-in initialization,
    // so a consumer can negotiate the version immediately after ftp.spl loads.
    virtual int WINAPI GetInterfaceVersion() = 0;

    // --- APPEND v2+ methods strictly BELOW this line; never insert above it. ---

    // v2 (frozen) -- bookmark enumeration (mcp-spec.md C.4.2). Unlike
    // GetInterfaceVersion these read the plug-in's live bookmark configuration,
    // so they require the plug-in to be loaded and MUST be called on the
    // config-owning (main) thread; the consumer is responsible for marshalling
    // (T4.2). Neither returns, logs, or otherwise exposes the stored password:
    // only FTPBookmarkInfo::savePassword, derived from its presence, crosses.
    //
    // EnumBookmarks fills up to 'bufCount' records into 'buf' and returns the
    // TOTAL number of bookmarks (so a caller whose buffer was too small can
    // detect truncation and retry); pass buf==NULL to query the count only.
    virtual int WINAPI EnumBookmarks(FTPBookmarkInfo* buf, int bufCount) = 0;

    // ResolveBookmark fills 'out' for the bookmark identified by 'handle' (as
    // returned in FTPBookmarkInfo::handle) and returns true; an unknown handle
    // yields false and leaves no partial result the caller would act on.
    virtual bool WINAPI ResolveBookmark(int handle, FTPBookmarkInfo* out) = 0;

    // --- APPEND v3+ methods strictly BELOW this line; never insert above it. ---
    //
    // v3 (mcp-spec.md C.4.3) -- headless FTP operations driving operats*.cpp with
    // no UI. All paths crossing this boundary are UTF-8, NUL-terminated; the
    // consumer converts to/from the MCP JSON encoding. All v3 methods return an
    // FTPAutoResult as int. Credentials never cross: a session resolves and holds
    // the decrypted password inside the plug-in only, and no result or error text
    // reflects it.
    //
    // THREADING (differs by method, because the engine's parts differ):
    //  - OpenSession / CloseSession read the plug-in's bookmark config and so MUST
    //    run on the config-owning (main) thread, like the v2 methods; the consumer
    //    marshals. They do NO network I/O and NEVER prompt: if the stored password
    //    cannot be decrypted without the user, OpenSession returns
    //    ftpAutoInteractiveRequired rather than showing UI.
    //  - List / Download / Upload / Delete / MakeDir run the operation engine on
    //    the plug-in's own worker/socket threads and BLOCK the calling thread until
    //    the operation finishes. They MUST therefore be called on a background
    //    thread, NEVER the main thread (which would freeze the UI). They do not
    //    touch the bookmark config; everything they need was captured at
    //    OpenSession into the session.

    // Resolve the bookmark 'handle' (an FTPBookmarkInfo::handle) into a session:
    // capture its connection parameters and decrypt its stored password in place,
    // non-interactively. On success writes a session id (> 0) to '*sessionOut' and
    // returns ftpAutoOK; the session owns 'progress' (used for cooperative
    // cancellation of this session's operations) until CloseSession. Returns
    // ftpAutoInteractiveRequired if the password needs the user, ftpAutoInvalidArg
    // for a bad handle or NULL 'sessionOut'. No connection is opened here; the
    // first operation connects.
    virtual int WINAPI OpenSession(int handle, IFTPAutoProgress* progress, int* sessionOut) = 0;

    // List the direct children of the remote directory 'remotePathUtf8' on
    // 'session', delivering each via 'sink' before returning. ftpAutoOK on a
    // complete listing (including an empty directory), ftpAutoNotFound /
    // ftpAutoAccessDenied / ftpAutoConnectFailed / ftpAutoAuthFailed as the server
    // dictates, ftpAutoCancelled if the session's progress asked to stop.
    virtual int WINAPI List(int session, const char* remotePathUtf8, IFTPListSink* sink) = 0;

    // Download the remote file 'remotePathUtf8' to the local path 'localPathUtf8'
    // (a UTF-8, long-path-capable Windows path). 'flags' is FTP_AUTO_FLAG_OVERWRITE
    // and/or FTP_AUTO_FLAG_RESUME; without OVERWRITE an existing target yields
    // ftpAutoAlreadyExists and nothing is written. 'progress' (may be NULL to use
    // the session's) receives byte progress and is polled for cancellation.
    virtual int WINAPI Download(int session, const char* remotePathUtf8,
                                const char* localPathUtf8, int flags,
                                IFTPAutoProgress* progress) = 0;

    // Upload the local file 'localPathUtf8' to the remote path 'remotePathUtf8'.
    // 'flags' is FTP_AUTO_FLAG_OVERWRITE; without it an existing remote target
    // yields ftpAutoAlreadyExists. 'progress' as for Download.
    virtual int WINAPI Upload(int session, const char* localPathUtf8,
                              const char* remotePathUtf8, int flags,
                              IFTPAutoProgress* progress) = 0;

    // Delete the remote file or directory 'remotePathUtf8'. A directory needs
    // FTP_AUTO_FLAG_RECURSIVE to be removed when non-empty; without it a non-empty
    // directory yields ftpAutoAccessDenied and nothing is deleted. 'progress' as
    // for Download.
    virtual int WINAPI Delete(int session, const char* remotePathUtf8, int flags,
                              IFTPAutoProgress* progress) = 0;

    // Create the remote directory 'remotePathUtf8' (its parent must exist).
    // ftpAutoAlreadyExists if it already exists. No progress/cancel: a single
    // round-trip.
    virtual int WINAPI MakeDir(int session, const char* remotePathUtf8) = 0;

    // Release the session and wipe its decrypted password from memory. A stale or
    // never-issued id is ftpAutoInvalidArg; a valid id is ftpAutoOK. After this the
    // id must not be reused. Idempotent only in that a closed id reports invalid,
    // not a crash.
    virtual int WINAPI CloseSession(int session) = 0;
};

// The exported symbol consumers look up with GetProcAddress (listed in
// ftp.def). It is declared with plain C++ linkage and WINAPI, exactly like the
// existing SalamanderPluginEntry export, so the .def entry controls the
// undecorated export name on both x86 and x64.
IFTPAutomation* WINAPI GetFTPAutomationInterface(int requestedVersion);

// Function-pointer type and symbol name for a consumer's GetProcAddress call.
typedef IFTPAutomation*(WINAPI* PFN_GetFTPAutomationInterface)(int requestedVersion);
#define FTP_AUTOMATION_EXPORT_NAME "GetFTPAutomationInterface"
