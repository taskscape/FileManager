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

// The six operations below all report the honest, non-attempting status until
// the C.4.3 methods land on a later interface version; no credential or FTP
// state is touched here. Parameter names are omitted to keep /W4 /WX clean while
// the bodies are placeholders; they return once the real calls are wired in.

mcp::OpenResult CFtpOpsBridge::Open(mcp::BookmarkHandle)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpenResult out;
    out.ok = false;
    out.errorCode = OperationUnavailableCode(r);
    return out;
}

mcp::ListResult CFtpOpsBridge::List(mcp::BookmarkHandle, const std::string&)
{
    CFtpAutomationResolution r = Resolve();
    mcp::ListResult out;
    out.ok = false;
    out.errorCode = OperationUnavailableCode(r);
    return out;
}

mcp::OpResult CFtpOpsBridge::Download(mcp::BookmarkHandle, const std::string&, const mcp::PathSpec&,
                                      const mcp::OpFlags&, mcp::IMcpProgress&)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpResult out;
    out.ok = false;
    out.errorCode = OperationUnavailableCode(r);
    return out;
}

mcp::OpResult CFtpOpsBridge::Upload(mcp::BookmarkHandle, const mcp::PathSpec&, const std::string&,
                                    const mcp::OpFlags&, mcp::IMcpProgress&)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpResult out;
    out.ok = false;
    out.errorCode = OperationUnavailableCode(r);
    return out;
}

mcp::OpResult CFtpOpsBridge::Delete(mcp::BookmarkHandle, const std::string&, const mcp::OpFlags&,
                                    mcp::IMcpProgress&)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpResult out;
    out.ok = false;
    out.errorCode = OperationUnavailableCode(r);
    return out;
}

mcp::OpResult CFtpOpsBridge::MakeDir(mcp::BookmarkHandle, const std::string&)
{
    CFtpAutomationResolution r = Resolve();
    mcp::OpResult out;
    out.ok = false;
    out.errorCode = OperationUnavailableCode(r);
    return out;
}
