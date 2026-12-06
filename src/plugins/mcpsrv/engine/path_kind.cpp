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

#include <string>
#include <vector>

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

bool IsAsciiDigit(char c)
{
    unsigned char u = static_cast<unsigned char>(c);
    return u >= '0' && u <= '9';
}

// Upper-cases an ASCII byte (drive-letter canonicalization) without ever
// observing a negative `char`, so /J and the console test agree byte-for-byte.
char UpperAscii(char c)
{
    unsigned char u = static_cast<unsigned char>(c);
    if (u >= 'a' && u <= 'z')
        u = static_cast<unsigned char>(u - 'a' + 'A');
    return static_cast<char>(u);
}

// Case-folds a whole string to lower ASCII for case-insensitive path comparison;
// Windows file systems are case-insensitive, so confinement must be too.
std::string LowerAsciiString(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i)
        out.push_back(LowerAscii(s[i]));
    return out;
}

// Rejects a single normalized path component that carries a wildcard or a
// character Win32 forbids in a name (control bytes, <>"|?*), or that is an 8.3
// short name ('~' immediately before a digit) the lexical engine cannot expand
// to its long form (mcp-spec.md C.6.3). Returns a stable reason code, or nullptr
// when the component is clean. The ':' and '\\'/'/'/'.' forms are handled by the
// caller before a component ever reaches here.
const char* RejectComponent(const std::string& component)
{
    for (size_t i = 0; i < component.size(); ++i)
    {
        unsigned char u = static_cast<unsigned char>(component[i]);
        if (u < 0x20)
            return "invalidChar";
        if (u == '<' || u == '>' || u == '"' || u == '|' || u == '?' || u == '*')
            return "invalidChar";
        if (u == '~' && i + 1 < component.size() && IsAsciiDigit(component[i + 1]))
            return "shortName8dot3";
    }
    return nullptr;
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

bool ParseFtpUrl(const std::string& raw, FtpUrlParts& out)
{
    out = FtpUrlParts{};

    // Scheme (case-insensitive); the authority begins just past "://". Record
    // whether the scheme was ftps: the resolver then refuses a plaintext bookmark
    // rather than send the stored credential in the clear (mcp-spec.md D-05).
    size_t authStart;
    if (StartsWithCi(raw, "ftp://"))
        authStart = 6;
    else if (StartsWithCi(raw, "ftps://"))
    {
        authStart = 7;
        out.secure = true;
    }
    else
        return false;

    // The authority runs to the first '/' after the scheme (or the end of the
    // string); that '/' and everything after it is the remote path. A URL with no
    // path lists/acts on the login directory, represented as "/".
    size_t slash = raw.find('/', authStart);
    std::string authority = (slash == std::string::npos) ? raw.substr(authStart)
                                                         : raw.substr(authStart, slash - authStart);
    out.remotePath = (slash == std::string::npos) ? std::string("/") : raw.substr(slash);

    // Split an optional "userinfo@" off the front. Userinfo is "user" or
    // "user:password"; the password is intentionally dropped (a headless open uses
    // only the bookmark's stored credential, D-05). rfind so a '@' inside a
    // password cannot be mistaken for the delimiter.
    std::string hostport = authority;
    size_t at = authority.rfind('@');
    if (at != std::string::npos)
    {
        std::string userinfo = authority.substr(0, at);
        hostport = authority.substr(at + 1);
        size_t colon = userinfo.find(':');
        out.user = (colon == std::string::npos) ? userinfo : userinfo.substr(0, colon);
    }

    // host[:port]: a single ':' separates an FTP host from its port, so everything
    // before the last ':' is the host. A missing, empty, non-numeric, or
    // out-of-range port leaves out.port == 0 so the caller applies the default (21).
    size_t pc = hostport.rfind(':');
    if (pc != std::string::npos)
    {
        out.host = hostport.substr(0, pc);
        std::string portStr = hostport.substr(pc + 1);
        bool allDigits = !portStr.empty();
        for (size_t i = 0; i < portStr.size(); ++i)
            if (!IsAsciiDigit(portStr[i]))
            {
                allDigits = false;
                break;
            }
        if (allDigits)
        {
            long p = 0;
            for (size_t i = 0; i < portStr.size() && p <= 65535; ++i)
                p = p * 10 + (portStr[i] - '0');
            if (p >= 1 && p <= 65535)
                out.port = static_cast<int>(p);
        }
    }
    else
    {
        out.host = hostport;
    }

    return !out.host.empty();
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

bool NormalizeDiskPath(const std::string& raw, std::string& out, std::string& reason)
{
    out.clear();
    reason.clear();

    // Fold forward slashes so the rest of the routine reasons about one separator.
    std::string path;
    path.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i)
        path.push_back(raw[i] == '/' ? '\\' : raw[i]);

    // Reject the Win32 device namespace outright (\\.\ or \\?\): a client must not
    // smuggle in a path that bypasses normalization (mcp-spec.md C.3.4).
    // ClassifyPathKind already screens these off the Disk route; re-check so a
    // direct caller cannot slip one past confinement.
    if (path.size() >= 4 && path[0] == '\\' && path[1] == '\\' &&
        (path[2] == '.' || path[2] == '?') && path[3] == '\\')
    {
        reason = "devicePath";
        return false;
    }

    const bool isUnc = path.size() >= 3 && path[0] == '\\' && path[1] == '\\' && path[2] != '\\';

    std::string prefix;   // fixed, non-collapsible head: "\\?\C:" or "\\?\UNC\server\share"
    size_t restStart = 0; // index where the collapsible component list begins
    if (isUnc)
    {
        // Parse \\server\share; both are mandatory. A ':' anywhere in a UNC path is
        // an alternate data stream or a stray drive colon — neither is valid here.
        if (path.find(':') != std::string::npos)
        {
            reason = "streamPath";
            return false;
        }
        const size_t serverStart = 2;
        const size_t serverEnd = path.find('\\', serverStart);
        if (serverEnd == std::string::npos || serverEnd == serverStart)
        {
            reason = "incompleteUnc";
            return false;
        }
        const size_t shareStart = serverEnd + 1;
        const size_t shareEnd = path.find('\\', shareStart);
        const std::string server = path.substr(serverStart, serverEnd - serverStart);
        const std::string share = (shareEnd == std::string::npos)
                                      ? path.substr(shareStart)
                                      : path.substr(shareStart, shareEnd - shareStart);
        if (share.empty())
        {
            reason = "incompleteUnc";
            return false;
        }
        prefix = "\\\\?\\UNC\\" + server + "\\" + share;
        restStart = (shareEnd == std::string::npos) ? path.size() : shareEnd + 1;
    }
    else
    {
        // Drive-absolute: X:\... . A bare drive, relative, or scheme-less form is
        // rejected (mcp-spec.md C.3.4). The only legal ':' is the drive colon at
        // index 1; a further ':' is an alternate data stream.
        if (!(path.size() >= 3 && IsAsciiLetter(path[0]) && path[1] == ':' && path[2] == '\\'))
        {
            reason = "relativePath";
            return false;
        }
        if (path.find(':', 2) != std::string::npos)
        {
            reason = "streamPath";
            return false;
        }
        prefix = std::string("\\\\?\\") + UpperAscii(path[0]) + ":";
        restStart = 3;
    }

    // Split the remainder on '\' and resolve '.'/'..' lexically, rejecting any
    // component the confinement boundary cannot admit.
    std::vector<std::string> components;
    size_t i = restStart;
    while (true)
    {
        const size_t sep = path.find('\\', i);
        const size_t end = (sep == std::string::npos) ? path.size() : sep;
        const std::string component = path.substr(i, end - i);
        if (!component.empty() && component != ".")
        {
            if (component == "..")
            {
                if (components.empty())
                {
                    reason = "escapesRoot"; // '..' would climb above the drive/share root
                    return false;
                }
                components.pop_back();
            }
            else
            {
                const char* bad = RejectComponent(component);
                if (bad != nullptr)
                {
                    reason = bad;
                    return false;
                }
                components.push_back(component);
            }
        }
        if (sep == std::string::npos)
            break;
        i = sep + 1;
    }

    // Reassemble. The bare drive root keeps a trailing separator so it reads as a
    // path ("\\?\C:\"); deeper paths and every UNC path carry none.
    out = prefix;
    for (size_t c = 0; c < components.size(); ++c)
    {
        out.push_back('\\');
        out += components[c];
    }
    if (components.empty() && !isUnc)
        out.push_back('\\');
    return true;
}

RootAllowlist ParseRootAllowlist(const std::string& config, bool readBeyondRoots)
{
    RootAllowlist allow;
    allow.readBeyondRoots = readBeyondRoots;

    size_t i = 0;
    while (i < config.size())
    {
        // Tokens are separated by newline, carriage return, or ';'.
        size_t end = i;
        while (end < config.size() && config[end] != '\n' && config[end] != '\r' && config[end] != ';')
            ++end;
        std::string token = config.substr(i, end - i);

        // Trim leading/trailing ASCII spaces and tabs.
        size_t b = 0;
        while (b < token.size() && (token[b] == ' ' || token[b] == '\t'))
            ++b;
        size_t e = token.size();
        while (e > b && (token[e - 1] == ' ' || token[e - 1] == '\t'))
            --e;
        token = token.substr(b, e - b);

        if (!token.empty() && ClassifyPathKind(token) == PathKind::Disk)
        {
            std::string norm;
            std::string reason;
            if (NormalizeDiskPath(token, norm, reason))
                allow.roots.push_back(norm); // a root that will not normalize is dropped
        }
        i = (end < config.size()) ? end + 1 : end;
    }
    return allow;
}

bool IsDiskPathAllowed(const std::string& normalizedPath, const RootAllowlist& allowlist,
                       PathAccess access)
{
    // A read outside the allowlist is permitted only when the host opted in; a
    // write is always confined (mcp-spec.md C.6.3).
    if (access == PathAccess::Read && allowlist.readBeyondRoots)
        return true;

    // Compare case-insensitively and without a trailing separator, so a root and
    // its own path match and a match lands only on a component boundary.
    std::string path = LowerAsciiString(normalizedPath);
    if (!path.empty() && path.back() == '\\')
        path.pop_back();

    for (size_t r = 0; r < allowlist.roots.size(); ++r)
    {
        std::string root = LowerAsciiString(allowlist.roots[r]);
        if (!root.empty() && root.back() == '\\')
            root.pop_back();
        if (root.empty())
            continue;
        if (path == root)
            return true;
        if (path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
            path[root.size()] == '\\')
            return true;
    }
    return false;
}

} // namespace mcp
