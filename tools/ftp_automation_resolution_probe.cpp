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

#include "bridge/ftp_automation_resolver.h"

namespace
{

int g_failures = 0;

void Check(bool ok, const char* description)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok)
        ++g_failures;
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
