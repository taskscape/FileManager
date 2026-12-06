// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Append-only, rotating audit log for the MCP server (mcp-spec.md C.6.4, D-07,
// T4.4). It implements the engine's IMcpAudit seam: one line per tool call, each
// carrying a UTC timestamp, the session token PREFIX (never the full token), the
// tool, the outcome, the byte count for a byte-bearing operation, and a
// secret-free detail string (normalized paths / bookmark handle+name). The
// engine already strips URL userinfo at its single Audit choke point, so a
// password can never reach Record; this sink adds the second secret-safety
// guarantee by storing only a short token prefix and never the token itself.
//
// Rotation is a single-backup scheme: before a write that would push the file
// past its size threshold, the current log is renamed to "<path>.1" (replacing
// any previous backup) and a fresh file is started. A tool call is low-frequency
// relative to I/O, so the file is opened and closed per record; this keeps no
// long-lived handle and lets the status window (T4.5) tail the file freely.
//
// SDK-free on purpose (only <windows.h> plus the host-independent engine headers)
// and built with PrecompiledHeader=NotUsing, like the engine and the other server
// units, so the same source compiles into tools/mcp_audit_probe.cpp. Do not add
// precomp.h or plug-in SDK includes here. Every method is noexcept in effect: a
// filesystem failure degrades to a dropped record rather than propagating into a
// tool call (an audit write must never fail the operation it is recording).
//
//****************************************************************************

#pragma once

#include <mutex>
#include <string>

#include "engine/mcp_engine.h" // mcp::IMcpAudit
#include "engine/mcp_model.h"  // mcp::AuditEntry

// Rotating append-only audit sink. Thread-safe: Record serializes on an internal
// mutex, so several connection workers can audit concurrently (mcp-spec.md C.5.3).
class CMcpAuditLog : public mcp::IMcpAudit
{
public:
    // 'path' is the resolved (optionally \\?\ long) path to the log file.
    // 'maxBytes' is the rotation threshold (0 disables rotation). 'tokenPrefix' is
    // a short, non-secret lead of the session token the host already truncated;
    // the full token is never passed in and never stored.
    CMcpAuditLog(const std::wstring& path, unsigned long long maxBytes,
                 const std::string& tokenPrefix);

    void Record(const mcp::AuditEntry& entry) override;

private:
    void WriteLineLocked(const std::string& line); // append under Mutex, rotating first

    std::wstring Path;
    unsigned long long MaxBytes;
    std::string TokenPrefix;
    std::mutex Mutex;
};
