// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Win32 \\?\ long-path implementation of the engine's IFileOps seam
// (mcp-spec.md T2.1, D-03): fs_list / fs_stat enumeration and metadata, and
// guarded copy / move / delete / mkdir over the disk and UNC file systems.
// All file-system access goes through the \\?\ (and \\?\UNC\) long-path form the
// engine's path confinement already produced (T1.4), so a path at or beyond
// MAX_PATH is handled without a fixed-size buffer anywhere.
//
// Confinement is defence in depth. The engine confines the LEXICAL path before
// dispatch (T1.4); this layer re-confines the RESOLVED path — after Win32 expands
// 8.3 short names and follows reparse points — so a junction or symlink cannot
// carry an operation outside the configured roots even though its lexical form
// passed (mcp-spec.md C.6.3). A recursive delete never descends through a
// directory reparse point: the reparse point itself is removed, never the
// contents of its target (there is no client flag to opt into crossing).
//
// Copy/move/delete report progress and poll for a cooperative stop through the
// IMcpProgress the engine passes (T2.2). A copy is published atomically — written
// to a temp sibling, then renamed into place — and a directory copy this layer
// created is removed on failure, so a cancelled or failed copy never leaves a
// partial under the final name (mcp-spec.md C.6.5).
//
// Host-facing but SDK-free on purpose: it needs only <windows.h> and the
// host-independent engine headers, so the exact same source compiles into the
// T2.1 probe harness (tools/mcp_fileops_probe.cpp) against a real temp file
// system. Do not add precomp.h or plug-in SDK includes here; the vcxproj builds
// it with PrecompiledHeader=NotUsing, matching the engine and the FTP resolver.
//
//****************************************************************************

#pragma once

#include "mcp_engine.h" // mcp::IFileOps, mcp::IMcpProgress
#include "mcp_model.h"  // mcp::PathSpec, result/flag types, mcp::RootAllowlist

// Win32 disk/UNC backend for the IFileOps seam. One instance serves every
// request; it holds no per-call state, so a single object is shared across the
// plug-in's worker threads once T4.2 wires it into the dispatcher.
class CFileOpsWin : public mcp::IFileOps
{
public:
    // The allowlist is re-applied to the resolved target of every operation, so a
    // symlink/junction target outside the roots is refused even though the lexical
    // path passed T1.4 confinement (mcp-spec.md C.6.3). Non-owning: the host (or a
    // test) owns the allowlist and keeps it alive for this object's lifetime.
    explicit CFileOpsWin(const mcp::RootAllowlist& allowlist) : Allowlist(&allowlist) {}

    mcp::ListResult List(const mcp::PathSpec& path) override;
    mcp::StatResult Stat(const mcp::PathSpec& path) override;
    mcp::OpResult Copy(const mcp::PathSpec& src, const mcp::PathSpec& dst, const mcp::OpFlags& flags,
                       mcp::IMcpProgress& progress) override;
    mcp::OpResult Move(const mcp::PathSpec& src, const mcp::PathSpec& dst, const mcp::OpFlags& flags,
                       mcp::IMcpProgress& progress) override;
    mcp::OpResult Delete(const mcp::PathSpec& path, const mcp::OpFlags& flags,
                         mcp::IMcpProgress& progress) override;
    mcp::OpResult MakeDir(const mcp::PathSpec& path) override;

private:
    const mcp::RootAllowlist* Allowlist; // non-owning; never null after construction
};
