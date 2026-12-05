// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Path classification, normalization, and confinement for the MCP protocol
// engine (mcp-spec.md C.3.4, C.6.3). ClassifyPathKind tells an ftp:/ftps: path
// from a disk (local or UNC) path and rejects the obviously ambiguous forms so
// the dispatcher has a kind to act on. T1.4 adds the confinement boundary:
// NormalizeDiskPath produces the canonical \\?\ form and rejects the forms that
// cannot be safely confined, and ParseRootAllowlist/IsDiskPathAllowed enforce the
// configured root allowlist.
//
// Normalization here is purely lexical (no filesystem access) so it is
// deterministic and testable against the host-independent engine. The live-FS
// resolution of real 8.3 short names and symlink/junction targets, and the
// re-check of confinement on the resolved path, is a T2.1 operation-time concern
// (fileops_win) that reuses IsDiskPathAllowed; the engine rejects the lexical
// escape forms up front (device namespace, alternate data streams, relative/bare
// drive, `..` above the root, and 8.3 short-name components).
//
// Engine invariant (mcp-spec.md T0.2): standard library only, and no dependence
// on `char` signedness.
//
//****************************************************************************

#pragma once

#include <string>

#include "mcp_model.h"

namespace mcp
{

// Classifies a raw path string into a PathKind. Returns PathKind::Unknown for
// empty, relative, or device forms that T0.2 will not route. Case-insensitive
// for the ftp:/ftps: scheme and the drive letter.
PathKind ClassifyPathKind(const std::string& raw);

// Builds a PathSpec from a raw string, filling in its kind. `normalized` stays
// empty; a disk caller fills it via NormalizeDiskPath once it needs the
// confinement-checked \\?\ form.
PathSpec MakePathSpec(const std::string& raw);

// Normalizes a disk path (local or UNC) to the engine's canonical confinement
// form: '/' folded to '\', '.'/'..' resolved lexically, and a \\?\ (or \\?\UNC\)
// long-path prefix applied, with the drive letter upper-cased. Returns false and
// sets `reason` to a stable code string for a form that cannot be safely
// confined — a device namespace (devicePath), an alternate data stream or stray
// ':' (streamPath), a relative or bare-drive path (relativePath), an incomplete
// UNC share (incompleteUnc), a '..' escaping above the root (escapesRoot), an 8.3
// short-name component the engine cannot expand without the filesystem
// (shortName8dot3), or a wildcard/illegal character (invalidChar). On success
// `out` holds the normalized path. Precondition: ClassifyPathKind(raw) == Disk.
// Purely lexical: performs no filesystem access (T2.1 resolves real 8.3/symlink
// targets and re-checks confinement before writing).
bool NormalizeDiskPath(const std::string& raw, std::string& out, std::string& reason);

// Parses the configured allowlist string (newline- or ';'-separated disk roots,
// mcp-spec.md C.7) into normalized roots; a token that is not a disk path or
// cannot be normalized is skipped. `readBeyondRoots` carries the ReadBeyondRoots
// setting.
RootAllowlist ParseRootAllowlist(const std::string& config, bool readBeyondRoots);

// True when a normalized disk path lies within the allowlist for the given
// access: a write must be within a root; a read must be within a root unless
// readBeyondRoots is set. Matching is case-insensitive and at a path-component
// boundary, so "\\?\C:\work" admits "\\?\C:\work\sub" but never
// "\\?\C:\work-other" (mcp-spec.md C.6.3). `normalizedPath` MUST be a
// NormalizeDiskPath output.
bool IsDiskPathAllowed(const std::string& normalizedPath, const RootAllowlist& allowlist,
                       PathAccess access);

// Strips URL userinfo ("user:password@") from every "scheme://authority" span in
// a string, leaving "scheme://<redacted>@host/...". This is the structural
// guarantee that an audited detail can never carry an FTP credential (mcp-spec.md
// D-05, C.6.4); a string with no such span is returned unchanged.
std::string RedactSecretsForAudit(const std::string& detail);

} // namespace mcp
