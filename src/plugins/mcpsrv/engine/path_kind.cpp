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

std::string RedactSecretsForAudit(const std::string& detail)
{
    // Centralize the D-05 guarantee: whatever a caller passes as an audit detail,
    // remove any URL userinfo so a stored FTP password can never reach the log.
    // Only "user:password@" inside a "scheme://authority" span is dropped; the
    // scheme, host, and path survive. Non-URL details (bookmark handles, counts,
    // disk paths, error codes) contain no "://" and are returned verbatim. All
    // comparisons are against positive ASCII bytes, so nothing depends on `char`
    // signedness (/J and the console test agree byte-for-byte).
    std::string out;
    out.reserve(detail.size());
    size_t i = 0;
    while (i < detail.size())
    {
        if (detail.compare(i, 3, "://") != 0)
        {
            out.push_back(detail[i]);
            ++i;
            continue;
        }
        out.append("://");
        i += 3;
        // The authority runs to the first '/', '?' or '#'; a '@' within it ends
        // the userinfo we must drop.
        size_t authEnd = i;
        size_t at = std::string::npos;
        while (authEnd < detail.size())
        {
            char c = detail[authEnd];
            if (c == '/' || c == '?' || c == '#')
                break;
            if (c == '@' && at == std::string::npos)
                at = authEnd;
            ++authEnd;
        }
        if (at != std::string::npos)
        {
            out.append("<redacted>");
            out.append(detail, at, authEnd - at); // keep "@host[:port]"
        }
        else
        {
            out.append(detail, i, authEnd - i); // no userinfo: authority verbatim
        }
        i = authEnd;
    }
    return out;
}

} // namespace mcp
