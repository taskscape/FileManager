// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP Server status window (IDD_MCP_STATUS, mcp-spec.md C.8 / T4.5): a modeless,
// owner-less WinLib dialog that shows the running/stopped indicator, endpoint,
// session token (masked, with reveal + copy), accepted-connection count, and a
// bounded live tail of the audit log, plus Start/Stop. Per C.5.3 #3 it runs on
// its own plug-in UI thread with its own message loop so the host loop is never
// blocked, honours the always-on-top option, and is registered in a CWindowQueue
// so Release can close it on unload (T4.6). Host-only: it uses the plug-in PCH.
//
//****************************************************************************

#pragma once

// Opens the single status window, or -- if one is already open -- brings it to the
// foreground (single-instance, C.5.3 #2). Must be called on the main thread.
void OpenMcpStatusWindow(HWND parent);

// Closes every open status window and joins its UI thread, bounded by 'force'
// (Release/shutdown path, mcp-spec.md C.5.3 #5 / T4.6). Shows no UI itself, so it
// is safe under IsCriticalShutdown(). Safe to call when none are open.
void CloseAllMcpStatusWindows(BOOL force);
