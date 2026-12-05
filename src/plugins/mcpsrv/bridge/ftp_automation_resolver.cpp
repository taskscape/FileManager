// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// mcpsrv-side resolver for the private FTP automation interface (mcp-spec.md
// C.4.1, task T0.4).
//
// NO precomp.h / SDK headers by design: this unit is host-independent so the
// identical source compiles into both mcpsrv.spl and the T0.4 proof harness
// (tools/ftp_automation_resolution_probe.cpp). It is marked PrecompiledHeader=
// NotUsing in mcpsrv.vcxproj for the same reason.
//
//****************************************************************************

#include "bridge/ftp_automation_resolver.h" // pulls ftp/ftpautomation.h (and <windows.h>)

CFtpAutomationResolution ResolveFtpAutomation(int preferredVersion, int minVersion)
{
    CFtpAutomationResolution r;
    r.status = CFtpAutomationStatus::FtpModuleNotLoaded;
    r.iface = NULL;
    r.negotiatedVersion = 0;

    // Resolve against whatever is loaded RIGHT NOW. Because this is deferred to
    // call time rather than captured when either plug-in loaded, FTP-vs-mcpsrv
    // load order is irrelevant (mcp-spec.md C.4.1). A missing module is the
    // expected "FTP not installed/enabled" case, not a failure.
    HMODULE ftpModule = GetModuleHandleW(L"ftp.spl");
    if (ftpModule == NULL)
        return r; // FtpModuleNotLoaded

    PFN_GetFTPAutomationInterface getIface =
        (PFN_GetFTPAutomationInterface)GetProcAddress(ftpModule, FTP_AUTOMATION_EXPORT_NAME);
    if (getIface == NULL)
    {
        // Loaded, but an older/other ftp.spl without the automation contract.
        r.status = CFtpAutomationStatus::ExportMissing;
        return r;
    }

    // Degrade gracefully: step down from the preferred version to the floor.
    if (minVersion < FTP_AUTOMATION_VERSION_1)
        minVersion = FTP_AUTOMATION_VERSION_1;
    for (int v = preferredVersion; v >= minVersion; --v)
    {
        IFTPAutomation* iface = getIface(v);
        if (iface != NULL)
        {
            r.status = CFtpAutomationStatus::Available;
            r.iface = iface;
            // Trust the interface's own report of what it implements rather than
            // the version we happened to ask for.
            r.negotiatedVersion = iface->GetInterfaceVersion();
            return r;
        }
    }

    // ftp.spl supports the export but none of the requested versions (e.g. we
    // were built newer than the installed FTP plug-in) -> clean "unavailable".
    r.status = CFtpAutomationStatus::VersionUnsupported;
    return r;
}

CFtpAutomationResolution ResolveFtpAutomation(int version)
{
    return ResolveFtpAutomation(version, version);
}

const char* CFtpAutomationResolution::StatusText() const
{
    switch (status)
    {
    case CFtpAutomationStatus::Available:
        return "FTP available";
    case CFtpAutomationStatus::ExportMissing:
        return "FTP unavailable (ftp.spl export missing)";
    case CFtpAutomationStatus::VersionUnsupported:
        return "FTP unavailable (interface version unsupported)";
    case CFtpAutomationStatus::FtpModuleNotLoaded:
    default:
        return "FTP unavailable (ftp.spl not loaded)";
    }
}
