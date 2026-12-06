// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP audit-log probe (mcp-spec.md task T4.4 / C.6.4). Compiled and run by
// tools/test-mcp-audit.ps1. It builds mcpsrv's real audit sink
// (src/plugins/mcpsrv/server/audit.cpp) and exercises it against a temporary log
// file, proving the C.6.4 contract the rest of the server depends on:
//
//   * one line per tool call carrying timestamp, token PREFIX (never a full
//     token), tool, outcome, byte count (only for a byte-bearing op), and detail;
//   * a detail that contains newlines is flattened so one record is one line;
//   * size-based rotation to a single "<path>.1" backup, with a fresh main file;
//   * append semantics across sink instances (the log is never truncated on open);
//   * a record whose size exceeds the whole threshold is still written, not lost.
//
// The sink's secret-safety is structural: its constructor takes only a short
// token prefix (the host truncates the token before constructing it), so the full
// session token cannot reach the log by construction. The engine redacts URL
// userinfo before Record (covered by the engine probe), so this probe does not
// re-test redaction.

#include <windows.h>

#include <stdio.h>
#include <string>
#include <vector>

#include "server/audit.h"

namespace
{

int g_failures = 0;

void Check(bool ok, const char* description)
{
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok)
        ++g_failures;
}

std::wstring MakeTempDir()
{
    std::vector<wchar_t> tempBuf(MAX_PATH + 1); // heap buffer: no fixed MAX_PATH array
    DWORD n = GetTempPathW(static_cast<DWORD>(tempBuf.size()), tempBuf.data());
    if (n == 0 || n > MAX_PATH)
        return std::wstring();
    std::wstring dir(tempBuf.data(), n);
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc); // monotonic unique suffix, not wrap-prone GetTickCount
    wchar_t unique[64];
    _snwprintf_s(unique, _countof(unique), _TRUNCATE, L"mcpaudit_%lu_%llu",
                 (unsigned long)GetCurrentProcessId(), (unsigned long long)qpc.QuadPart);
    dir += unique;
    if (!CreateDirectoryW(dir.c_str(), NULL))
        return std::wstring();
    return dir;
}

std::string ReadAll(const std::wstring& path)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return std::string();
    std::string out;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, (DWORD)sizeof(buf), &got, NULL) && got > 0)
        out.append(buf, got);
    CloseHandle(h);
    return out;
}

bool Contains(const std::string& haystack, const char* needle)
{
    return haystack.find(needle) != std::string::npos;
}

size_t CountChar(const std::string& s, char c)
{
    size_t n = 0;
    for (char ch : s)
        if (ch == c)
            ++n;
    return n;
}

void RemoveTreeBestEffort(const std::wstring& dir)
{
    std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;
            std::wstring child = dir + L"\\" + fd.cFileName;
            DeleteFileW(child.c_str());
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    RemoveDirectoryW(dir.c_str());
}

mcp::AuditEntry Entry(const char* tool, const char* outcome, const char* detail, long long bytes)
{
    mcp::AuditEntry e;
    e.tool = tool;
    e.outcome = outcome;
    e.detail = detail;
    e.bytes = bytes;
    return e;
}

} // namespace

int main()
{
    printf("MCP audit-log probe (T4.4)\n\n");

    const std::wstring dir = MakeTempDir();
    if (dir.empty())
    {
        printf("FAIL: could not create temp directory\nPROBE FAILED (1 failed check(s))\n");
        return 1;
    }
    const std::wstring logPath = dir + L"\\mcp-audit.log";
    const std::string kPrefix = "0123abcd"; // a short, non-secret token lead

    // --- Basic record shape: fields present, byte count only when applicable. ---
    {
        CMcpAuditLog log(logPath, /*maxBytes=*/0 /*no rotation*/, kPrefix);
        log.Record(Entry("fs_list", "ok", "\\\\?\\C:\\work", -1));
        log.Record(Entry("fs_copy", "ok", "\\\\?\\C:\\work\\a -> \\\\?\\C:\\work\\b", 4096));
        log.Record(Entry("ftp_list_bookmarks", "ok", "3 bookmarks", -1));

        const std::string text = ReadAll(logPath);
        Check(Contains(text, "tool=fs_list") && Contains(text, "outcome=ok"),
              "a record carries its tool and outcome");
        Check(Contains(text, "token=0123abcd"), "the token prefix is logged");
        Check(Contains(text, "bytes=4096"), "a byte-bearing op logs its byte count");
        Check(!Contains(text, "tool=fs_list outcome=ok bytes="),
              "a non-byte op omits the bytes field (no misleading bytes=0)");
        Check(Contains(text, "detail=\\\\?\\C:\\work"), "the detail (normalized path) is logged");
        Check(Contains(text, "T") && Contains(text, "Z"),
              "each line carries a UTC timestamp");
        // 3 records written == 3 lines (each terminated by \r\n).
        Check(CountChar(text, '\n') == 3, "one record is exactly one line");
    }

    // --- A detail with embedded newlines is flattened to a single line. ---
    {
        const std::wstring p = dir + L"\\flatten.log";
        CMcpAuditLog log(p, 0, kPrefix);
        log.Record(Entry("fs_mkdir", "ok", "line1\r\nline2\nline3", -1));
        const std::string text = ReadAll(p);
        Check(CountChar(text, '\n') == 1, "embedded newlines in detail do not split the record");
        Check(!Contains(text, "line1\r\nline2"), "the embedded CRLF was flattened");
        Check(Contains(text, "line1 line2 line3"), "flattened detail keeps the content as spaces");
    }

    // --- Size rotation: a single ".1" backup, main file restarted. ---
    {
        const std::wstring p = dir + L"\\rot.log";
        const std::wstring backup = p + L".1";
        CMcpAuditLog log(p, /*maxBytes=*/200, kPrefix);
        for (int i = 0; i < 12; ++i)
            log.Record(Entry("fs_stat", "ok", "\\\\?\\C:\\work\\file", -1));

        WIN32_FILE_ATTRIBUTE_DATA mainFad, backFad;
        bool mainExists = GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &mainFad) != 0;
        bool backExists = GetFileAttributesExW(backup.c_str(), GetFileExInfoStandard, &backFad) != 0;
        Check(mainExists && backExists, "rotation produced a <path>.1 backup alongside the live log");
        unsigned long long mainSize =
            mainExists ? ((static_cast<unsigned long long>(mainFad.nFileSizeHigh) << 32) | mainFad.nFileSizeLow) : 0;
        Check(mainSize <= 200, "the live log was restarted within the size threshold");
    }

    // --- A single record larger than the whole threshold is still written. ---
    {
        const std::wstring p = dir + L"\\big.log";
        CMcpAuditLog log(p, /*maxBytes=*/64, kPrefix);
        const std::string huge(500, 'x');
        log.Record(Entry("fs_list", "ok", huge.c_str(), -1));
        const std::string text = ReadAll(p);
        Check(text.find(std::string(500, 'x')) != std::string::npos,
              "a record larger than the threshold is written, not dropped");
    }

    // --- Append across instances: a reopened sink never truncates the log. ---
    {
        const std::wstring p = dir + L"\\append.log";
        {
            CMcpAuditLog log(p, 0, kPrefix);
            log.Record(Entry("fs_list", "ok", "first", -1));
        }
        {
            CMcpAuditLog log(p, 0, kPrefix);
            log.Record(Entry("fs_stat", "ok", "second", -1));
        }
        const std::string text = ReadAll(p);
        Check(Contains(text, "detail=first") && Contains(text, "detail=second"),
              "a reopened sink appends rather than truncating");
        Check(CountChar(text, '\n') == 2, "both records survive across sink instances");
    }

    RemoveTreeBestEffort(dir);

    printf("\n%s (%d failed check(s))\n", g_failures == 0 ? "PROBE PASSED" : "PROBE FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
