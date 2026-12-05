// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Coarse path classification (mcp-spec.md C.3.4), declared in path_kind.h.
// Engine invariant (T0.2): standard library only, and no dependence on `char`
// signedness — case folding reads each byte as its unsigned value so the
// plug-in build (/J) and the console test agree byte-for-byte.
//
//****************************************************************************

#include "path_kind.h"

namespace mcp
{

namespace
{

// Lower-cases an ASCII byte without ever observing a negative `char`.
inline char LowerAscii(char c)
{
    unsigned char u = static_cast<unsigned char>(c);
    if (u >= 'A' && u <= 'Z')
        u = static_cast<unsigned char>(u - 'A' + 'a');
    return static_cast<char>(u);
}

// Case-insensitive ASCII prefix test. Used only for the fixed scheme literals,
// so a plain byte-wise fold is sufficient.
bool StartsWithCi(const std::string& s, const char* prefix)
{
    size_t i = 0;
    for (; prefix[i] != '\0'; ++i)
    {
        if (i >= s.size())
            return false;
        if (LowerAscii(s[i]) != prefix[i])
            return false;
    }
    return true;
}

bool IsAsciiLetter(char c)
{
    unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z');
}

} // namespace

PathKind ClassifyPathKind(const std::string& raw)
{
    if (raw.empty())
        return PathKind::Unknown;

    // ftp:// or ftps:// — the FTP plug-in owns the actual parsing (C.3.4); the
    // engine only needs to recognize the scheme to route the call.
    if (StartsWithCi(raw, "ftp://") || StartsWithCi(raw, "ftps://"))
        return PathKind::Ftp;

    // Reject a Win32 device namespace (\\.\ or \\?\) outright; a client must not
    // smuggle one in (T1.4 does the full rejection, but keep it off the Disk
    // path from the start).
    if (raw.size() >= 4 && (raw[0] == '\\' || raw[0] == '/') &&
        (raw[1] == '\\' || raw[1] == '/') && (raw[2] == '.' || raw[2] == '?') &&
        (raw[3] == '\\' || raw[3] == '/'))
    {
        return PathKind::Unknown;
    }

    // UNC share: \\server\share\... (at least two leading separators then a name).
    if (raw.size() >= 3 && (raw[0] == '\\' || raw[0] == '/') &&
        (raw[1] == '\\' || raw[1] == '/') && raw[2] != '\\' && raw[2] != '/')
    {
        return PathKind::Disk;
    }

    // Drive-absolute: X:\ or X:/ . A bare "X:" (drive-relative) is ambiguous and
    // rejected (C.3.4).
    if (raw.size() >= 3 && IsAsciiLetter(raw[0]) && raw[1] == ':' &&
        (raw[2] == '\\' || raw[2] == '/'))
    {
        return PathKind::Disk;
    }

    // Everything else (relative, scheme-less, bare drive) is ambiguous for T0.2.
    return PathKind::Unknown;
}

PathSpec MakePathSpec(const std::string& raw)
{
    PathSpec spec;
    spec.raw = raw;
    spec.kind = ClassifyPathKind(raw);
    return spec;
}

} // namespace mcp
