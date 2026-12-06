// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Internal (plug-in-private) implementation surface for the v3 headless FTP
// automation operations (mcp-spec.md C.4.3). It is NOT part of the exported ABI
// and NOT shared across DLLs: it is a thin C++ facade that CFTPAutomation's v3
// vtable slots (in ftpautomation.cpp) forward to, keeping the engine-driving
// code -- which pulls in the whole FTP operation engine (operats*.cpp) -- out of
// the small, ABI-export translation unit.
//
// The functions here DRIVE the operation engine with no UI: no operation dialog,
// no wait windows, no message boxes. They run the same CFTPOperation / CFTPWorker
// machinery the interactive panel uses, but start the workers directly and wait
// for completion on the engine's own worker-closure pulse (WorkerMayBeClosedEvent)
// plus the operation's finished/failed counters. See ftpautomation_ops.cpp.
//
//****************************************************************************

#pragma once

#include "ftpautomation.h" // IFTPAutoProgress, IFTPListSink, FTPAutoResult, flags

// All functions return an FTPAutoResult (as int). Threading contract matches the
// ABI header: OpenSession/CloseSession on the config-owning (main) thread (they
// read the bookmark list and the password manager and never block on the
// network or prompt); List/Download/Upload/Delete/MakeDir on a background thread
// (they block the caller while the engine runs on its own worker/socket threads).
namespace ftpauto
{
// Resolve bookmark 'handle' into a session and decrypt its stored password in
// place, non-interactively. '*sessionOut' receives a positive session id on
// ftpAutoOK. 'progress' (may be NULL) is retained by the session for cooperative
// cancellation of its operations. ftpAutoInteractiveRequired when the login needs
// the user (no stored password, or a master password that is not unlocked).
int OpenSession(int handle, IFTPAutoProgress* progress, int* sessionOut);

// Release the session and wipe its decrypted password. ftpAutoInvalidArg for an
// unknown/closed id.
int CloseSession(int session);

// mcp-spec.md C.4.3 operations. 'remotePathUtf8' / 'localPathUtf8' are UTF-8.
int List(int session, const char* remotePathUtf8, IFTPListSink* sink);
int Download(int session, const char* remotePathUtf8, const char* localPathUtf8,
             int flags, IFTPAutoProgress* progress);
int Upload(int session, const char* localPathUtf8, const char* remotePathUtf8,
           int flags, IFTPAutoProgress* progress);
int Delete(int session, const char* remotePathUtf8, int flags, IFTPAutoProgress* progress);
int MakeDir(int session, const char* remotePathUtf8);

} // namespace ftpauto
