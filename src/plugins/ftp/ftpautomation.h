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
// appends bookmark enumeration (C.4.2); headless operations (C.4.3) are appended
// as a further version by a later phase (T3.x).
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

// The highest interface version THIS build of ftp.spl implements.
#define FTP_AUTOMATION_VERSION_CURRENT FTP_AUTOMATION_VERSION_2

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
};

// The exported symbol consumers look up with GetProcAddress (listed in
// ftp.def). It is declared with plain C++ linkage and WINAPI, exactly like the
// existing SalamanderPluginEntry export, so the .def entry controls the
// undecorated export name on both x86 and x64.
IFTPAutomation* WINAPI GetFTPAutomationInterface(int requestedVersion);

// Function-pointer type and symbol name for a consumer's GetProcAddress call.
typedef IFTPAutomation*(WINAPI* PFN_GetFTPAutomationInterface)(int requestedVersion);
#define FTP_AUTOMATION_EXPORT_NAME "GetFTPAutomationInterface"
