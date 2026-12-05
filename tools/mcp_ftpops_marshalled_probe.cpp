// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP main-thread marshalling IFtpOps probe (mcp-spec.md task T4.2 / C.4). Built
// and run by tools/test-mcp-ftpops-marshalled.ps1. It exercises the real decorator
// (src/plugins/mcpsrv/bridge/ftpops_marshalled.cpp) against a fake inner IFtpOps
// and an injected runner, proving the two contracts the decorator guarantees:
//
//   * every call is forwarded to the inner THROUGH the runner (the main-thread
//     hop), exactly once, and the inner's result is returned verbatim;
//   * when the runner reports it could not reach the owning thread (false, e.g.
//     during shutdown), the op returns ok=false / errorCode="ftpUnavailable" and
//     the inner is NOT called -- no FTP state is touched off the owning thread.
//
// The real Win32 hop (CMainThreadMarshaller, SendMessageTimeout to a main-thread
// message window) is host glue validated by the build + release-parity suite; this
// probe isolates the decorator's forwarding/fallback logic with no threads.

#include <stdio.h>
#include <functional>
#include <string>

#include "bridge/ftpops_marshalled.h"

namespace
{

int g_failures = 0;

void Check(bool ok, const char* description)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok)
        ++g_failures;
}

// Fake inner: records which method ran and returns a distinguishable OK result so
// the probe can prove the decorator forwards the call and relays the result.
class FakeFtpOps : public mcp::IFtpOps
{
public:
    int Calls = 0;
    std::string Last;

    mcp::BookmarkList ListBookmarks() override
    {
        ++Calls;
        Last = "ListBookmarks";
        mcp::BookmarkList r;
        r.ok = true;
        mcp::BookmarkInfo b;
        b.handle = 7;
        b.name = "marshalled-host";
        r.items.push_back(b);
        return r;
    }
    mcp::OpenResult Open(mcp::BookmarkHandle h) override
    {
        ++Calls;
        Last = "Open";
        mcp::OpenResult r;
        r.ok = true;
        r.connected = true;
        r.initialPath = "/start";
        (void)h;
        return r;
    }
    mcp::ListResult List(mcp::BookmarkHandle, const std::string& remotePath) override
    {
        ++Calls;
        Last = "List:" + remotePath;
        mcp::ListResult r;
        r.ok = true;
        mcp::FileEntry e;
        e.name = "remote.txt";
        r.entries.push_back(e);
        return r;
    }
    mcp::OpResult Download(mcp::BookmarkHandle, const std::string&, const mcp::PathSpec&,
                           const mcp::OpFlags&, mcp::IMcpProgress&) override
    {
        ++Calls;
        Last = "Download";
        mcp::OpResult r;
        r.ok = true;
        r.bytes = 123;
        return r;
    }
    mcp::OpResult Upload(mcp::BookmarkHandle, const mcp::PathSpec&, const std::string&,
                         const mcp::OpFlags&, mcp::IMcpProgress&) override
    {
        ++Calls;
        Last = "Upload";
        mcp::OpResult r;
        r.ok = true;
        r.bytes = 456;
        return r;
    }
    mcp::OpResult Delete(mcp::BookmarkHandle, const std::string&, const mcp::OpFlags&,
                         mcp::IMcpProgress&) override
    {
        ++Calls;
        Last = "Delete";
        mcp::OpResult r;
        r.ok = true;
        return r;
    }
    mcp::OpResult MakeDir(mcp::BookmarkHandle, const std::string&) override
    {
        ++Calls;
        Last = "MakeDir";
        mcp::OpResult r;
        r.ok = true;
        return r;
    }
};

// A no-op progress sink for the transfer signatures.
class ProgressDouble : public mcp::IMcpProgress
{
public:
    void Report(uint64_t, uint64_t, const std::wstring&) override {}
    bool StopRequested() override { return false; }
};

} // namespace

int main()
{
    printf("MCP marshalled-FtpOps probe (T4.2)\n\n");

    ProgressDouble progress;
    const mcp::PathSpec local = mcp::PathSpec();
    const mcp::OpFlags flags = mcp::OpFlags();

    // ---- Runner that runs the work inline (as the real one does on the main
    //      thread) and counts how many times it was asked to hop. ----
    {
        FakeFtpOps fake;
        int hops = 0;
        CMarshalledFtpOps ops(fake, [&](const std::function<void()>& fn) {
            ++hops;
            fn();
            return true;
        });

        mcp::BookmarkList bl = ops.ListBookmarks();
        Check(bl.ok && bl.items.size() == 1 && bl.items[0].name == "marshalled-host",
              "ListBookmarks forwards and relays the inner result");
        Check(fake.Last == "ListBookmarks", "ListBookmarks reached the inner");

        mcp::OpenResult orr = ops.Open(7);
        Check(orr.ok && orr.connected && orr.initialPath == "/start", "Open forwards and relays");

        mcp::ListResult lr = ops.List(7, "/pub");
        Check(lr.ok && lr.entries.size() == 1 && fake.Last == "List:/pub",
              "List forwards the remote path and relays entries");

        mcp::OpResult dr = ops.Download(7, "/pub/x", local, flags, progress);
        Check(dr.ok && dr.bytes == 123, "Download forwards and relays bytes");
        mcp::OpResult ur = ops.Upload(7, local, "/pub/x", flags, progress);
        Check(ur.ok && ur.bytes == 456, "Upload forwards and relays bytes");
        mcp::OpResult delr = ops.Delete(7, "/pub/x", flags, progress);
        Check(delr.ok && fake.Last == "Delete", "Delete forwards");
        mcp::OpResult mkr = ops.MakeDir(7, "/pub/new");
        Check(mkr.ok && fake.Last == "MakeDir", "MakeDir forwards");

        Check(hops == 7, "every op hopped through the runner exactly once");
        Check(fake.Calls == 7, "the inner was called exactly once per op");
    }

    // ---- Runner that cannot reach the owning thread (shutdown): each op returns
    //      ftpUnavailable and the inner is never touched. ----
    {
        FakeFtpOps fake;
        CMarshalledFtpOps ops(fake, [&](const std::function<void()>&) { return false; });

        mcp::BookmarkList bl = ops.ListBookmarks();
        Check(!bl.ok && bl.errorCode == "ftpUnavailable", "ListBookmarks -> ftpUnavailable when the hop fails");
        mcp::OpenResult orr = ops.Open(7);
        Check(!orr.ok && orr.errorCode == "ftpUnavailable", "Open -> ftpUnavailable when the hop fails");
        mcp::ListResult lr = ops.List(7, "/pub");
        Check(!lr.ok && lr.errorCode == "ftpUnavailable", "List -> ftpUnavailable when the hop fails");
        mcp::OpResult dr = ops.Download(7, "/pub/x", local, flags, progress);
        Check(!dr.ok && dr.errorCode == "ftpUnavailable", "Download -> ftpUnavailable when the hop fails");
        mcp::OpResult ur = ops.Upload(7, local, "/pub/x", flags, progress);
        Check(!ur.ok && ur.errorCode == "ftpUnavailable", "Upload -> ftpUnavailable when the hop fails");
        mcp::OpResult delr = ops.Delete(7, "/pub/x", flags, progress);
        Check(!delr.ok && delr.errorCode == "ftpUnavailable", "Delete -> ftpUnavailable when the hop fails");
        mcp::OpResult mkr = ops.MakeDir(7, "/pub/new");
        Check(!mkr.ok && mkr.errorCode == "ftpUnavailable", "MakeDir -> ftpUnavailable when the hop fails");

        Check(fake.Calls == 0, "the inner is never called when the main-thread hop fails");
    }

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
