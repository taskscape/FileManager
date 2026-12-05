// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Coarse path classification for the MCP protocol engine (mcp-spec.md C.3.4).
// T0.2 needs only enough to route a tool call: tell an ftp:/ftps: path from a
// disk (local or UNC) path, and reject the obviously ambiguous forms so the
// dispatcher has a kind to act on.
//
// TODO(T1.4): this is NOT the confinement boundary. Full normalization to the
// \\?\ form, resolution of `..`/8.3/symlink/junction targets, device-path
// rejection, and root-allowlist enforcement all land in T1.4; until then a
// Disk classification means "looks like a Windows path", not "safe to write".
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
// empty until T1.4 produces the confinement-checked \\?\ form.
PathSpec MakePathSpec(const std::string& raw);

// Strips URL userinfo ("user:password@") from every "scheme://authority" span in
// a string, leaving "scheme://<redacted>@host/...". This is the structural
// guarantee that an audited detail can never carry an FTP credential (mcp-spec.md
// D-05, C.6.4); a string with no such span is returned unchanged.
std::string RedactSecretsForAudit(const std::string& detail);

} // namespace mcp
