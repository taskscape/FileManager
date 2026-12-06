// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Host-side adapter (mcp-spec.md C.4 / task T3.2): implements the engine's
// mcp::IFtpOps seam by driving the FTP plug-in's private IFTPAutomation
// interface. It resolves the interface lazily and order-independently on every
// call (T0.4), so it tracks ftp.spl loading/unloading at runtime, and projects
// the privacy-filtered FTPBookmarkInfo records onto the engine's BookmarkInfo.
//
// Bookmark enumeration (C.4.2) is live against interface v2. The non-interactive
// operations (C.4.3) drive the v3 vtable through an OpenSession -> op ->
// CloseSession transaction, gated on the resolved version being >= v3. When the
// interface cannot be resolved it returns "ftpUnavailable"; when it resolves but
// is older than v3 (enumeration-only) it returns "notImplemented" -- in both
// cases without touching any FTP state or credential. No stored password crosses
// this boundary: the ABI addresses a session by an opaque int and decrypts
// internally, wiping the plaintext on close (C.4.2, D-05).
//
// Threading (ftpautomation.h THREADING / mcp-spec.md C.4, T4.2): the ABI splits by
// method. Bookmark enumeration and OpenSession/CloseSession read the FTP plug-in's
// live config and MUST run on the config-owning (main) thread; they do no network
// I/O. List/Download/Upload/Delete/MakeDir drive the plug-in's socket threads and
// BLOCK, so they must run on a background thread, never the main one, or the UI
// freezes. This bridge enforces that split itself: it marshals only the config-
// affine steps through an injected runner (the host's main-thread hop) and runs the
// blocking operation on the calling (worker) thread between those hops (PR #67 C8).
// With no runner injected it runs everything inline, which is how the T3.2 probe
// and unit tests drive it. This adapter adds no locking of its own.
//
// SDK-free on purpose (only <windows.h> via the resolver, plus <functional> and the
// host-independent engine headers) and built with PrecompiledHeader=NotUsing, like
// the resolver and the engine units, so the exact same source also compiles into
// the T3.2 probe (tools/mcp_ftpops_bridge_probe.cpp) against a fake IFTPAutomation
// with no ftp.spl present. Do not add precomp.h or SDK includes.
//
//****************************************************************************

#pragma once

#include <functional> // McpMainThreadRunner (the injected config-owning-thread hop)

#include "bridge/ftp_automation_resolver.h" // ResolveFtpAutomation, IFTPAutomation
#include "engine/mcp_engine.h"              // mcp::IFtpOps, mcp::IMcpProgress
#include "engine/mcp_model.h"               // mcp::BookmarkList, OpResult, PathSpec, ...

// Runs one unit of work on the FTP plug-in's config-owning (main) thread and
// returns true when it ran there, false when it could not (for example during
// shutdown, when the owning thread is no longer pumping). The host injects a hop
// backed by a message-only window (CMainThreadMarshaller); a test leaves it empty,
// which runs the work inline on the calling thread. Formerly consumed by the
// separate CMarshalledFtpOps decorator, now owned by the bridge so marshalling can
// happen at the per-call granularity the ABI requires (PR #67 C8).
using McpMainThreadRunner = std::function<bool(const std::function<void()>&)>;

class CFtpOpsBridge : public mcp::IFtpOps
{
public:
    // 'runner' performs the config-owning-thread hop; an empty runner (the default,
    // used by the probe/unit tests) runs the hopped steps inline on the calling
    // thread. It must stay callable for this bridge's lifetime.
    explicit CFtpOpsBridge(McpMainThreadRunner runner = McpMainThreadRunner());
    ~CFtpOpsBridge() override = default;

    mcp::BookmarkList ListBookmarks() override;
    mcp::OpenResult Open(mcp::BookmarkHandle handle) override;
    mcp::ListResult List(mcp::BookmarkHandle handle, const std::string& remotePath) override;
    mcp::OpResult Download(mcp::BookmarkHandle handle, const std::string& remote,
                           const mcp::PathSpec& local, const mcp::OpFlags& flags,
                           mcp::IMcpProgress& progress) override;
    mcp::OpResult Upload(mcp::BookmarkHandle handle, const mcp::PathSpec& local,
                         const std::string& remote, const mcp::OpFlags& flags,
                         mcp::IMcpProgress& progress) override;
    mcp::OpResult Delete(mcp::BookmarkHandle handle, const std::string& remote,
                         const mcp::OpFlags& flags, mcp::IMcpProgress& progress) override;
    mcp::OpResult MakeDir(mcp::BookmarkHandle handle, const std::string& remote) override;

protected:
    // Interface-resolution seam. The real implementation resolves ftp.spl's
    // export lazily (order-independent, C.4.1), requesting the current contract
    // and flooring at v2 -- the first version that carries enumeration, so an
    // older ftp.spl that only speaks v1 is treated as "unavailable" for this
    // adapter. A test overrides this to return a fake IFTPAutomation.
    virtual CFtpAutomationResolution Resolve();

private:
    // Run 'fn' on the config-owning (main) thread through the injected runner, or
    // inline when no runner was injected. Returns false only when the runner reports
    // it could not reach that thread (shutdown); callers then yield "ftpUnavailable"
    // rather than touch FTP state off the owning thread (PR #67 C8 / T4.2).
    bool HopToMain(const std::function<void()>& fn) const;

    McpMainThreadRunner runner_; // empty => run hopped steps inline (probe/unit test)
};
