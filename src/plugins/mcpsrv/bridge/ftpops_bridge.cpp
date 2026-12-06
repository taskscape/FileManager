// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Implementation of the mcp::IFtpOps adapter over IFTPAutomation (mcp-spec.md
// C.4 / T3.2). See ftpops_bridge.h for the design and the headless/honest-status
// contract. SDK-free; builds with PrecompiledHeader=NotUsing so the same source
// compiles into mcpsrv.spl and into the T3.2 probe.
//
//****************************************************************************

#include "bridge/ftpops_bridge.h"

#include <cstdio> // std::snprintf for the ISO-8601 listing-time formatter
#include <vector>

// Real resolution: ask for the contract we were built for and step down no
// further than v2 (the first version with enumeration). A test overrides this,
// so the live ftp.spl path runs only inside the plug-in.
CFtpAutomationResolution CFtpOpsBridge::Resolve()
{
    return ResolveFtpAutomation(FTP_AUTOMATION_VERSION_CURRENT, FTP_AUTOMATION_VERSION_2);
}

namespace
{

// Project one privacy-filtered FTPBookmarkInfo onto the engine's BookmarkInfo.
// FTPBookmarkInfo carries no password field, so none can be copied here; this is
// the structural guarantee that a stored credential never reaches the MCP
// surface (mcp-spec.md C.4.2, D-05).
mcp::BookmarkInfo MapBookmark(const FTPBookmarkInfo& in)
{
    mcp::BookmarkInfo out;
    out.handle = in.handle;
    out.name = in.name;
    out.host = in.host;
    out.port = in.port;
    out.user = in.user;
    out.protocol = in.protocol;
    out.savePassword = (in.savePassword != 0);
    return out;
}

// Honest error code for an operation the resolved interface cannot perform yet:
// "ftpUnavailable" when ftp.spl / the interface is absent, "notImplemented" when
// the interface resolves but the operation methods (C.4.3) are not in it.
const char* OperationUnavailableCode(const CFtpAutomationResolution& r)
{
    return r.IsAvailable() ? "notImplemented" : "ftpUnavailable";
}

// The resolved interface can perform the headless operations (mcp-spec.md C.4.3)
// only when it is present AND new enough to carry the v3 vtable. Enumeration
// (C.4.2) floors at v2; the operations need v3, so an older ftp.spl that only
// speaks v2 is treated as "notImplemented" here rather than having its vtable
// called past the slots it actually has -- the ABI-freeze contract (C.4.1).
bool SupportsOperations(const CFtpAutomationResolution& r)
{
    return r.IsAvailable() && r.iface != NULL && r.negotiatedVersion >= FTP_AUTOMATION_VERSION_3;
}

// The engine's (ok, errorCode) contract (mcp-spec.md C.3.5) carried as a small
// POD so each mapping site stays one line. `code` is a stable, secret-free
// string literal; it is "" only when ok.
struct FtpOpStatus
{
    bool ok;
    const char* code;
};

// Map a v3 FTPAutoResult onto the engine contract. Only ftpAutoOK is a success;
// every other code becomes a stable string, reusing the disk backend's
// vocabulary (notFound/accessDenied/alreadyExists/ioError/cancelled) where a
// direct analogue exists so an FTP failure reads the same as a local one. A
// partial transfer is a FAILURE with code "partial": the model keeps an
// errorCode only when !ok, and "not everything transferred" is not success. An
// unrecognized value is treated as an internal error, never silently ok.
FtpOpStatus MapFtpResult(int result)
{
    switch (result)
    {
    case ftpAutoOK:                  return FtpOpStatus{ true, "" };
    case ftpAutoPartial:             return FtpOpStatus{ false, "partial" };
    case ftpAutoInteractiveRequired: return FtpOpStatus{ false, "interactiveRequired" };
    case ftpAutoAuthFailed:          return FtpOpStatus{ false, "authFailed" };
    case ftpAutoConnectFailed:       return FtpOpStatus{ false, "connectFailed" };
    case ftpAutoAccessDenied:        return FtpOpStatus{ false, "accessDenied" };
    case ftpAutoNotFound:            return FtpOpStatus{ false, "notFound" };
    case ftpAutoAlreadyExists:       return FtpOpStatus{ false, "alreadyExists" };
    case ftpAutoLocalIOError:        return FtpOpStatus{ false, "ioError" };
    case ftpAutoTimeout:             return FtpOpStatus{ false, "timeout" };
    case ftpAutoCancelled:           return FtpOpStatus{ false, "cancelled" };
    case ftpAutoProtocolError:       return FtpOpStatus{ false, "protocolError" };
    case ftpAutoInvalidArg:          return FtpOpStatus{ false, "invalidArg" };
    case ftpAutoNotImplemented:      return FtpOpStatus{ false, "notImplemented" };
    case ftpAutoInternalError:       return FtpOpStatus{ false, "internalError" };
    default:                         return FtpOpStatus{ false, "internalError" };
    }
}

// Translate the engine's per-call guard flags into the ABI FTP_AUTO_FLAG_*
// bitmask. allowDelete is enforced by the engine BEFORE Delete is ever reached
// (D-07), so it is not forwarded; only overwrite and recursive shape the
// backend. RESUME has no engine flag yet, so it is never set here.
int ToAbiFlags(const mcp::OpFlags& flags)
{
    int abi = 0;
    if (flags.overwrite)
        abi |= FTP_AUTO_FLAG_OVERWRITE;
    if (flags.recursive)
        abi |= FTP_AUTO_FLAG_RECURSIVE;
    return abi;
}

// Format a Unix UTC timestamp as the engine's ISO-8601 string, byte-for-byte the
// same shape as the disk backend's Iso8601FromFileTime so an ftp: and a disk
// listing read identically (mcp-spec.md C.3.3). A non-positive time means the
// server supplied none (IFTPListSink documents 0 for "no usable timestamp"), so
// the field is left empty rather than reported as the 1970 epoch.
std::string Iso8601FromUnixTime(__int64 unixTimeSeconds)
{
    if (unixTimeSeconds <= 0)
        return std::string();
    // 1970 (Unix) to 1601 (FILETIME) is 11644473600 seconds; FILETIME counts
    // 100-ns ticks, hence the *10,000,000.
    const unsigned __int64 ticks =
        (static_cast<unsigned __int64>(unixTimeSeconds) + 11644473600ULL) * 10000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&ft, &st))
        return std::string();
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond));
    return std::string(buf);
}

// Forwards the engine's progress/cancel sink to the FTP automation callback the
// v3 operations expect. One instance lives on the stack for the duration of a
// single bridge call, on the calling thread; it copies no path or credential --
// IFTPAutoProgress carries only a cooperative-stop flag and byte counts.
class CProgressAdapter : public IFTPAutoProgress
{
public:
    explicit CProgressAdapter(mcp::IMcpProgress& progress) : progress_(progress) {}
    bool WINAPI StopRequested() override { return progress_.StopRequested(); }
    void WINAPI OnProgress(unsigned __int64 done, unsigned __int64 total) override
    {
        // The per-operation item label is added by the engine tool that owns the
        // request id; this low-level forwarder knows only the byte counts.
        progress_.Report(static_cast<uint64_t>(done), static_cast<uint64_t>(total), std::wstring());
    }

private:
    mcp::IMcpProgress& progress_;
};

// Collects a v3 List() callback stream into the engine's ListResult entries,
// projecting each child the same way the disk backend does: kind = Ftp (every
// child of an ftp: listing is an ftp: entry), a directory reports size 0 and the
// DIRECTORY attribute, a file reports its byte size, and an unknown size (-1,
// not representable unsigned) is normalized to 0.
class CListSinkAdapter : public IFTPListSink
{
public:
    explicit CListSinkAdapter(std::vector<mcp::FileEntry>& entries) : entries_(entries) {}
    void WINAPI AddEntry(const char* nameUtf8, bool isDir, __int64 size,
                         __int64 modifiedUnixTime) override
    {
        mcp::FileEntry e;
        e.name = (nameUtf8 != NULL) ? std::string(nameUtf8) : std::string();
        e.kind = mcp::PathKind::Ftp;
        e.size = (isDir || size < 0) ? 0u : static_cast<uint64_t>(size);
        e.attrs = isDir ? static_cast<uint32_t>(FILE_ATTRIBUTE_DIRECTORY)
                        : static_cast<uint32_t>(FILE_ATTRIBUTE_NORMAL);
        e.mtime = Iso8601FromUnixTime(modifiedUnixTime);
        entries_.push_back(e);
    }

private:
    std::vector<mcp::FileEntry>& entries_;
};

// Open a headless session, run one operation against it, and ALWAYS close it, so
// a session is never leaked and the operation runs only with a live one. An
// OpenSession failure (bad handle, interactiveRequired, connect/auth) becomes
// the operation result directly and the op is never called. The session is an
// opaque int the ABI issues; the bridge never sees a hostname or credential
// (mcp-spec.md C.4.2).
template <typename TOp>
FtpOpStatus WithSession(IFTPAutomation* iface, mcp::BookmarkHandle handle,
                        IFTPAutoProgress* sessionProgress, TOp&& op)
{
    int session = 0;
    const FtpOpStatus opened = MapFtpResult(iface->OpenSession(handle, sessionProgress, &session));
    if (!opened.ok)
        return opened;
    const FtpOpStatus status = MapFtpResult(op(session));
    iface->CloseSession(session);
    return status;
}

} // namespace

mcp::BookmarkList CFtpOpsBridge::ListBookmarks()
{
    mcp::BookmarkList out;
    CFtpAutomationResolution r = Resolve();
    if (!r.IsAvailable())
    {
        // Clean "FTP unavailable" -- never a crash -- when ftp.spl is absent, too
        // old to enumerate (no v2), or missing the export (mcp-spec.md C.4.1).
        out.ok = false;
        out.errorCode = "ftpUnavailable";
        return out;
    }

    // Count-only query first, then fill a right-sized buffer. EnumBookmarks
    // returns the TOTAL, so clamp to what we sized for in case the list changed
    // between the two calls (defence in depth).
    int total = r.iface->EnumBookmarks(NULL, 0);
    if (total < 0)
        total = 0;
    if (total > 0)
    {
        std::vector<FTPBookmarkInfo> buf(static_cast<size_t>(total));
        int filled = r.iface->EnumBookmarks(buf.data(), total);
        int n = (filled < total) ? filled : total;
        if (n < 0)
            n = 0;
        out.items.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i)
            out.items.push_back(MapBookmark(buf[static_cast<size_t>(i)]));
    }
    out.ok = true;
    return out;
}

// The six operations below drive the v3 headless vtable (mcp-spec.md C.4.3)
// through an OpenSession -> op -> CloseSession transaction. When the interface
// cannot be resolved, or resolves but is older than v3, each returns the honest,
// non-attempting status ("ftpUnavailable" / "notImplemented") without touching
// any credential or FTP state. No stored password ever crosses this boundary:
// the ABI addresses a session by an opaque int and decrypts internally (C.4.2).

mcp::OpenResult CFtpOpsBridge::Open(mcp::BookmarkHandle handle)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpenResult out;
    if (!SupportsOperations(r))
    {
        out.ok = false;
        out.errorCode = OperationUnavailableCode(r);
        return out;
    }
    // ftp_open proves a headless session can be established with the stored
    // credentials, then closes it immediately; no listing or transfer is implied.
    // In the engine-reuse model a session is credential-ready rather than holding
    // a persistent control socket (each operation self-connects), so a successful
    // open reports connected=true with no initialPath to fetch (mcp-spec.md C.4.3).
    int session = 0;
    const FtpOpStatus opened = MapFtpResult(r.iface->OpenSession(handle, NULL, &session));
    if (!opened.ok)
    {
        out.ok = false;
        out.errorCode = opened.code;
        return out;
    }
    r.iface->CloseSession(session);
    out.ok = true;
    out.connected = true;
    return out;
}

mcp::ListResult CFtpOpsBridge::List(mcp::BookmarkHandle handle, const std::string& remotePath)
{
    CFtpAutomationResolution r = Resolve();
    mcp::ListResult out;
    if (!SupportsOperations(r))
    {
        out.ok = false;
        out.errorCode = OperationUnavailableCode(r);
        return out;
    }
    CListSinkAdapter sink(out.entries);
    const FtpOpStatus status = WithSession(r.iface, handle, NULL,
        [&](int session) { return r.iface->List(session, remotePath.c_str(), &sink); });
    if (!status.ok)
    {
        out.entries.clear(); // a failed listing yields no partial entries
        out.ok = false;
        out.errorCode = status.code;
        return out;
    }
    out.ok = true;
    return out;
}

mcp::OpResult CFtpOpsBridge::Download(mcp::BookmarkHandle handle, const std::string& remote,
                                      const mcp::PathSpec& local, const mcp::OpFlags& flags,
                                      mcp::IMcpProgress& progress)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpResult out;
    if (!SupportsOperations(r))
    {
        out.ok = false;
        out.errorCode = OperationUnavailableCode(r);
        return out;
    }
    CProgressAdapter prog(progress);
    // Prefer the \\?\-normalized long path (T1.4) when the engine supplied one.
    const std::string& localPath = local.normalized.empty() ? local.raw : local.normalized;
    const FtpOpStatus status = WithSession(r.iface, handle, &prog,
        [&](int session) {
            return r.iface->Download(session, remote.c_str(), localPath.c_str(),
                                     ToAbiFlags(flags), &prog);
        });
    out.ok = status.ok;
    if (!status.ok)
        out.errorCode = status.code;
    return out;
}

mcp::OpResult CFtpOpsBridge::Upload(mcp::BookmarkHandle handle, const mcp::PathSpec& local,
                                    const std::string& remote, const mcp::OpFlags& flags,
                                    mcp::IMcpProgress& progress)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpResult out;
    if (!SupportsOperations(r))
    {
        out.ok = false;
        out.errorCode = OperationUnavailableCode(r);
        return out;
    }
    CProgressAdapter prog(progress);
    const std::string& localPath = local.normalized.empty() ? local.raw : local.normalized;
    const FtpOpStatus status = WithSession(r.iface, handle, &prog,
        [&](int session) {
            return r.iface->Upload(session, localPath.c_str(), remote.c_str(),
                                   ToAbiFlags(flags), &prog);
        });
    out.ok = status.ok;
    if (!status.ok)
        out.errorCode = status.code;
    return out;
}

mcp::OpResult CFtpOpsBridge::Delete(mcp::BookmarkHandle handle, const std::string& remote,
                                    const mcp::OpFlags& flags, mcp::IMcpProgress& progress)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpResult out;
    if (!SupportsOperations(r))
    {
        out.ok = false;
        out.errorCode = OperationUnavailableCode(r);
        return out;
    }
    CProgressAdapter prog(progress);
    const FtpOpStatus status = WithSession(r.iface, handle, &prog,
        [&](int session) { return r.iface->Delete(session, remote.c_str(), ToAbiFlags(flags), &prog); });
    out.ok = status.ok;
    if (!status.ok)
        out.errorCode = status.code;
    else
        out.flag = true; // deleted (mcp-spec.md C.3.3)
    return out;
}

mcp::OpResult CFtpOpsBridge::MakeDir(mcp::BookmarkHandle handle, const std::string& remote)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpResult out;
    if (!SupportsOperations(r))
    {
        out.ok = false;
        out.errorCode = OperationUnavailableCode(r);
        return out;
    }
    const FtpOpStatus status = WithSession(r.iface, handle, NULL,
        [&](int session) { return r.iface->MakeDir(session, remote.c_str()); });
    out.ok = status.ok;
    if (!status.ok)
        out.errorCode = status.code;
    else
        out.flag = true; // created (mcp-spec.md C.3.3)
    return out;
}
