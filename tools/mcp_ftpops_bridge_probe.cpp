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

    // v3 vtable slots (mcp-spec.md C.4.3). This fake reports v2, so the bridge's
    // version gate never calls these; they exist only so the class is concrete
    // against the appended ABI. If ever reached, they fail honestly.
    int WINAPI OpenSession(int, IFTPAutoProgress*, int* sessionOut) override
    {
        if (sessionOut != NULL)
            *sessionOut = 0;
        return ftpAutoNotImplemented;
    }
    int WINAPI List(int, const char*, IFTPListSink*) override { return ftpAutoNotImplemented; }
    int WINAPI Download(int, const char*, const char*, int, IFTPAutoProgress*) override { return ftpAutoNotImplemented; }
    int WINAPI Upload(int, const char*, const char*, int, IFTPAutoProgress*) override { return ftpAutoNotImplemented; }
    int WINAPI Delete(int, const char*, int, IFTPAutoProgress*) override { return ftpAutoNotImplemented; }
    int WINAPI MakeDir(int, const char*) override { return ftpAutoNotImplemented; }
    int WINAPI CloseSession(int) override { return ftpAutoNotImplemented; }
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

// Records what the bridge forwarded onto the engine's progress seam, so the
// probe can prove the CProgressAdapter carries OnProgress byte counts and
// StopRequested queries across the WINAPI boundary (mcp-spec.md C.4.3).
class RecordingProgress : public mcp::IMcpProgress
{
public:
    int reportCount = 0;
    int stopQueries = 0;
    uint64_t lastDone = 0;
    uint64_t lastTotal = 0;
    bool stop = false;

    void Report(uint64_t done, uint64_t total, const std::wstring&) override
    {
        ++reportCount;
        lastDone = done;
        lastTotal = total;
    }
    bool StopRequested() override
    {
        ++stopQueries;
        return stop;
    }
};

// A fake IFTPAutomation reporting v3 that RECORDS each headless call and returns
// programmable FTPAutoResult codes, so the probe can assert the bridge's
// OpenSession -> op -> CloseSession sequencing, the flag and result mapping, the
// list-sink projection, and progress forwarding -- all in-process, with no
// ftp.spl, host, socket, or network (mcp-spec.md C.4.3 / T3.2).
class FakeFtpAutomationV3 : public IFTPAutomation
{
public:
    // Programmable per-method results; default success everywhere.
    int openResult = ftpAutoOK;
    int listResult = ftpAutoOK;
    int downloadResult = ftpAutoOK;
    int uploadResult = ftpAutoOK;
    int deleteResult = ftpAutoOK;
    int makeDirResult = ftpAutoOK;

    // Recorded call trace.
    int openCount = 0;
    int closeCount = 0;
    int listCount = 0;
    int downloadCount = 0;
    int uploadCount = 0;
    int deleteCount = 0;
    int makeDirCount = 0;
    int lastOpenHandle = -1;
    int lastSessionIssued = 0;
    int lastOpSession = -1;
    int lastClosedSession = -1;
    int lastFlags = -1;
    std::string lastRemote;
    std::string lastLocal;

    // When set, the op pokes its progress callback so the probe can prove the
    // adapter forwards OnProgress and StopRequested.
    bool exerciseProgressOnDownload = false;
    bool exerciseProgressOnDelete = false;

    int WINAPI GetInterfaceVersion() override { return FTP_AUTOMATION_VERSION_3; }
    int WINAPI EnumBookmarks(FTPBookmarkInfo*, int) override { return 0; }
    bool WINAPI ResolveBookmark(int, FTPBookmarkInfo*) override { return false; }

    int WINAPI OpenSession(int handle, IFTPAutoProgress*, int* sessionOut) override
    {
        ++openCount;
        lastOpenHandle = handle;
        if (openResult != ftpAutoOK)
            return openResult;
        lastSessionIssued = 1000 + openCount; // a distinctive, non-zero id
        if (sessionOut != NULL)
            *sessionOut = lastSessionIssued;
        return ftpAutoOK;
    }
    int WINAPI CloseSession(int session) override
    {
        ++closeCount;
        lastClosedSession = session;
        return ftpAutoOK;
    }
    int WINAPI List(int session, const char* remotePathUtf8, IFTPListSink* sink) override
    {
        ++listCount;
        lastOpSession = session;
        lastRemote = (remotePathUtf8 != NULL) ? remotePathUtf8 : "";
        if (listResult == ftpAutoOK && sink != NULL)
        {
            // One directory (size unknown -> -1, no timestamp -> 0) and one file
            // (123 bytes, 1700000000 == 2023-11-14T22:13:20Z).
            sink->AddEntry("logs", true, -1, 0);
            sink->AddEntry("readme.txt", false, 123, 1700000000);
        }
        return listResult;
    }
    int WINAPI Download(int session, const char* remotePathUtf8, const char* localPathUtf8,
                        int flags, IFTPAutoProgress* progress) override
    {
        ++downloadCount;
        lastOpSession = session;
        lastRemote = (remotePathUtf8 != NULL) ? remotePathUtf8 : "";
        lastLocal = (localPathUtf8 != NULL) ? localPathUtf8 : "";
        lastFlags = flags;
        if (exerciseProgressOnDownload && progress != NULL)
        {
            progress->OnProgress(50, 100);
            (void)progress->StopRequested();
        }
        return downloadResult;
    }
    int WINAPI Upload(int session, const char* localPathUtf8, const char* remotePathUtf8,
                      int flags, IFTPAutoProgress*) override
    {
        ++uploadCount;
        lastOpSession = session;
        lastLocal = (localPathUtf8 != NULL) ? localPathUtf8 : "";
        lastRemote = (remotePathUtf8 != NULL) ? remotePathUtf8 : "";
        lastFlags = flags;
        return uploadResult;
    }
    int WINAPI Delete(int session, const char* remotePathUtf8, int flags,
                      IFTPAutoProgress* progress) override
    {
        ++deleteCount;
        lastOpSession = session;
        lastRemote = (remotePathUtf8 != NULL) ? remotePathUtf8 : "";
        lastFlags = flags;
        if (exerciseProgressOnDelete && progress != NULL)
        {
            progress->OnProgress(1, 1);
            (void)progress->StopRequested();
        }
        return deleteResult;
    }
    int WINAPI MakeDir(int session, const char* remotePathUtf8) override
    {
        ++makeDirCount;
        lastOpSession = session;
        lastRemote = (remotePathUtf8 != NULL) ? remotePathUtf8 : "";
        return makeDirResult;
    }
};

// Bridge subclass whose resolution seam returns the recording v3 fake.
class BridgeWithFakeV3 : public CFtpOpsBridge
{
public:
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

    // --- v3 operations: the bridge drives the headless vtable and maps results. ---
    // Open: credential-ready session established, then closed; handle forwarded.
    {
        BridgeWithFakeV3 bridge;
        mcp::OpenResult o = bridge.Open(5);
        Check(o.ok && o.errorCode.empty(), "v3 Open succeeds when OpenSession returns ftpAutoOK");
        Check(o.connected, "v3 Open reports connected on success");
        Check(bridge.fake.lastOpenHandle == 5, "v3 Open forwards the bookmark handle to OpenSession");
        Check(bridge.fake.openCount == 1 && bridge.fake.closeCount == 1,
              "v3 Open opens then closes exactly one session");
        Check(bridge.fake.lastClosedSession == bridge.fake.lastSessionIssued,
              "v3 Open closes the very session it opened");
    }
    // Open failure maps the code and leaks no session.
    {
        BridgeWithFakeV3 bridge;
        bridge.fake.openResult = ftpAutoInteractiveRequired;
        mcp::OpenResult o = bridge.Open(5);
        Check(!o.ok && o.errorCode == "interactiveRequired" && !o.connected,
              "v3 Open maps ftpAutoInteractiveRequired (R-02)");
        Check(bridge.fake.openCount == 1 && bridge.fake.closeCount == 0,
              "v3 Open that cannot open closes nothing");
    }
    // Delete success: flag, sequencing, path, flags, and progress forwarding.
    {
        BridgeWithFakeV3 bridge;
        bridge.fake.exerciseProgressOnDelete = true;
        RecordingProgress p;
        mcp::OpFlags flags;
        flags.allowDelete = true; // engine-side guard; must NOT reach the ABI
        mcp::OpResult d = bridge.Delete(3, "/pub/old.txt", flags, p);
        Check(d.ok && d.errorCode.empty() && d.flag, "v3 Delete succeeds and reports flag=deleted");
        Check(bridge.fake.deleteCount == 1 && bridge.fake.lastRemote == "/pub/old.txt",
              "v3 Delete calls the backend once with the remote path");
        Check(bridge.fake.lastFlags == 0,
              "v3 Delete forwards no FTP_AUTO_FLAG for a non-recursive delete (allowDelete stays engine-side)");
        Check(bridge.fake.lastOpSession == bridge.fake.lastSessionIssued,
              "v3 Delete runs against the opened session");
        Check(bridge.fake.closeCount == 1 && bridge.fake.lastClosedSession == bridge.fake.lastSessionIssued,
              "v3 Delete closes the opened session");
        Check(p.reportCount == 1 && p.lastDone == 1 && p.lastTotal == 1,
              "v3 Delete forwards OnProgress byte counts to the engine sink");
        Check(p.stopQueries >= 1, "v3 Delete forwards StopRequested to the engine sink");
    }
    // Recursive Delete maps the recursive guard to the ABI flag.
    {
        BridgeWithFakeV3 bridge;
        RecordingProgress p;
        mcp::OpFlags flags;
        flags.recursive = true;
        mcp::OpResult d = bridge.Delete(3, "/pub/dir", flags, p);
        Check(d.ok, "v3 recursive Delete succeeds");
        Check(bridge.fake.lastFlags == FTP_AUTO_FLAG_RECURSIVE,
              "v3 Delete maps recursive -> FTP_AUTO_FLAG_RECURSIVE");
    }
    // Delete op-failure maps the code and still closes the session.
    {
        BridgeWithFakeV3 bridge;
        bridge.fake.deleteResult = ftpAutoAccessDenied;
        RecordingProgress p;
        mcp::OpResult d = bridge.Delete(3, "/pub/x", mcp::OpFlags(), p);
        Check(!d.ok && d.errorCode == "accessDenied" && !d.flag, "v3 Delete maps ftpAutoAccessDenied");
        Check(bridge.fake.closeCount == 1, "v3 Delete closes the session even when the op fails");
    }
    // Delete when the session cannot open: the backend op is never reached.
    {
        BridgeWithFakeV3 bridge;
        bridge.fake.openResult = ftpAutoAuthFailed;
        RecordingProgress p;
        mcp::OpResult d = bridge.Delete(3, "/x", mcp::OpFlags(), p);
        Check(!d.ok && d.errorCode == "authFailed", "v3 Delete maps a failed OpenSession (authFailed)");
        Check(bridge.fake.deleteCount == 0, "v3 Delete never touches the backend when the session cannot open");
        Check(bridge.fake.closeCount == 0, "v3 Delete closes nothing when the session cannot open");
    }
    // Download: overwrite flag, normalized local long path, byte progress.
    {
        BridgeWithFakeV3 bridge;
        bridge.fake.exerciseProgressOnDownload = true;
        RecordingProgress p;
        mcp::PathSpec local;
        local.raw = "C:\\dl\\readme.txt";
        local.normalized = "\\\\?\\C:\\dl\\readme.txt";
        mcp::OpFlags flags;
        flags.overwrite = true;
        mcp::OpResult dr = bridge.Download(2, "/pub/readme.txt", local, flags, p);
        Check(dr.ok && dr.errorCode.empty(), "v3 Download succeeds");
        Check(bridge.fake.lastRemote == "/pub/readme.txt", "v3 Download forwards the remote path");
        Check(bridge.fake.lastLocal == "\\\\?\\C:\\dl\\readme.txt",
              "v3 Download forwards the normalized local long path");
        Check(bridge.fake.lastFlags == FTP_AUTO_FLAG_OVERWRITE,
              "v3 Download maps overwrite -> FTP_AUTO_FLAG_OVERWRITE");
        Check(p.reportCount == 1 && p.lastDone == 50 && p.lastTotal == 100,
              "v3 Download forwards byte progress to the engine sink");
    }
    // Download falls back to the raw local path when no normalized form exists.
    {
        BridgeWithFakeV3 bridge;
        RecordingProgress p;
        mcp::PathSpec local;
        local.raw = "C:\\dl\\x";
        mcp::OpResult dr = bridge.Download(2, "/x", local, mcp::OpFlags(), p);
        Check(dr.ok, "v3 Download (raw local) succeeds");
        Check(bridge.fake.lastLocal == "C:\\dl\\x",
              "v3 Download uses the raw local path when no normalized form is present");
        Check(bridge.fake.lastFlags == 0, "v3 Download forwards no flag when none is set");
    }
    // Upload: local source and remote destination order, overwrite flag.
    {
        BridgeWithFakeV3 bridge;
        RecordingProgress p;
        mcp::PathSpec local;
        local.raw = "C:\\up\\a.bin";
        local.normalized = "\\\\?\\C:\\up\\a.bin";
        mcp::OpFlags flags;
        flags.overwrite = true;
        mcp::OpResult ur = bridge.Upload(4, local, "/pub/a.bin", flags, p);
        Check(ur.ok, "v3 Upload succeeds");
        Check(bridge.fake.lastLocal == "\\\\?\\C:\\up\\a.bin" && bridge.fake.lastRemote == "/pub/a.bin",
              "v3 Upload forwards the local source and the remote destination");
        Check(bridge.fake.lastFlags == FTP_AUTO_FLAG_OVERWRITE, "v3 Upload maps overwrite");
    }
    // MakeDir success flag and error mapping.
    {
        BridgeWithFakeV3 bridge;
        mcp::OpResult m = bridge.MakeDir(1, "/pub/newdir");
        Check(m.ok && m.flag, "v3 MakeDir succeeds and reports flag=created");
        Check(bridge.fake.lastRemote == "/pub/newdir" && bridge.fake.makeDirCount == 1,
              "v3 MakeDir forwards the remote path");
        Check(bridge.fake.closeCount == 1, "v3 MakeDir closes its session");
    }
    {
        BridgeWithFakeV3 bridge;
        bridge.fake.makeDirResult = ftpAutoAlreadyExists;
        mcp::OpResult m = bridge.MakeDir(1, "/pub/dir");
        Check(!m.ok && m.errorCode == "alreadyExists" && !m.flag, "v3 MakeDir maps ftpAutoAlreadyExists");
    }
    // List: the sink stream is projected onto ListResult entries uniformly.
    {
        BridgeWithFakeV3 bridge;
        mcp::ListResult lr = bridge.List(9, "/pub");
        Check(lr.ok && lr.errorCode.empty(), "v3 List succeeds");
        Check(bridge.fake.lastRemote == "/pub", "v3 List forwards the remote path");
        Check(bridge.fake.closeCount == 1, "v3 List closes its session");
        Check(lr.entries.size() == 2, "v3 List collects every sink entry");
        if (lr.entries.size() == 2)
        {
            const mcp::FileEntry& dir = lr.entries[0];
            const mcp::FileEntry& file = lr.entries[1];
            Check(dir.name == "logs" && dir.kind == mcp::PathKind::Ftp,
                  "v3 List maps a directory entry (name, kind=Ftp)");
            Check(dir.size == 0 && (dir.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0,
                  "v3 List marks a directory with size 0 and the DIRECTORY attribute");
            Check(dir.mtime.empty(), "v3 List leaves mtime empty when the server gives no timestamp");
            Check(file.name == "readme.txt" && file.kind == mcp::PathKind::Ftp,
                  "v3 List maps a file entry (name, kind=Ftp)");
            Check(file.size == 123 && (file.attrs & FILE_ATTRIBUTE_DIRECTORY) == 0,
                  "v3 List maps a file's byte size and non-directory attrs");
            Check(file.mtime == "2023-11-14T22:13:20Z",
                  "v3 List formats the modified time as ISO-8601 UTC");
        }
    }
    // List error maps the code and yields no partial entries.
    {
        BridgeWithFakeV3 bridge;
        bridge.fake.listResult = ftpAutoNotFound;
        mcp::ListResult lr = bridge.List(9, "/nope");
        Check(!lr.ok && lr.errorCode == "notFound" && lr.entries.empty(),
              "v3 List maps ftpAutoNotFound and yields no entries");
    }
    // A partial transfer is a non-ok result with a stable "partial" code.
    {
        BridgeWithFakeV3 bridge;
        bridge.fake.downloadResult = ftpAutoPartial;
        RecordingProgress p;
        mcp::PathSpec local;
        local.raw = "C:\\x";
        mcp::OpResult dr = bridge.Download(2, "/x", local, mcp::OpFlags(), p);
        Check(!dr.ok && dr.errorCode == "partial",
              "v3 maps ftpAutoPartial to a non-ok 'partial' result");
    }

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
