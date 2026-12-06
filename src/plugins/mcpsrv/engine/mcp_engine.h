// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Umbrella header for the host-independent MCP protocol engine. It declares the
// host seams from mcp-spec.md C.2.3 — the only boundary between the engine and
// the rest of the world. The engine (jsonrpc, mcp_session, tools, path_kind)
// depends on nothing but these abstract interfaces and the C++ standard
// library, so protocol conformance, schema validation, path confinement, and
// guard logic are all testable with in-memory doubles and no live sockets,
// host, or FTP plug-in (the T0.2 acceptance).
//
// Seam direction:
//   host -> engine : IMcpDispatcher          (the listener hands in each frame)
//   engine -> host : IMcpTransport           (write a response / notification)
//                    IMcpAudit, IMcpProgress (record outcomes, report progress)
//                    IFileOps                (disk/UNC operations, D-03)
//                    IFtpOps                 (FTP operations via IFTPAutomation, D-04)
//
// Engine invariant (mcp-spec.md T0.2): standard library only — never precomp.h,
// spl_*.h, dbg.h, or WinLib — and no dependence on `char` signedness (the
// plug-in compiles with /J; the console test does not).
//
//****************************************************************************

#pragma once

#include <string>

#include "mcp_model.h"

namespace mcp
{

// Transport seam (engine -> host). The host owns the sockets and the SSE
// stream; the engine only emits already-serialized JSON frames and asks whether
// a cooperative stop has been requested. The in-memory double simply captures
// the frames (mcp-spec.md C.2.3).
struct IMcpTransport
{
    virtual ~IMcpTransport() = default;
    virtual void Send(const std::string& jsonFrame) = 0; // response or server->client notification
    virtual bool StopRequested() = 0;
};

// Audit seam (engine -> host). Receives one record per tool call; it never
// receives a password, token, or decrypted secret (mcp-spec.md C.6.4).
struct IMcpAudit
{
    virtual ~IMcpAudit() = default;
    virtual void Record(const AuditEntry& entry) = 0;
};

// Progress seam (engine -> host). Long operations report byte progress and poll
// for a cooperative stop. `item` is wide so a long path survives without a
// lossy narrowing at the seam.
struct IMcpProgress
{
    virtual ~IMcpProgress() = default;
    virtual void Report(uint64_t done, uint64_t total, const std::wstring& item) = 0;
    virtual bool StopRequested() = 0;
};

// Disk + UNC operations, implemented in the bridge with Win32 \\?\ long-path
// calls (mcp-spec.md D-03). Tests supply a double. Progress is only passed to
// the long operations.
struct IFileOps
{
    virtual ~IFileOps() = default;
    virtual ListResult List(const PathSpec& path) = 0;
    virtual StatResult Stat(const PathSpec& path) = 0;
    virtual OpResult Copy(const PathSpec& src, const PathSpec& dst, const OpFlags& flags,
                          IMcpProgress& progress) = 0;
    virtual OpResult Move(const PathSpec& src, const PathSpec& dst, const OpFlags& flags,
                          IMcpProgress& progress) = 0;
    virtual OpResult Delete(const PathSpec& path, const OpFlags& flags, IMcpProgress& progress) = 0;
    virtual OpResult MakeDir(const PathSpec& path) = 0;
};

// FTP operations, backed by the FTP plug-in's private IFTPAutomation interface
// (mcp-spec.md D-04). Enumeration never yields a password (D-05). Tests supply
// a double.
struct IFtpOps
{
    virtual ~IFtpOps() = default;
    virtual BookmarkList ListBookmarks() = 0; // never returns passwords
    virtual OpenResult Open(BookmarkHandle handle) = 0;
    virtual ListResult List(BookmarkHandle handle, const std::string& remotePath) = 0;
    virtual OpResult Download(BookmarkHandle handle, const std::string& remote,
                              const PathSpec& local, const OpFlags& flags, IMcpProgress& progress) = 0;
    virtual OpResult Upload(BookmarkHandle handle, const PathSpec& local, const std::string& remote,
                            const OpFlags& flags, IMcpProgress& progress) = 0;
    virtual OpResult Delete(BookmarkHandle handle, const std::string& remote, const OpFlags& flags,
                            IMcpProgress& progress) = 0;
    virtual OpResult MakeDir(BookmarkHandle handle, const std::string& remote) = 0;
};

// The operation backends and sinks the dispatcher needs, bundled so a session
// is constructed from one context. The engine holds these as non-owning
// pointers; the host (or a test) owns their lifetime.
struct McpEngineContext
{
    IFileOps* fileOps = nullptr;
    IFtpOps* ftpOps = nullptr;
    IMcpAudit* audit = nullptr;
    // Path-confinement policy (T1.4, mcp-spec.md C.6.3). Non-owning; the host sets
    // it from configuration (T4.3), a test supplies a fixture. When null the engine
    // treats confinement as fail-closed (an empty allowlist), so a mis-wired host
    // can never leave disk operations unconfined.
    const RootAllowlist* policy = nullptr;
    // Server default for the fs_copy/fs_move "overwrite" flag when the client omits
    // it (mcp-spec.md C.7 DefaultOverwrite). Defaults false, so an omitted flag
    // never overwrites unless the host explicitly opts in; an explicit client flag
    // always wins, and the overwrite guard still requires the effective flag true.
    bool defaultOverwrite = false;
    // Host-provided scratch directory for bounded ftp<->ftp staging (T3.3,
    // mcp-spec.md C.4.3). The ABI has no server-side (FXP) transfer, so an
    // ftp->ftp copy/move downloads the source to a temp file here and uploads it
    // to the target. This is internal scratch, NOT part of the disk allowlist and
    // never a client-supplied path; it is removed on every exit. Empty disables
    // ftp->ftp (the engine reports it unavailable rather than staging anywhere).
    std::string tempDir;
};

// Dispatcher seam (host -> engine). The listener calls Dispatch for every frame
// it reads, passing the transport to which the engine writes the reply. The
// engine's McpSession implements this; the host never reaches past it into the
// protocol internals.
struct IMcpDispatcher
{
    virtual ~IMcpDispatcher() = default;
    virtual void Dispatch(const std::string& requestFrame, IMcpTransport& transport) = 0;
};

} // namespace mcp
