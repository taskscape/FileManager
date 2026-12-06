// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP FTP bridge main-thread marshalling probe (mcp-spec.md task T4.2 / C.4; PR #67
// C8). Built and run by tools/test-mcp-ftpops-marshalled.ps1. It compiles mcpsrv's
// REAL bridge (src/plugins/mcpsrv/bridge/ftpops_bridge.cpp) with the resolver it
// depends on and drives CFtpOpsBridge against a fake IFTPAutomation through an
// INJECTED runner, proving the ABI-required threading split the bridge now owns
// itself (ftpautomation.h THREADING):
//
//   * OpenSession, CloseSession and bookmark enumeration are the config-affine,
//     non-blocking steps, so each runs INSIDE the runner (the config-owning-thread
//     hop);
//   * List / Download / Upload / Delete / MakeDir -- the blocking transfer -- run
//     OUTSIDE the runner, on the calling (worker) thread, so a transfer can never
//     freeze the main thread (the C8 fix);
//   * when the runner reports it cannot reach the owning thread (false, e.g. during
//     shutdown), each call yields ok=false / errorCode="ftpUnavailable" and the ABI
//     is NOT touched off that thread.
//
// The real Win32 hop (CMainThreadMarshaller, a message-only window) is host glue
// validated by the build + release-parity suite; this probe isolates the bridge's
// marshalling decision with a synchronous runner and no threads. Earlier this file
// tested a separate CMarshalledFtpOps decorator; that layer could only wrap a whole
// Open+op+Close transaction, which forced the transfer onto the main thread, so it
// was removed and the per-call split moved into the bridge (PR #67 C8).

#include <windows.h>

#include <stdio.h>
#include <functional>
#include <string>

#include "bridge/ftpops_bridge.h"

namespace
{

int g_failures = 0;

void Check(bool ok, const char* description)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok)
        ++g_failures;
}

// True while the injected runner is executing a hopped job, so the fake below can
// record, per ABI method, whether the bridge invoked it inside a hop (config-owning
// thread) or outside one (the calling/worker thread). The probe is single-threaded,
// so a plain bool is sufficient and makes the thread-affinity assertion exact.
bool g_inHop = false;

// A fake IFTPAutomation reporting v3 that records, for each method, whether it was
// called inside a hop. It issues a distinctive session id so the probe can confirm
// the op and close run against the session that open issued.
class FakeFtpAutomationV3 : public IFTPAutomation
{
public:
    int openInHop = -1, closeInHop = -1, opInHop = -1, enumInHop = -1;
    int openCount = 0, closeCount = 0, opCount = 0, enumCount = 0;
    int lastSessionIssued = 0, lastOpSession = -1, lastClosedSession = -1;

    int WINAPI GetInterfaceVersion() override { return FTP_AUTOMATION_VERSION_3; }
    int WINAPI EnumBookmarks(FTPBookmarkInfo* buf, int bufCount) override
    {
        ++enumCount;
        enumInHop = g_inHop ? 1 : 0;
        (void)buf;
        (void)bufCount;
        return 0; // no bookmarks: enough to prove the enumeration ran inside the hop
    }
    bool WINAPI ResolveBookmark(int, FTPBookmarkInfo*) override { return false; }
    int WINAPI OpenSession(int, IFTPAutoProgress*, int* sessionOut) override
    {
        ++openCount;
        openInHop = g_inHop ? 1 : 0;
        lastSessionIssued = 4200 + openCount;
        if (sessionOut != NULL)
            *sessionOut = lastSessionIssued;
        return ftpAutoOK;
    }
    int WINAPI CloseSession(int session) override
    {
        ++closeCount;
        closeInHop = g_inHop ? 1 : 0;
        lastClosedSession = session;
        return ftpAutoOK;
    }
    int WINAPI List(int session, const char*, IFTPListSink*) override
    {
        ++opCount;
        opInHop = g_inHop ? 1 : 0;
        lastOpSession = session;
        return ftpAutoOK;
    }
    int WINAPI Download(int session, const char*, const char*, int, IFTPAutoProgress*) override
    {
        ++opCount;
        opInHop = g_inHop ? 1 : 0;
        lastOpSession = session;
        return ftpAutoOK;
    }
    int WINAPI Upload(int session, const char*, const char*, int, IFTPAutoProgress*) override
    {
        ++opCount;
        opInHop = g_inHop ? 1 : 0;
        lastOpSession = session;
        return ftpAutoOK;
    }
    int WINAPI Delete(int session, const char*, int, IFTPAutoProgress*) override
    {
        ++opCount;
        opInHop = g_inHop ? 1 : 0;
        lastOpSession = session;
        return ftpAutoOK;
    }
    int WINAPI MakeDir(int session, const char*) override
    {
        ++opCount;
        opInHop = g_inHop ? 1 : 0;
        lastOpSession = session;
        return ftpAutoOK;
    }
};

// Bridge subclass whose resolution seam returns the fake at v3 (no ftp.spl), built
// with an injected runner so the probe controls the hop.
class BridgeWithFakeV3 : public CFtpOpsBridge
{
public:
    explicit BridgeWithFakeV3(McpMainThreadRunner runner) : CFtpOpsBridge(std::move(runner)) {}
    FakeFtpAutomationV3 fake;

protected:
    CFtpAutomationResolution Resolve() override
    {
        CFtpAutomationResolution r;
        r.status = CFtpAutomationStatus::Available;
        r.iface = &fake;
        r.negotiatedVersion = FTP_AUTOMATION_VERSION_3;
        return r;
    }
};

class NoProgress : public mcp::IMcpProgress
{
public:
    void Report(uint64_t, uint64_t, const std::wstring&) override {}
    bool StopRequested() override { return false; }
};

} // namespace

int main()
{
    printf("MCP FTP bridge marshalling probe (T4.2 / PR #67 C8)\n\n");

    NoProgress progress;
    const mcp::PathSpec local = mcp::PathSpec();
    const mcp::OpFlags flags = mcp::OpFlags();

    // ---- Runner that runs the job inline (as the real one does on the owning
    //      thread), flags g_inHop for its duration, and counts hops. ----
    {
        int hops = 0;
        auto runner = [&](const std::function<void()>& fn) {
            ++hops;
            g_inHop = true;
            fn();
            g_inHop = false;
            return true;
        };

        // A transfer: OpenSession + CloseSession hop (2 hops), the op does NOT.
        {
            BridgeWithFakeV3 bridge(runner);
            hops = 0;
            mcp::OpResult dr = bridge.Download(7, "/pub/x", local, flags, progress);
            Check(dr.ok, "Download succeeds through the injected runner");
            Check(hops == 2, "Download hops exactly twice (OpenSession + CloseSession)");
            Check(bridge.fake.openInHop == 1, "OpenSession runs INSIDE the hop (config-owning thread)");
            Check(bridge.fake.closeInHop == 1, "CloseSession runs INSIDE the hop (config-owning thread)");
            Check(bridge.fake.opInHop == 0, "the blocking transfer runs OUTSIDE the hop (worker thread) -- C8");
            Check(bridge.fake.opCount == 1 && bridge.fake.lastOpSession == bridge.fake.lastSessionIssued,
                  "the transfer runs against the session OpenSession issued");
            Check(bridge.fake.lastClosedSession == bridge.fake.lastSessionIssued,
                  "CloseSession closes the very session OpenSession issued");
        }

        // List behaves identically (same WithSession path).
        {
            BridgeWithFakeV3 bridge(runner);
            hops = 0;
            mcp::ListResult lr = bridge.List(7, "/pub");
            Check(lr.ok && hops == 2 && bridge.fake.opInHop == 0,
                  "List hops only OpenSession/CloseSession; the listing runs on the worker thread");
        }

        // ListBookmarks is pure config: one hop, enumeration inside it.
        {
            BridgeWithFakeV3 bridge(runner);
            hops = 0;
            mcp::BookmarkList bl = bridge.ListBookmarks();
            Check(bl.ok, "ListBookmarks succeeds through the runner");
            Check(hops == 1 && bridge.fake.enumInHop == 1,
                  "ListBookmarks hops once and enumerates INSIDE the hop");
        }

        // Open is OpenSession + CloseSession, both config-affine: a single hop.
        {
            BridgeWithFakeV3 bridge(runner);
            hops = 0;
            mcp::OpenResult orr = bridge.Open(7);
            Check(orr.ok && orr.connected, "Open succeeds through the runner");
            Check(hops == 1 && bridge.fake.openInHop == 1 && bridge.fake.closeInHop == 1,
                  "Open opens and closes inside a single hop; no transfer runs");
            Check(bridge.fake.opCount == 0, "Open drives no transfer op");
        }
    }

    // ---- Runner that cannot reach the owning thread (shutdown): each call yields
    //      ftpUnavailable and the ABI is never touched off that thread. ----
    {
        auto failing = [](const std::function<void()>&) { return false; };

        {
            BridgeWithFakeV3 bridge(failing);
            mcp::OpResult dr = bridge.Download(7, "/pub/x", local, flags, progress);
            Check(!dr.ok && dr.errorCode == "ftpUnavailable",
                  "Download -> ftpUnavailable when the OpenSession hop cannot run");
            Check(bridge.fake.openCount == 0 && bridge.fake.opCount == 0,
                  "a failed open hop touches neither OpenSession nor the transfer");
        }
        {
            BridgeWithFakeV3 bridge(failing);
            mcp::BookmarkList bl = bridge.ListBookmarks();
            Check(!bl.ok && bl.errorCode == "ftpUnavailable" && bridge.fake.enumCount == 0,
                  "ListBookmarks -> ftpUnavailable and never enumerates when the hop fails");
        }
        {
            BridgeWithFakeV3 bridge(failing);
            mcp::OpenResult orr = bridge.Open(7);
            Check(!orr.ok && orr.errorCode == "ftpUnavailable" && bridge.fake.openCount == 0,
                  "Open -> ftpUnavailable and never opens a session when the hop fails");
        }
    }

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
