// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Host-independent value types shared by the MCP protocol engine and the host
// seams (mcp-spec.md C.2.3). These describe operation inputs and results as
// plain C++ data with no reference to the plug-in SDK, Win32 handles, or
// sockets, so the dispatcher and its tests speak one vocabulary while the
// bridge and the in-memory doubles supply different implementations of the
// seams. Engine invariant (mcp-spec.md T0.2): this header pulls in only the
// C++ standard library — never precomp.h, spl_*.h, dbg.h, or WinLib — and must
// compile identically whether or not /J makes `char` unsigned, so nothing here
// branches on char signedness.
//
//****************************************************************************

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mcp
{

// A path argument is classified before any operation touches it (mcp-spec.md
// C.3.4). Full normalization and root-allowlist confinement are T1.4; T0.2
// carries only the coarse kind the dispatcher needs to route a call.
enum class PathKind
{
    Unknown, // ambiguous/relative/device form — rejected before dispatch (T1.4)
    Disk,    // local (C:\...) or UNC (\\server\share\...) Windows path
    Ftp,     // ftp:// or ftps:// plug-in file-system path
};

// A classified path argument. `normalized` is reserved for the \\?\ form T1.4
// produces; T0.2 leaves it empty and carries the raw string only.
struct PathSpec
{
    std::string raw;
    PathKind kind = PathKind::Unknown;
    std::string normalized;
};

// Per-call guard flags (mcp-spec.md D-07, C.6.3). All default false so a client
// must opt in to every destructive or overwriting action; the engine and the
// operation backends both enforce them (defence in depth).
struct OpFlags
{
    bool overwrite = false;
    bool recursive = false;
    bool allowDelete = false;
};

// Whether a disk path is about to be read or written, so confinement can permit
// reads more broadly than writes when the host opts in (mcp-spec.md C.6.3).
enum class PathAccess
{
    Read,
    Write,
};

// The configured path-confinement policy (mcp-spec.md C.6.3, C.7). `roots` are
// disk roots already normalized to the engine's \\?\ form (ParseRootAllowlist
// produces them). A disk write is refused unless it lies within one root; a disk
// read is likewise confined unless `readBeyondRoots` is set. An empty `roots`
// set is fail-closed: no write — and, unless readBeyondRoots, no read — is
// permitted, so the server is inert until the host configures roots (D-06/D-07).
struct RootAllowlist
{
    std::vector<std::string> roots;
    bool readBeyondRoots = false;
};

// One entry in a directory listing. `kind` reuses PathKind so an ftp: listing
// and a disk listing describe children uniformly. Times are ISO-8601 UTC
// strings so the engine never carries a platform time type across the seam.
struct FileEntry
{
    std::string name;
    PathKind kind = PathKind::Disk;
    uint64_t size = 0;
    std::string mtime;
    uint32_t attrs = 0;
};

struct ListResult
{
    bool ok = false;
    std::string errorCode; // stable code string when !ok (mcp-spec.md C.3.5)
    std::vector<FileEntry> entries;
};

struct StatResult
{
    bool ok = false;
    std::string errorCode;
    bool exists = false;
    PathKind kind = PathKind::Disk;
    uint64_t size = 0;
    std::string mtime;
    uint32_t attrs = 0;
};

// Generic outcome of a mutating operation (copy/move/delete/mkdir and the FTP
// transfers). `bytes` and `flag` carry the per-tool detail documented in
// C.3.3 (bytesCopied, moved, deleted, created); unused members stay zero/false.
struct OpResult
{
    bool ok = false;
    std::string errorCode;
    std::string message; // human-readable, secret-free (mcp-spec.md C.3.5)
    uint64_t bytes = 0;
    bool flag = false;
};

// A stable per-session identifier for a saved FTP host; the bridge never needs
// a hostname or password to address one (mcp-spec.md A.5.3, C.4.2).
using BookmarkHandle = int;

// Enumerated saved-host metadata. There is deliberately NO password field, by
// construction: stored FTP passwords never cross the MCP boundary (mcp-spec.md
// D-05, C.4.2). `savePassword` only reports whether a headless open is possible.
struct BookmarkInfo
{
    BookmarkHandle handle = 0;
    std::string name;
    std::string host;
    int port = 0;
    std::string user;
    int protocol = 0; // 0 = FTP, 1 = FTPS (mcp-spec.md C.4.2)
    bool savePassword = false;
};

struct BookmarkList
{
    bool ok = false;
    std::string errorCode;
    std::vector<BookmarkInfo> items;
};

struct OpenResult
{
    bool ok = false;
    std::string errorCode;
    bool connected = false;
    std::string initialPath;
};

// One audit-log record (mcp-spec.md C.6.4). It carries the tool name, the
// outcome, a secret-free detail string (normalized paths, bookmark handle+name)
// — never a password, token, or decrypted secret — and, for a byte-bearing
// operation (copy/move/delete/transfer), the byte count. The IMcpAudit seam
// receives these; T4.4 gives them a rotating append-only file.
struct AuditEntry
{
    std::string tool;
    std::string outcome;
    std::string detail;
    // Bytes processed by a byte-bearing op; -1 means "not applicable" (listing,
    // stat, mkdir, a rejection) so the sink can omit the field rather than log 0.
    long long bytes = -1;
};

} // namespace mcp
