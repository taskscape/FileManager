// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Rotating append-only audit log (see audit.h). Win32 file I/O only; no SDK/PCH.
//
//****************************************************************************

#include <windows.h>

#include <stdio.h>
#include <string>

#include "server/audit.h"

namespace
{

// A UTC timestamp "YYYY-MM-DDTHH:MM:SS.mmmZ" into a fixed small buffer (literal
// size, so no MAX_PATH-buffer concern). Stable, sortable, locale-independent.
std::string UtcTimestamp()
{
    SYSTEMTIME st;
    GetSystemTime(&st);
    char buf[32];
    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

// Flattens a field so one audit record is always exactly one line, whatever a
// path or message contains: any run of control characters (CR, LF, tab, ...)
// becomes a single space, so a CRLF collapses to one space rather than two.
// Literal spaces are preserved, so spacing inside a path is untouched.
std::string OneLine(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    bool pendingSpace = false;
    for (char c : s)
    {
        unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20)
        {
            pendingSpace = true; // defer: collapse a run of control chars to one space
            continue;
        }
        if (pendingSpace)
        {
            out.push_back(' ');
            pendingSpace = false;
        }
        out.push_back(c);
    }
    // A trailing control run is dropped rather than leaving a dangling space.
    return out;
}

// Current size of 'path' in bytes, or 0 when it does not exist / cannot be read.
unsigned long long FileSizeOrZero(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

} // namespace

CMcpAuditLog::CMcpAuditLog(const std::wstring& path, unsigned long long maxBytes,
                           const std::string& tokenPrefix)
    : Path(path), MaxBytes(maxBytes), TokenPrefix(tokenPrefix)
{
}

void CMcpAuditLog::Record(const mcp::AuditEntry& entry)
{
    // Build the line outside the lock. Order the fields so the most useful columns
    // (time, who, what, outcome) lead; bytes is omitted when not applicable (-1),
    // never logged as a misleading 0. 'detail' is already secret-free (the engine
    // redacts URL userinfo before Record); OneLine keeps it on a single row.
    std::string line = UtcTimestamp();
    line += " token=";
    line += TokenPrefix.empty() ? "-" : TokenPrefix;
    line += " tool=";
    line += OneLine(entry.tool);
    line += " outcome=";
    line += OneLine(entry.outcome);
    if (entry.bytes >= 0)
    {
        char n[32];
        _snprintf_s(n, sizeof(n), _TRUNCATE, " bytes=%lld", entry.bytes);
        line += n;
    }
    line += " detail=";
    line += OneLine(entry.detail);
    line += "\r\n";

    std::lock_guard<std::mutex> guard(Mutex);
    WriteLineLocked(line);
}

void CMcpAuditLog::WriteLineLocked(const std::string& line)
{
    // Rotate first: if appending this line would push an existing file past the
    // threshold, move it to the single "<path>.1" backup and start fresh. A line
    // larger than the whole threshold still writes (to an empty file) rather than
    // being dropped, so no record is lost to an over-small limit.
    if (MaxBytes > 0)
    {
        unsigned long long size = FileSizeOrZero(Path);
        if (size > 0 && size + line.size() > MaxBytes)
        {
            std::wstring backup = Path + L".1";
            // Best effort: if the rename fails (e.g. the backup is locked), fall
            // through and keep appending to the current file rather than drop the
            // record -- the log growing slightly past the threshold is preferable
            // to a silent gap in the audit trail.
            MoveFileExW(Path.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    // Append. FILE_SHARE_READ so the status window can tail the file concurrently;
    // OPEN_ALWAYS creates it on first use (and after a rotation). FILE_APPEND_DATA
    // makes every write atomically land at end-of-file even across handles.
    HANDLE h = CreateFileW(Path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return; // drop the record rather than fail the operation being audited
    DWORD written = 0;
    WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &written, NULL);
    CloseHandle(h);
}
