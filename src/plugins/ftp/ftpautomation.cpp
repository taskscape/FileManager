// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Implementation of the private FTP automation interface exported by ftp.spl
// (mcp-spec.md C.4). T0.4 spike: only the version-reporting method exists.
// Bookmark enumeration (C.4.2, over CFTPServerList) and headless operations
// (C.4.3, over operats*.cpp) are APPENDED here by later phases (T3.x) without
// altering the one existing method -- see the ABI-freeze note at the export.
//
//****************************************************************************

#include "precomp.h"
#include "ftpautomation.h"

// Concrete interface instance. It owns no FTP state and touches none of the
// plug-in's globals (SalamanderGeneral etc.), so it is valid the moment ftp.spl
// is in the address space, before (or without) SalamanderPluginEntry running.
// That is what lets a consumer negotiate the version straight after load,
// independent of plug-in load order (mcp-spec.md C.4.1).
class CFTPAutomation : public IFTPAutomation
{
public:
    // Report what THIS build implements. Later phases bump the returned value in
    // lockstep with FTP_AUTOMATION_VERSION_CURRENT when they append methods.
    int WINAPI GetInterfaceVersion() override { return FTP_AUTOMATION_VERSION_CURRENT; }
};

// Single process-wide instance with static storage duration: no allocation, no
// teardown ordering concerns, and a stable pointer for the life of the module.
static CFTPAutomation FTPAutomationInstance;

// ABI-FREEZE INVARIANT (mcp-spec.md C.4.1): this export and IFTPAutomation form
// a private, versioned contract between two separately built DLLs. IFTPAutomation
// only ever grows by appended methods with frozen signatures, so returning the
// same instance for any supported version is safe -- a consumer built for
// version R only calls the first R methods, which always exist. We satisfy any
// request in [1 .. FTP_AUTOMATION_VERSION_CURRENT] and return nullptr otherwise
// (e.g. a consumer built NEWER than this ftp.spl), which is the consumer's
// signal to degrade cleanly to "FTP unavailable".
IFTPAutomation* WINAPI GetFTPAutomationInterface(int requestedVersion)
{
    if (requestedVersion < FTP_AUTOMATION_VERSION_1 ||
        requestedVersion > FTP_AUTOMATION_VERSION_CURRENT)
        return NULL;
    return &FTPAutomationInstance;
}
