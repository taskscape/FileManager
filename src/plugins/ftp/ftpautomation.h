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
// through the public SDK. For the T0.4 spike only the version-reporting method
// exists; bookmark enumeration (C.4.2) and headless operations (C.4.3) are
// appended by later phases (T3.x).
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

// The highest interface version THIS build of ftp.spl implements.
#define FTP_AUTOMATION_VERSION_CURRENT FTP_AUTOMATION_VERSION_1

struct IFTPAutomation
{
    // v1 (frozen) -- reports the interface version actually implemented by this
    // ftp.spl build. Because methods are only appended, this value is always
    // <= the version the consumer requested, and it tells the consumer which
    // methods are safe to call. Must not require full plug-in initialization,
    // so a consumer can negotiate the version immediately after ftp.spl loads.
    virtual int WINAPI GetInterfaceVersion() = 0;

    // --- APPEND v2+ methods strictly BELOW this line; never insert above it. ---
};

// The exported symbol consumers look up with GetProcAddress (listed in
// ftp.def). It is declared with plain C++ linkage and WINAPI, exactly like the
// existing SalamanderPluginEntry export, so the .def entry controls the
// undecorated export name on both x86 and x64.
IFTPAutomation* WINAPI GetFTPAutomationInterface(int requestedVersion);

// Function-pointer type and symbol name for a consumer's GetProcAddress call.
typedef IFTPAutomation*(WINAPI* PFN_GetFTPAutomationInterface)(int requestedVersion);
#define FTP_AUTOMATION_EXPORT_NAME "GetFTPAutomationInterface"
