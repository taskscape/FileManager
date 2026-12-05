// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// FTP automation interface resolution probe (mcp-spec.md task T0.4 / C.4.1).
//
// Compiled and run by tools/test-ftp-automation-resolution.ps1. It is the
// "throwaway/first-party caller" the spike calls for: it compiles mcpsrv's real
// resolver source (src/plugins/mcpsrv/bridge/ftp_automation_resolver.cpp) and
// exercises it against the REAL built ftp.spl, proving the acceptance criteria:
//
//   1. absence of ftp.spl yields a clean "FTP unavailable" state, not a crash;
//   2. with ftp.spl loaded, the caller obtains the interface and its version
//      (resolution is order-independent -- the resolver uses GetModuleHandle at
//      call time, so ftp-vs-caller load order does not matter, C.4.1);
//   3. a request for a version newer than ftp.spl supports degrades gracefully
//      (nullptr -> clean "unavailable"), while a negotiation window steps down
//      to a version ftp.spl does satisfy;
//   4. after ftp.spl is unloaded, resolution returns to a clean "unavailable"
//      state, again without crashing.
//
// usage: ftp_automation_resolution_probe <path-to-ftp.spl>
//
// Entry point is wmain, not main: the ftp.spl path arrives as a native wide
// argument straight from the OS, so a checkout directory with non-ACP
// characters survives intact for LoadLibraryW. Narrow main would route the
// path through the process ANSI code page first, where such characters become
// '?' and LoadLibraryW could never find the module.

#include <windows.h>

#include <stdio.h>
#include <string.h>
#include <string>

#include "bridge/ftp_automation_resolver.h"
#include "ftp/ftpbookmark_map.h" // pure bookmark mapper shared with ftp.spl (C.4.2)

namespace
{

int g_failures = 0;

void Check(bool ok, const char* description)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok)
        ++g_failures;
}

// Field-mapping and privacy checks for the pure bookmark mapper (mcp-spec.md
// C.4.2). These need no ftp.spl: they drive the SAME FillFTPBookmarkInfo that
// ftp.spl compiles, so the privacy invariant -- the mapper has no password
// parameter, hence no stored credential can cross -- and the savePassword
// derivation are proven in isolation, in both architectures the probe runs in.
void RunBookmarkMappingChecks()
{
    using ftpbookmarkmap::FillFTPBookmarkInfo;

    // (a) A normal non-anonymous bookmark over FTPS carrying a stored password.
    {
        FTPBookmarkInfo b;
        FillFTPBookmarkInfo(b, 7, "Work NAS", "nas.example.com", 2121,
                            /*anon*/ 0, "alice", /*encryptControl*/ 1,
                            /*saveFlag*/ 1, /*pwdSize*/ 48);
        Check(b.handle == 7, "mapper: handle is carried through");
        Check(strcmp(b.name, "Work NAS") == 0, "mapper: name <- ItemName");
        Check(strcmp(b.host, "nas.example.com") == 0, "mapper: host <- Address");
        Check(b.port == 2121, "mapper: port <- Port");
        Check(strcmp(b.user, "alice") == 0, "mapper: user <- UserName");
        Check(b.protocol == 1, "mapper: protocol=1 for an FTPS bookmark");
        Check(b.savePassword == 1, "mapper: savePassword=1 when a password is stored");
    }

    // (b) Anonymous: user forced to "anonymous", a headless open always possible.
    {
        FTPBookmarkInfo b;
        FillFTPBookmarkInfo(b, 1, "Public mirror", "ftp.example.org", 21,
                            /*anon*/ 1, "ignored", /*encryptControl*/ 0,
                            /*saveFlag*/ 0, /*pwdSize*/ 0);
        Check(strcmp(b.user, "anonymous") == 0, "mapper: anonymous bookmark reports user \"anonymous\"");
        Check(b.protocol == 0, "mapper: protocol=0 for a plain-FTP bookmark");
        Check(b.savePassword == 1, "mapper: savePassword=1 for an anonymous bookmark");
    }

    // (c) Non-anonymous with NO stored password -> interactive login required.
    {
        FTPBookmarkInfo b;
        FillFTPBookmarkInfo(b, 2, "Prompt me", "host", 21,
                            /*anon*/ 0, "bob", /*encryptControl*/ 0,
                            /*saveFlag*/ 1, /*pwdSize*/ 0);
        Check(b.savePassword == 0, "mapper: savePassword=0 when no password is stored (size 0)");
    }

    // (d) Non-anonymous with a blob present but the save flag OFF -> interactive.
    {
        FTPBookmarkInfo b;
        FillFTPBookmarkInfo(b, 3, "Dont save", "host", 21,
                            /*anon*/ 0, "carol", /*encryptControl*/ 0,
                            /*saveFlag*/ 0, /*pwdSize*/ 32);
        Check(b.savePassword == 0, "mapper: savePassword=0 when the save flag is off");
    }

    // (e) Over-long values are truncated and NUL-terminated within bounds.
    {
        std::string longName(sizeof(FTPBookmarkInfo::name) + 50, 'X');
        FTPBookmarkInfo b;
        FillFTPBookmarkInfo(b, 4, longName.c_str(), "host", 21, 0, "d", 0, 0, 0);
        Check(b.name[sizeof(b.name) - 1] == '\0',
              "mapper: over-long name stays NUL-terminated within bounds");
        Check(strlen(b.name) == sizeof(b.name) - 1,
              "mapper: over-long name is truncated to the field size");
    }

    // (f) NULL inputs are tolerated and produce empty, terminated strings.
    {
        FTPBookmarkInfo b;
        FillFTPBookmarkInfo(b, 5, NULL, NULL, 0, 0, NULL, 0, 0, 0);
        Check(b.name[0] == '\0' && b.host[0] == '\0' && b.user[0] == '\0',
              "mapper: NULL strings map to empty, terminated fields");
    }
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        printf("usage: ftp_automation_resolution_probe <path-to-ftp.spl>\n");
        return 2;
    }

    printf("FTP automation interface resolution probe (T0.4)\n");
    // %ls prints the wide path verbatim; no ANSI narrowing of a path we must
    // later hand to LoadLibraryW unchanged.
    printf("ftp.spl under test: %ls\n", argv[1]);
    printf("consumer built for interface version: %d (current)\n\n",
           FTP_AUTOMATION_VERSION_CURRENT);

    // Pure bookmark-mapper checks first: they need no ftp.spl and prove the
    // C.4.2 privacy/mapping invariant independently of the DLL-boundary dispatch.
    RunBookmarkMappingChecks();

    // --- (1) Absence before ftp.spl is loaded: clean "unavailable", no crash. ---
    // The resolver resolves at call time; nothing of ours needs ftp.spl to have
    // been loaded first, which is exactly why load order does not matter (C.4.1).
    {
        CFtpAutomationResolution r = ResolveFtpAutomation(FTP_AUTOMATION_VERSION_CURRENT);
        printf("  before load: status=\"%s\"\n", r.StatusText());
        Check(!r.IsAvailable() && r.iface == NULL &&
                  r.status == CFtpAutomationStatus::FtpModuleNotLoaded,
              "absence of ftp.spl reports a clean \"FTP unavailable\" (not loaded)");
    }

    // Load the REAL built ftp.spl into this process. argv[1] is already the
    // native wide path (wmain), so it goes straight to LoadLibraryW with no
    // lossy code-page conversion.
    HMODULE ftpModule = LoadLibraryW(argv[1]);
    Check(ftpModule != NULL, "LoadLibraryW(ftp.spl) succeeds");
    if (ftpModule == NULL)
    {
        printf("LoadLibraryW failed (err=%lu); cannot continue.\n", GetLastError());
        return 1;
    }

    // --- (2) With ftp.spl loaded: obtain the interface and read its version. ---
    // ftp.spl was loaded just now, AFTER this caller started running, yet the
    // call-time GetModuleHandle lookup finds it -> order independence (C.4.1).
    {
        CFtpAutomationResolution r = ResolveFtpAutomation(FTP_AUTOMATION_VERSION_CURRENT);
        printf("  after load (request v%d): status=\"%s\", negotiatedVersion=%d\n",
               FTP_AUTOMATION_VERSION_CURRENT, r.StatusText(), r.negotiatedVersion);
        Check(r.IsAvailable() && r.iface != NULL &&
                  r.negotiatedVersion == FTP_AUTOMATION_VERSION_CURRENT,
              "caller obtains the interface and its version (order-independent)");
        // Cross-check straight off the interface vtable.
        Check(r.iface != NULL && r.iface->GetInterfaceVersion() == FTP_AUTOMATION_VERSION_CURRENT,
              "IFTPAutomation::GetInterfaceVersion() reports the implemented version");
    }

    // --- (2b) The appended v2 bookmark-enumeration slots dispatch across the DLL
    // boundary and honour their empty-list contract. The freshly loaded ftp.spl
    // has not run SalamanderPluginEntry, so Config.FTPServerList is empty; the
    // point here is that the v2 vtable slots resolve correctly and the contract
    // (count-only query, truncation-safe fill, clean unknown-handle rejection)
    // holds with no crash. Enumerating CONFIGURED bookmarks against a live
    // plug-in belongs to the host-integration tests once T4.x wires it up; the
    // value-mapping and privacy guarantees are covered by RunBookmarkMappingChecks.
    {
        CFtpAutomationResolution r = ResolveFtpAutomation(FTP_AUTOMATION_VERSION_CURRENT);
        if (r.IsAvailable() && r.iface != NULL && r.negotiatedVersion >= FTP_AUTOMATION_VERSION_2)
        {
            const int count = r.iface->EnumBookmarks(NULL, 0);
            Check(count >= 0, "EnumBookmarks(NULL,0) returns a non-negative count (count-only query)");

            FTPBookmarkInfo buf[4];
            const int filled = r.iface->EnumBookmarks(buf, 4);
            Check(filled == count, "EnumBookmarks reports the same total whether or not a buffer is given");

            FTPBookmarkInfo one;
            Check(!r.iface->ResolveBookmark(0, &one), "ResolveBookmark(0) is a clean \"not found\"");
            Check(!r.iface->ResolveBookmark(count + 1, &one),
                  "ResolveBookmark past the end is a clean \"not found\"");
            Check(!r.iface->ResolveBookmark(1, NULL), "ResolveBookmark rejects a NULL out pointer");
        }
        else
        {
            Check(false, "v2 interface is available for the bookmark-enumeration contract checks");
        }
    }

    // --- (3a) Newer-than-supported single request degrades gracefully. ---
    {
        const int tooNew = FTP_AUTOMATION_VERSION_CURRENT + 1;
        CFtpAutomationResolution r = ResolveFtpAutomation(tooNew);
        printf("  request v%d (newer than supported): status=\"%s\"\n", tooNew, r.StatusText());
        Check(!r.IsAvailable() && r.iface == NULL &&
                  r.status == CFtpAutomationStatus::VersionUnsupported,
              "a version newer than ftp.spl supports degrades to a clean \"FTP unavailable\"");
    }

    // --- (3b) A negotiation window steps DOWN to a version ftp.spl satisfies. ---
    {
        const int preferred = FTP_AUTOMATION_VERSION_CURRENT + 5;
        CFtpAutomationResolution r = ResolveFtpAutomation(preferred, FTP_AUTOMATION_VERSION_1);
        printf("  request v%d down to v%d: status=\"%s\", negotiatedVersion=%d\n",
               preferred, FTP_AUTOMATION_VERSION_1, r.StatusText(), r.negotiatedVersion);
        Check(r.IsAvailable() && r.negotiatedVersion == FTP_AUTOMATION_VERSION_CURRENT,
              "version negotiation steps down to the newest version ftp.spl supports");
    }

    // --- (4) After unload: back to a clean "unavailable", still no crash. ---
    // Our single LoadLibrary reference is the only one we hold, so one
    // FreeLibrary drops the module out of the process.
    FreeLibrary(ftpModule);
    {
        CFtpAutomationResolution r = ResolveFtpAutomation(FTP_AUTOMATION_VERSION_CURRENT);
        printf("  after unload: status=\"%s\"\n", r.StatusText());
        Check(!r.IsAvailable() && r.iface == NULL &&
                  r.status == CFtpAutomationStatus::FtpModuleNotLoaded,
              "unloading ftp.spl returns to a clean \"FTP unavailable\" (not loaded)");
    }

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED",
           g_failures);
    return g_failures == 0 ? 0 : 1;
}
