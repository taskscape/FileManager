// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Main-thread marshalling decorator for the engine's IFtpOps seam (mcp-spec.md
// C.4 threading, T4.2). The engine calls IFtpOps on a connection worker thread,
// but the FTP plug-in's bookmark enumeration reads its config, which is owned by
// the main thread, and its (later, C.4.3) transfers drive the main-thread socket
// pump. This decorator forwards every call to the wrapped IFtpOps through a
// caller-supplied "runner" that executes the work on the FTP plug-in's owning
// (main) thread, so no FTP state is ever touched off that thread.
//
// The runner is an injected std::function, so the threading mechanism (a Win32
// message window driven with SendMessageTimeout, CMainThreadMarshaller) lives in
// the host layer and is swapped for a synchronous stub in the unit test. This
// decorator itself is SDK-free (standard library + engine headers only) and
// builds with PrecompiledHeader=NotUsing, so the same source compiles into
// tools/mcp_ftpops_marshalled_probe.cpp. Do not add precomp.h or SDK includes.
//
//****************************************************************************

#pragma once

#include <functional>

#include "engine/mcp_engine.h" // mcp::IFtpOps, mcp::IMcpProgress
#include "engine/mcp_model.h"  // mcp::BookmarkList, OpResult, ...

// Runs one unit of work on the FTP plug-in's config/socket-pump owning (main)
// thread. Returns true when the work ran there, false when it could not (for
// example during shutdown, when the owning thread is no longer pumping); the
// decorator then yields a safe "ftpUnavailable" result instead of running the
// work on the wrong thread.
using McpMainThreadRunner = std::function<bool(const std::function<void()>&)>;

class CMarshalledFtpOps : public mcp::IFtpOps
{
public:
    // 'inner' is the real bridge (non-owning; must outlive this). 'runner' performs
    // the main-thread hop; it must be callable for this object's lifetime.
    CMarshalledFtpOps(mcp::IFtpOps& inner, McpMainThreadRunner runner)
        : Inner(&inner), Runner(std::move(runner))
    {
    }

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

private:
    mcp::IFtpOps* Inner; // non-owning; the real CFtpOpsBridge
    McpMainThreadRunner Runner;
};
