// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// mcpsrv-side resolver for the private FTP automation interface (mcp-spec.md
// C.4.1, task T0.4). It locates ftp.spl's GetFTPAutomationInterface export and
// negotiates an interface version, degrading cleanly to "FTP unavailable" when
// the FTP plug-in is absent, too old, or missing the export.
//
// SPIKE SCOPE: this helper only proves resolution and version negotiation. It is
// deliberately NOT wired into the listener or any request path; the FTP bridge
// adapter that consumes the resolved interface is T3.2 (mcp-spec.md C.4.2/C.4.3).
//
// Host-independent on purpose: it needs only <windows.h> and the FTP automation
// contract header, so the exact same source also compiles into the T0.4 proof
// harness (tools/ftp_automation_resolution_probe.cpp). Do not add precomp.h or
// SDK includes here.
//
//****************************************************************************

#pragma once

#include "ftp/ftpautomation.h" // IFTPAutomation, PFN_GetFTPAutomationInterface

// Why the interface is unavailable, when it is. Each non-Available value is a
// distinct, non-crashing outcome that the consumer surfaces as "FTP unavailable"
// (mcp-spec.md C.4.1); keeping them separate makes the cause loggable without
// ever touching FTP state or secrets.
enum class CFtpAutomationStatus
{
    Available,          // export resolved and a compatible version was negotiated
    FtpModuleNotLoaded, // ftp.spl is not in this process (GetModuleHandle == NULL)
    ExportMissing,      // ftp.spl is loaded but does not export the entry point
    VersionUnsupported, // the export rejected every version in [minVersion..preferredVersion]
};

struct CFtpAutomationResolution
{
    CFtpAutomationStatus status;
    IFTPAutomation* iface;  // non-NULL only when status == Available
    int negotiatedVersion;  // GetInterfaceVersion() when Available, else 0

    bool IsAvailable() const { return status == CFtpAutomationStatus::Available && iface != NULL; }

    // Stable, secret-free label for logs/status UI. Never contains a path,
    // token, or credential (mcp-spec.md C.6.4).
    const char* StatusText() const;
};

// Resolves ftp.spl's GetFTPAutomationInterface lazily -- GetModuleHandle +
// GetProcAddress at CALL time -- so it works no matter whether ftp.spl was
// loaded before or after this plug-in (order-independence, mcp-spec.md C.4.1).
// It never calls LoadLibrary: a plug-in that is not loaded is a clean
// "unavailable", not an error.
//
// Version negotiation: asks for 'preferredVersion' first and steps DOWN to
// 'minVersion' (inclusive, floored at FTP_AUTOMATION_VERSION_1). ftp.spl returns
// nullptr for a version it cannot satisfy (e.g. a consumer built newer than the
// installed ftp.spl), so each nullptr simply means "try the next older contract"
// until the window is exhausted. Pass preferredVersion == minVersion for a
// single fixed request with no negotiation.
//
// Never throws, never shows UI, never blocks. On any failure it returns a clean
// status (never a crash) with iface == NULL.
CFtpAutomationResolution ResolveFtpAutomation(int preferredVersion, int minVersion);

// Convenience: request exactly 'version' with no negotiation window.
CFtpAutomationResolution ResolveFtpAutomation(int version);
