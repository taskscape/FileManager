// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP FTP-ops bridge probe (mcp-spec.md task T3.2 / C.4.2, C.4.3).
//
// Compiled and run by tools/test-mcp-ftpops-bridge.ps1. It builds mcpsrv's REAL
// bridge source (src/plugins/mcpsrv/bridge/ftpops_bridge.cpp) together with the
// resolver it depends on, and drives CFtpOpsBridge against a FAKE IFTPAutomation
// -- no ftp.spl is present -- through the bridge's resolution seam. That proves,
// in-process and in both architectures:
//
//   1. enumeration mapping: FTPBookmarkInfo -> mcp::BookmarkInfo carries
//      handle/name/host/port/user/protocol/savePassword, and the anonymous and
//      stored/absent-password cases map as specified;
//   2. the privacy invariant holds by construction (FTPBookmarkInfo and
//      mcp::BookmarkInfo have no password field -- nothing to leak, C.4.2/D-05);
//   3. the not-yet-implemented operations (C.4.3) report an honest,
//      non-attempting status -- "notImplemented" while the interface is present,
//      "ftpUnavailable" when ftp.spl is absent -- and never crash.
//
// A fake interface is used rather than the real ftp.spl because enumerating
// CONFIGURED bookmarks against a live plug-in needs the host wiring (T4.x) and a
// loaded, configured FTP plug-in; that belongs to the host-integration tests.
// Here the WINAPI/__stdcall vtable of IFTPAutomation is still exercised across
// the call boundary in-process, which is why the probe runs in x86 as well.

#include <windows.h>

#include <stdio.h>
#include <string.h>
#include <vector>

#include "bridge/ftpops_bridge.h"
#include "ftp/ftpbookmark_map.h" // reuse the shared mapper to seed FTPBookmarkInfo cleanly

namespace
{

int g_failures = 0;

void Check(bool ok, const char* description)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok)
        ++g_failures;
}

// A fake IFTPAutomation reporting v2, backed by a fixed bookmark table. It never
// holds or returns a password -- FTPBookmarkInfo has no field for one.
class FakeFtpAutomation : public IFTPAutomation
{
public:
    std::vector<FTPBookmarkInfo> items;

    int WINAPI GetInterfaceVersion() override { return FTP_AUTOMATION_VERSION_2; }

    int WINAPI EnumBookmarks(FTPBookmarkInfo* buf, int bufCount) override
    {
        const int total = static_cast<int>(items.size());
        if (buf != NULL)
        {
            const int n = (bufCount < total) ? bufCount : total;
            for (int i = 0; i < n; ++i)
                buf[i] = items[static_cast<size_t>(i)];
        }
        return total;
    }

    bool WINAPI ResolveBookmark(int handle, FTPBookmarkInfo* out) override
    {
        const int idx = handle - 1;
        if (out == NULL || idx < 0 || idx >= static_cast<int>(items.size()))
            return false;
        *out = items[static_cast<size_t>(idx)];
        return true;
    }
};

// Bridge subclass whose resolution seam returns the fake at v2 (no ftp.spl).
class BridgeWithFake : public CFtpOpsBridge
{
public:
    FakeFtpAutomation fake;

protected:
    CFtpAutomationResolution Resolve() override
    {
        CFtpAutomationResolution r;
        r.status = CFtpAutomationStatus::Available;
        r.iface = &fake;
        r.negotiatedVersion = FTP_AUTOMATION_VERSION_2;
        return r;
    }
};

// Bridge subclass whose resolution seam reports ftp.spl absent.
class BridgeUnavailable : public CFtpOpsBridge
{
protected:
    CFtpAutomationResolution Resolve() override
    {
        CFtpAutomationResolution r;
        r.status = CFtpAutomationStatus::FtpModuleNotLoaded;
        r.iface = NULL;
        r.negotiatedVersion = 0;
        return r;
    }
};

// No-op progress sink for the operation calls.
class NoProgress : public mcp::IMcpProgress
{
public:
    void Report(uint64_t, uint64_t, const std::wstring&) override {}
    bool StopRequested() override { return false; }
};

void Seed(FakeFtpAutomation& f)
{
    using ftpbookmarkmap::FillFTPBookmarkInfo;
    FTPBookmarkInfo b;
    // 1: non-anonymous FTPS with a stored password.
    FillFTPBookmarkInfo(b, 1, "Work NAS", "nas.example.com", 2121, 0, "alice", 1, 1, 48);
    f.items.push_back(b);
    // 2: anonymous plain FTP.
    FillFTPBookmarkInfo(b, 2, "Public mirror", "ftp.example.org", 21, 1, "ignored", 0, 0, 0);
    f.items.push_back(b);
    // 3: non-anonymous with no stored password.
    FillFTPBookmarkInfo(b, 3, "Prompt me", "host", 21, 0, "bob", 0, 1, 0);
    f.items.push_back(b);
}

} // namespace

int main()
{
    printf("MCP FTP-ops bridge probe (T3.2)\n\n");

    // --- Enumeration mapping + privacy (interface available at v2). ---
    {
        BridgeWithFake bridge;
        Seed(bridge.fake);
        mcp::BookmarkList list = bridge.ListBookmarks();
        Check(list.ok && list.errorCode.empty(), "ListBookmarks is ok when the interface is available");
        Check(list.items.size() == 3, "ListBookmarks returns every bookmark");
        if (list.items.size() == 3)
        {
            const mcp::BookmarkInfo& a = list.items[0];
            Check(a.handle == 1, "bridge maps handle");
            Check(a.name == "Work NAS", "bridge maps name");
            Check(a.host == "nas.example.com", "bridge maps host");
            Check(a.port == 2121, "bridge maps port");
            Check(a.user == "alice", "bridge maps user");
            Check(a.protocol == 1, "bridge maps protocol (FTPS)");
            Check(a.savePassword, "bridge maps savePassword=true (stored password present)");
            Check(list.items[1].user == "anonymous" && list.items[1].savePassword,
                  "bridge maps an anonymous bookmark (user \"anonymous\", headless possible)");
            Check(list.items[1].protocol == 0, "bridge maps protocol (plain FTP)");
            Check(!list.items[2].savePassword,
                  "bridge maps savePassword=false when no password is stored");
        }
    }

    // --- Operations report an honest status (interface available, C.4.3 pending). ---
    {
        BridgeWithFake bridge;
        Seed(bridge.fake);
        NoProgress p;
        mcp::PathSpec local;
        mcp::OpFlags flags;
        Check(bridge.Open(1).errorCode == "notImplemented", "Open reports notImplemented while C.4.3 is pending");
        Check(bridge.List(1, "/").errorCode == "notImplemented", "List reports notImplemented while C.4.3 is pending");
        Check(bridge.Download(1, "/f", local, flags, p).errorCode == "notImplemented", "Download reports notImplemented");
        Check(bridge.Upload(1, local, "/f", flags, p).errorCode == "notImplemented", "Upload reports notImplemented");
        Check(bridge.Delete(1, "/f", flags, p).errorCode == "notImplemented", "Delete reports notImplemented");
        Check(bridge.MakeDir(1, "/d").errorCode == "notImplemented", "MakeDir reports notImplemented");
    }

    // --- Interface absent: a clean "ftpUnavailable" everywhere, never a crash. ---
    {
        BridgeUnavailable bridge;
        NoProgress p;
        mcp::PathSpec local;
        mcp::OpFlags flags;
        mcp::BookmarkList list = bridge.ListBookmarks();
        Check(!list.ok && list.errorCode == "ftpUnavailable",
              "ListBookmarks reports ftpUnavailable when ftp.spl is absent");
        Check(bridge.Open(1).errorCode == "ftpUnavailable", "Open reports ftpUnavailable when ftp.spl is absent");
        Check(bridge.List(1, "/").errorCode == "ftpUnavailable", "List reports ftpUnavailable when ftp.spl is absent");
        Check(bridge.Download(1, "/f", local, flags, p).errorCode == "ftpUnavailable", "Download reports ftpUnavailable");
        Check(bridge.Upload(1, local, "/f", flags, p).errorCode == "ftpUnavailable", "Upload reports ftpUnavailable");
        Check(bridge.Delete(1, "/f", flags, p).errorCode == "ftpUnavailable", "Delete reports ftpUnavailable");
        Check(bridge.MakeDir(1, "/d").errorCode == "ftpUnavailable", "MakeDir reports ftpUnavailable");
    }

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
