// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Win32 \\?\ long-path implementation of mcp::IFileOps (mcp-spec.md T2.1,
// declared in fileops_win.h). Every operation works from the engine's canonical
// \\?\ form, resolves the real target (expanding 8.3 and following reparse
// points) and re-confines it to the allowlist (C.6.3), and — for recursion —
// never descends through a directory reparse point (the reparse point is removed
// as a unit, never the contents of its target).
//
// Progress and cancellation (T2.2): long operations report through IMcpProgress
// and poll StopRequested cooperatively. Reliability (C.6.5): a file copy writes
// to a temp sibling and publishes it with a rename, and a directory copy whose
// top this operation created is removed on failure, so a cancelled, failed, or
// interrupted copy never leaves a partial under the final name.
//
// SDK-free so the same source compiles into tools/mcp_fileops_probe.cpp against a
// real temp file system; see fileops_win.h.
//
//****************************************************************************

#include "fileops_win.h"

#include "path_kind.h" // mcp::NormalizeDiskPath, mcp::IsDiskPathAllowed

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace
{

// --- UTF-8 <-> UTF-16 at the Win32 boundary ---------------------------------
// The engine carries paths as UTF-8 std::string; Win32 wide APIs need UTF-16.
// Both conversions are length-prefixed (no fixed buffer) so a path beyond
// MAX_PATH survives (mcp-spec.md T2.1).

std::wstring WideFromUtf8(const std::string& s)
{
    if (s.empty())
        return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0)
        return std::wstring();
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string Utf8FromWide(const std::wstring& w)
{
    if (w.empty())
        return std::string();
    const int n =
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return std::string();
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

// ISO-8601 UTC, matching the engine's time convention (mcp-spec.md C.3.3). The
// 32-byte buffer is a fixed-width timestamp, not a path, so it does not fall foul
// of the MAX_PATH-buffer ratchet; std::snprintf keeps it bounded.
std::string Iso8601FromFileTime(const FILETIME& ft)
{
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&ft, &st))
        return std::string();
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ", static_cast<unsigned>(st.wYear),
                  static_cast<unsigned>(st.wMonth), static_cast<unsigned>(st.wDay),
                  static_cast<unsigned>(st.wHour), static_cast<unsigned>(st.wMinute),
                  static_cast<unsigned>(st.wSecond));
    return std::string(buf);
}

// Maps a Win32 error to a stable, secret-free code string (mcp-spec.md C.3.5).
const char* CodeFromLastError(DWORD err)
{
    switch (err)
    {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
        return "notFound";
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
        return "accessDenied";
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return "exists";
    case ERROR_DIR_NOT_EMPTY:
        return "notEmpty";
    case ERROR_DIRECTORY:
        return "notADirectory";
    case ERROR_DISK_FULL:
        return "diskFull";
    case ERROR_NOT_SAME_DEVICE:
        return "crossDevice";
    case ERROR_REQUEST_ABORTED:
    case ERROR_CANCELLED:
        return "cancelled";
    default:
        return "ioError";
    }
}

// The \\?\ wide path to operate on. The engine fills PathSpec::normalized before
// dispatch (T1.4); a direct caller (the probe) may leave it empty, so normalize
// the raw string as a fallback. Returns false only for a form that cannot be
// confined at all.
bool EffectiveWidePath(const mcp::PathSpec& spec, std::wstring& outW)
{
    std::string norm = spec.normalized;
    if (norm.empty())
    {
        std::string reason;
        if (!mcp::NormalizeDiskPath(spec.raw, norm, reason))
            return false;
    }
    outW = WideFromUtf8(norm);
    return !outW.empty();
}

// Parent of a canonical \\?\ path (pure string surgery). Returns false when 'w'
// is already a root (\\?\X:\ or \\?\UNC\server\share) — a root has no parent in
// the confinement model and is never itself a delete/create target.
bool WideParent(const std::wstring& w, std::wstring& parent)
{
    const std::wstring uncPrefix = L"\\\\?\\UNC\\";
    size_t rootEnd;
    if (w.size() >= uncPrefix.size() && w.compare(0, uncPrefix.size(), uncPrefix) == 0)
    {
        const size_t serverEnd = w.find(L'\\', uncPrefix.size());
        if (serverEnd == std::wstring::npos)
            return false;
        const size_t shareEnd = w.find(L'\\', serverEnd + 1);
        rootEnd = (shareEnd == std::wstring::npos) ? w.size() : shareEnd;
    }
    else
    {
        rootEnd = 6; // "\\?\X:" ; the bare drive root carries a trailing '\'
    }

    std::wstring s = w;
    if (s.size() > rootEnd && s.back() == L'\\')
        s.pop_back();
    const size_t lastSep = s.find_last_of(L'\\');
    if (lastSep == std::wstring::npos || lastSep < rootEnd)
        return false; // 's' is a root
    parent = s.substr(0, lastSep);
    // Restore the bare drive root's trailing separator so it stays openable.
    if (parent.size() == 6 && parent.compare(0, 4, L"\\\\?\\") == 0 && parent[5] == L':')
        parent.push_back(L'\\');
    return true;
}

// Opens 'wpath' for an attribute query, following reparse points to the real
// target (BACKUP_SEMANTICS so a directory opens too). INVALID_HANDLE_VALUE on
// failure; GetLastError() carries the reason.
HANDLE OpenForResolve(const std::wstring& wpath)
{
    return CreateFileW(wpath.c_str(), FILE_READ_ATTRIBUTES,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

// The real \\?\ path behind an open handle (8.3 expanded, reparse points
// followed). The length-prefixed query means no fixed buffer.
bool ResolvedPath(HANDLE h, std::wstring& outW)
{
    const DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    const DWORD need = GetFinalPathNameByHandleW(h, nullptr, 0, flags);
    if (need == 0)
        return false;
    std::wstring buf(static_cast<size_t>(need), L'\0');
    const DWORD got = GetFinalPathNameByHandleW(h, &buf[0], need, flags);
    if (got == 0 || got >= need)
        return false;
    buf.resize(got);
    outW = buf;
    return true;
}

// Opens 'w' (which must exist), resolves its real path, and confines it to the
// allowlist for 'access'. Returns nullptr on success, else a stable error code.
const char* ConfineExisting(const std::wstring& w, mcp::PathAccess access, const mcp::RootAllowlist& allow)
{
    HANDLE h = OpenForResolve(w);
    if (h == INVALID_HANDLE_VALUE)
        return CodeFromLastError(GetLastError());
    std::wstring resolved;
    const bool got = ResolvedPath(h, resolved);
    CloseHandle(h);
    if (!got)
        return "ioError";
    if (!mcp::IsDiskPathAllowed(Utf8FromWide(resolved), allow, access))
        return "accessDenied";
    return nullptr;
}

// --- Progress + cancellation (mcp-spec.md C.5.3) ----------------------------
// One context/routine for both CopyFileExW and MoveFileWithProgressW. 'base' is
// the byte total of prior files in a tree; 'total' is the whole operation's size
// (0 means "unknown — fall back to this file's size"). Returning PROGRESS_CANCEL
// makes CopyFileEx/MoveFileWithProgress delete the partially written target, so a
// cancelled transfer leaves nothing under the final name.
struct ProgressCtx
{
    mcp::IMcpProgress* progress;
    uint64_t base;
    uint64_t total;
    const std::wstring* item;
    bool cancelled;
};

DWORD CALLBACK ProgressRoutine(LARGE_INTEGER totalFileSize, LARGE_INTEGER totalBytesTransferred,
                               LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID data)
{
    ProgressCtx* ctx = static_cast<ProgressCtx*>(data);
    const uint64_t done = ctx->base + static_cast<uint64_t>(totalBytesTransferred.QuadPart);
    const uint64_t tot = ctx->total != 0 ? ctx->total : static_cast<uint64_t>(totalFileSize.QuadPart);
    ctx->progress->Report(done, tot, ctx->item != nullptr ? *ctx->item : std::wstring());
    if (ctx->progress->StopRequested())
    {
        ctx->cancelled = true;
        return PROGRESS_CANCEL;
    }
    return PROGRESS_CONTINUE;
}

// A unique temp sibling of 'dstW' in the same directory, so the publish rename
// below is a same-volume metadata operation. The destination leaf stays a prefix
// (a stray temp is recognizable); the suffix is a monotonic counter plus a
// QueryPerformanceCounter tick (not GetTickCount — the wrap-prone-timing ratchet)
// so concurrent copies into one directory never collide.
std::wstring MakeTempSibling(const std::wstring& dstW)
{
    static volatile LONG counter = 0;
    const LONG n = InterlockedIncrement(&counter);
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    return dstW + L".mcpsrv-tmp-" + std::to_wstring(static_cast<unsigned long>(n)) + L"-" +
           std::to_wstring(static_cast<unsigned long long>(qpc.QuadPart));
}

// An IMcpProgress that never reports a stop, used only to drive the shared
// removal logic (DeleteEntry) when cleaning up this operation's own partial
// output after a cancel/failure — the cleanup must run even though the real
// progress sink is, by then, asking to stop.
struct NoStopProgress : mcp::IMcpProgress
{
    void Report(uint64_t, uint64_t, const std::wstring&) override {}
    bool StopRequested() override { return false; }
};

// Copies one file atomically (mcp-spec.md C.6.5): write to a temp sibling, then
// publish it with a rename, so a cancelled, failed, or interrupted copy never
// leaves a partial under the FINAL name. The overwrite guard (D-07) is enforced
// against the final name up front, because the temp copy cannot lean on
// COPY_FILE_FAIL_IF_EXISTS against the destination.
bool CopyOneFile(const std::wstring& srcW, const std::wstring& dstW, bool overwrite, ProgressCtx& ctx,
                 const char*& code)
{
    const DWORD dstAttrs = GetFileAttributesW(dstW.c_str());
    if (dstAttrs != INVALID_FILE_ATTRIBUTES && !overwrite)
    {
        code = "exists"; // overwrite guard: refuse before touching anything
        return false;
    }

    const std::wstring tmpW = MakeTempSibling(dstW);
    BOOL cancel = FALSE;
    // The temp name is freshly generated, so FAIL_IF_EXISTS only guards against an
    // astronomically unlikely collision. On cancel CopyFileExW removes the partial
    // TEMP (never the final name); delete the temp ourselves on any failure too.
    if (!CopyFileExW(srcW.c_str(), tmpW.c_str(), &ProgressRoutine, &ctx, &cancel,
                     static_cast<DWORD>(COPY_FILE_FAIL_IF_EXISTS)))
    {
        const DWORD err = GetLastError();
        DeleteFileW(tmpW.c_str()); // never leave a stray temp behind
        code = ctx.cancelled ? "cancelled" : CodeFromLastError(err);
        return false;
    }

    // Publish: rename the completed temp onto the final name. REPLACE_EXISTING
    // only when the caller opted into overwrite (the guard was honored above);
    // without it, a target that appeared meanwhile surfaces as "exists".
    DWORD moveFlags = MOVEFILE_WRITE_THROUGH;
    if (overwrite)
        moveFlags |= static_cast<DWORD>(MOVEFILE_REPLACE_EXISTING);
    if (!MoveFileExW(tmpW.c_str(), dstW.c_str(), moveFlags))
    {
        const DWORD err = GetLastError();
        DeleteFileW(tmpW.c_str());
        code = CodeFromLastError(err);
        return false;
    }
    return true;
}

// Measures a tree's byte size without descending into directory reparse points
// (they count as zero and are not followed). Best-effort: false on an I/O error.
bool TreeSize(const std::wstring& rootW, uint64_t& outBytes)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(rootW.c_str(), GetFileExInfoStandard, &fad))
        return false;
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        outBytes += (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
        return true;
    }
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return true;

    const std::wstring pattern = rootW + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                               FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool ok = true;
    do
    {
        if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0)
            continue;
        const std::wstring child = rootW + L"\\" + fd.cFileName;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            if (!TreeSize(child, outBytes))
            {
                ok = false;
                break;
            }
        }
        else if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            outBytes +=
                (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | static_cast<uint64_t>(fd.nFileSizeLow);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

// Recursively copies a file or directory. A directory reparse point discovered
// during the walk is NOT followed (its target is left untouched); only real
// directories are descended (mcp-spec.md C.6.3). 'ctx.base' accumulates the
// running byte total for progress.
bool CopyTree(const std::wstring& srcW, const std::wstring& dstW, bool overwrite, ProgressCtx& ctx,
              const char*& code)
{
    if (ctx.progress->StopRequested())
    {
        code = "cancelled";
        return false;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(srcW.c_str(), GetFileExInfoStandard, &fad))
    {
        code = CodeFromLastError(GetLastError());
        return false;
    }
    const bool isDir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool isReparse = (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

    if (!isDir)
    {
        ctx.item = &dstW;
        if (!CopyOneFile(srcW, dstW, overwrite, ctx, code))
            return false;
        ctx.base += (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
        return true;
    }

    if (!CreateDirectoryW(dstW.c_str(), nullptr))
    {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS)
        {
            code = CodeFromLastError(err);
            return false;
        }
    }
    if (isReparse)
        return true; // never descend into a directory reparse point

    const std::wstring pattern = srcW + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                               FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool ok = true;
    do
    {
        if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0)
            continue;
        const std::wstring childSrc = srcW + L"\\" + fd.cFileName;
        const std::wstring childDst = dstW + L"\\" + fd.cFileName;
        if (!CopyTree(childSrc, childDst, overwrite, ctx, code))
        {
            ok = false;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

// Removes one entry. A reparse point (file or directory) is removed as a link,
// never its target's contents; a real non-empty directory needs 'recursive', and
// its own child reparse points are likewise removed, not followed (T2.1).
const char* DeleteEntry(const std::wstring& w, DWORD attrs, bool recursive, mcp::IMcpProgress& progress)
{
    if (progress.StopRequested())
        return "cancelled";

    const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool isReparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

    if (isDir)
    {
        if (isReparse)
        {
            if (!RemoveDirectoryW(w.c_str()))
                return CodeFromLastError(GetLastError());
            return nullptr;
        }

        const std::wstring pattern = w + L"\\*";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                   FIND_FIRST_EX_LARGE_FETCH);
        if (h != INVALID_HANDLE_VALUE)
        {
            const char* childCode = nullptr;
            do
            {
                if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0)
                    continue;
                if (!recursive)
                {
                    childCode = "notEmpty";
                    break;
                }
                const std::wstring child = w + L"\\" + fd.cFileName;
                childCode = DeleteEntry(child, fd.dwFileAttributes, recursive, progress);
                if (childCode != nullptr)
                    break;
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            if (childCode != nullptr)
                return childCode;
        }
        if (!RemoveDirectoryW(w.c_str()))
            return CodeFromLastError(GetLastError());
        return nullptr;
    }

    if (attrs & FILE_ATTRIBUTE_READONLY)
        SetFileAttributesW(w.c_str(), attrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    if (!DeleteFileW(w.c_str()))
        return CodeFromLastError(GetLastError());
    return nullptr;
}

// Cross-volume move fallback: copy the tree, then delete the source tree. Both
// legs honour the no-reparse-traversal rule; a child junction is therefore not
// re-created on the far volume (a documented limitation, safer than following it).
const char* MoveCrossVolume(const std::wstring& srcW, const std::wstring& dstW, bool overwrite,
                            mcp::IMcpProgress& progress)
{
    const DWORD dstPre = GetFileAttributesW(dstW.c_str());
    const bool dstPreexisted = (dstPre != INVALID_FILE_ATTRIBUTES);

    uint64_t total = 0;
    const bool sized = TreeSize(srcW, total);
    ProgressCtx ctx;
    ctx.progress = &progress;
    ctx.base = 0;
    ctx.total = sized ? total : 0;
    ctx.item = nullptr;
    ctx.cancelled = false;

    const char* code = nullptr;
    if (!CopyTree(srcW, dstW, overwrite, ctx, code))
    {
        // The source is untouched until the copy leg fully succeeds, so a failed
        // cross-volume move is recoverable; still clear a destination this leg
        // created so no partial persists under the final name (mcp-spec.md C.6.5).
        if (!dstPreexisted)
        {
            const DWORD a = GetFileAttributesW(dstW.c_str());
            if (a != INVALID_FILE_ATTRIBUTES)
            {
                NoStopProgress noStop;
                DeleteEntry(dstW, a, true, noStop);
            }
        }
        return code != nullptr ? code : "ioError";
    }

    const DWORD attrs = GetFileAttributesW(srcW.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return CodeFromLastError(GetLastError());
    return DeleteEntry(srcW, attrs, true, progress);
}

} // namespace

mcp::ListResult CFileOpsWin::List(const mcp::PathSpec& path)
{
    mcp::ListResult r;
    std::wstring dir;
    if (!EffectiveWidePath(path, dir))
    {
        r.errorCode = "invalidPath";
        return r;
    }

    const char* denied = ConfineExisting(dir, mcp::PathAccess::Read, *Allowlist);
    if (denied != nullptr)
    {
        r.errorCode = denied;
        return r;
    }

    const std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                               FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
    {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) // an empty directory has no entries, not an error
        {
            r.ok = true;
            return r;
        }
        r.errorCode = CodeFromLastError(e);
        return r;
    }
    do
    {
        if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0)
            continue;
        mcp::FileEntry e;
        e.name = Utf8FromWide(fd.cFileName);
        e.kind = mcp::PathKind::Disk;
        e.size = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                     ? 0u
                     : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) |
                        static_cast<uint64_t>(fd.nFileSizeLow));
        e.mtime = Iso8601FromFileTime(fd.ftLastWriteTime);
        e.attrs = static_cast<uint32_t>(fd.dwFileAttributes);
        r.entries.push_back(e);
    } while (FindNextFileW(h, &fd));
    const DWORD lastErr = GetLastError();
    FindClose(h);
    if (lastErr != ERROR_NO_MORE_FILES)
    {
        r.entries.clear();
        r.errorCode = CodeFromLastError(lastErr);
        return r;
    }
    r.ok = true;
    return r;
}

mcp::StatResult CFileOpsWin::Stat(const mcp::PathSpec& path)
{
    mcp::StatResult r;
    std::wstring w;
    if (!EffectiveWidePath(path, w))
    {
        r.errorCode = "invalidPath";
        return r;
    }

    HANDLE h = OpenForResolve(w);
    if (h == INVALID_HANDLE_VALUE)
    {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
        {
            r.ok = true; // "absent" is a valid stat result, not an error (C.3.3)
            r.exists = false;
            return r;
        }
        r.errorCode = CodeFromLastError(e);
        return r;
    }
    std::wstring resolved;
    const bool gotPath = ResolvedPath(h, resolved);
    BY_HANDLE_FILE_INFORMATION info;
    const BOOL gotInfo = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if (!gotPath || !gotInfo)
    {
        r.errorCode = "ioError";
        return r;
    }
    if (!mcp::IsDiskPathAllowed(Utf8FromWide(resolved), *Allowlist, mcp::PathAccess::Read))
    {
        r.errorCode = "accessDenied";
        return r;
    }

    r.ok = true;
    r.exists = true;
    r.kind = mcp::PathKind::Disk;
    r.size = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                 ? 0u
                 : ((static_cast<uint64_t>(info.nFileSizeHigh) << 32) |
                    static_cast<uint64_t>(info.nFileSizeLow));
    r.mtime = Iso8601FromFileTime(info.ftLastWriteTime);
    r.attrs = static_cast<uint32_t>(info.dwFileAttributes);
    return r;
}

mcp::OpResult CFileOpsWin::Copy(const mcp::PathSpec& src, const mcp::PathSpec& dst,
                                const mcp::OpFlags& flags, mcp::IMcpProgress& progress)
{
    mcp::OpResult r;
    std::wstring srcW, dstW;
    if (!EffectiveWidePath(src, srcW) || !EffectiveWidePath(dst, dstW))
    {
        r.errorCode = "invalidPath";
        return r;
    }

    // Resolve + confine the real source (Read): a top-level junction to an
    // in-root target copies the target's contents; one to an out-of-root target
    // is refused here. Operating on the resolved path also keeps the recursion's
    // top node a real directory.
    HANDLE hs = OpenForResolve(srcW);
    if (hs == INVALID_HANDLE_VALUE)
    {
        r.errorCode = CodeFromLastError(GetLastError());
        return r;
    }
    std::wstring srcResolved;
    const bool gotSrc = ResolvedPath(hs, srcResolved);
    CloseHandle(hs);
    if (!gotSrc)
    {
        r.errorCode = "ioError";
        return r;
    }
    if (!mcp::IsDiskPathAllowed(Utf8FromWide(srcResolved), *Allowlist, mcp::PathAccess::Read))
    {
        r.errorCode = "accessDenied";
        return r;
    }

    std::wstring dstParent;
    if (!WideParent(dstW, dstParent))
    {
        r.errorCode = "invalidPath";
        return r;
    }
    const char* denied = ConfineExisting(dstParent, mcp::PathAccess::Write, *Allowlist);
    if (denied != nullptr)
    {
        r.errorCode = denied;
        return r;
    }

    // Whether the destination top already existed decides cleanup policy on
    // failure below (mcp-spec.md C.6.5): a destination this operation created is
    // removed; a pre-existing one (a merge copy) is left as the user had it.
    const DWORD dstPre = GetFileAttributesW(dstW.c_str());
    const bool dstPreexisted = (dstPre != INVALID_FILE_ATTRIBUTES);

    uint64_t total = 0;
    const bool sized = TreeSize(srcResolved, total);

    ProgressCtx ctx;
    ctx.progress = &progress;
    ctx.base = 0;
    ctx.total = sized ? total : 0;
    ctx.item = nullptr;
    ctx.cancelled = false;

    const char* code = nullptr;
    if (!CopyTree(srcResolved, dstW, flags.overwrite, ctx, code))
    {
        // Reliability (mcp-spec.md C.6.5): if this operation created the
        // destination top (a directory tree), remove the partial so nothing
        // persists under the final name. A single-file copy already left only a
        // temp, which CopyOneFile deleted; a pre-existing destination is untouched.
        if (!dstPreexisted)
        {
            const DWORD a = GetFileAttributesW(dstW.c_str());
            if (a != INVALID_FILE_ATTRIBUTES)
            {
                NoStopProgress noStop; // cleanup must run even though the sink now stops
                DeleteEntry(dstW, a, true, noStop);
            }
        }
        r.errorCode = code != nullptr ? code : "ioError";
        return r;
    }

    r.ok = true;
    r.bytes = ctx.base;
    // `verified` (mcp-spec.md C.3.3): the copied byte total matches the measured
    // source size. A cheap integrity check; a content hash is a later strengthening.
    r.flag = sized && (ctx.base == total);
    return r;
}

mcp::OpResult CFileOpsWin::Move(const mcp::PathSpec& src, const mcp::PathSpec& dst,
                                const mcp::OpFlags& flags, mcp::IMcpProgress& progress)
{
    mcp::OpResult r;
    std::wstring srcW, dstW;
    if (!EffectiveWidePath(src, srcW) || !EffectiveWidePath(dst, dstW))
    {
        r.errorCode = "invalidPath";
        return r;
    }

    // A move removes the source, so confine the source's parent (Write) rather
    // than following the source itself — a junction source is renamed as a link,
    // not followed. Confine the destination parent (Write) too.
    std::wstring srcParent;
    if (!WideParent(srcW, srcParent))
    {
        r.errorCode = "invalidPath";
        return r;
    }
    const char* d1 = ConfineExisting(srcParent, mcp::PathAccess::Write, *Allowlist);
    if (d1 != nullptr)
    {
        r.errorCode = d1;
        return r;
    }
    std::wstring dstParent;
    if (!WideParent(dstW, dstParent))
    {
        r.errorCode = "invalidPath";
        return r;
    }
    const char* d2 = ConfineExisting(dstParent, mcp::PathAccess::Write, *Allowlist);
    if (d2 != nullptr)
    {
        r.errorCode = d2;
        return r;
    }

    DWORD moveFlags = MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH;
    if (flags.overwrite)
        moveFlags |= MOVEFILE_REPLACE_EXISTING; // else an existing target -> ERROR_ALREADY_EXISTS -> "exists"

    ProgressCtx ctx;
    ctx.progress = &progress;
    ctx.base = 0;
    ctx.total = 0;
    ctx.item = &dstW;
    ctx.cancelled = false;

    if (MoveFileWithProgressW(srcW.c_str(), dstW.c_str(), &ProgressRoutine, &ctx, moveFlags))
    {
        r.ok = true;
        r.flag = true; // {moved:true}
        return r;
    }

    const DWORD err = GetLastError();
    if (ctx.cancelled)
    {
        r.errorCode = "cancelled";
        return r;
    }
    if (err == ERROR_NOT_SAME_DEVICE)
    {
        // MoveFileWithProgressW copies files across volumes itself but not whole
        // directory trees; fall back to an explicit copy-then-delete.
        const char* code = MoveCrossVolume(srcW, dstW, flags.overwrite, progress);
        if (code != nullptr)
        {
            r.errorCode = code;
            return r;
        }
        r.ok = true;
        r.flag = true;
        return r;
    }
    r.errorCode = CodeFromLastError(err);
    return r;
}

mcp::OpResult CFileOpsWin::Delete(const mcp::PathSpec& path, const mcp::OpFlags& flags,
                                  mcp::IMcpProgress& progress)
{
    mcp::OpResult r;
    // The allowDelete guard is enforced in the engine before dispatch (T1.4); the
    // backend re-checks it (defence in depth, D-07) so no path can delete without it.
    if (!flags.allowDelete)
    {
        r.errorCode = "allowDeleteRequired";
        return r;
    }

    std::wstring w;
    if (!EffectiveWidePath(path, w))
    {
        r.errorCode = "invalidPath";
        return r;
    }

    // Confine the parent (Write): removal is a write to the containing directory,
    // and a reparse-point target is removed as a link, so its own (possibly
    // out-of-root) resolved target must not gate the removal.
    std::wstring parent;
    if (!WideParent(w, parent))
    {
        r.errorCode = "invalidPath"; // refuse to delete a drive/share root
        return r;
    }
    const char* denied = ConfineExisting(parent, mcp::PathAccess::Write, *Allowlist);
    if (denied != nullptr)
    {
        r.errorCode = denied;
        return r;
    }

    const DWORD attrs = GetFileAttributesW(w.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
    {
        r.errorCode = CodeFromLastError(GetLastError());
        return r;
    }

    const char* code = DeleteEntry(w, attrs, flags.recursive, progress);
    if (code != nullptr)
    {
        r.errorCode = code;
        return r;
    }
    r.ok = true;
    r.flag = true; // {deleted:true}
    return r;
}

mcp::OpResult CFileOpsWin::MakeDir(const mcp::PathSpec& path)
{
    mcp::OpResult r;
    std::wstring target;
    if (!EffectiveWidePath(path, target))
    {
        r.errorCode = "invalidPath";
        return r;
    }

    const DWORD existing = GetFileAttributesW(target.c_str());
    if (existing != INVALID_FILE_ATTRIBUTES)
    {
        if (existing & FILE_ATTRIBUTE_DIRECTORY)
        {
            r.ok = true;
            r.flag = false; // already present: created nothing (idempotent)
            return r;
        }
        r.errorCode = "exists";
        r.message = "a file already exists at the path";
        return r;
    }

    // Walk up collecting the missing segments and the nearest existing ancestor.
    std::vector<std::wstring> toCreate;
    std::wstring ancestor;
    std::wstring cur = target;
    for (;;)
    {
        toCreate.push_back(cur);
        std::wstring parent;
        if (!WideParent(cur, parent))
            break; // reached a drive/share root
        if (GetFileAttributesW(parent.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            ancestor = parent;
            break;
        }
        cur = parent;
    }

    // Confine the nearest existing ancestor (Write), so a junction in the chain
    // cannot land the new directory outside the roots (mcp-spec.md C.6.3).
    if (!ancestor.empty())
    {
        const char* denied = ConfineExisting(ancestor, mcp::PathAccess::Write, *Allowlist);
        if (denied != nullptr)
        {
            r.errorCode = denied;
            return r;
        }
    }

    // Create from the deepest existing ancestor down to the target.
    for (size_t i = toCreate.size(); i-- > 0;)
    {
        if (!CreateDirectoryW(toCreate[i].c_str(), nullptr))
        {
            const DWORD err = GetLastError();
            if (err != ERROR_ALREADY_EXISTS)
            {
                r.errorCode = CodeFromLastError(err);
                return r;
            }
        }
    }
    r.ok = true;
    r.flag = true; // {created:true}
    return r;
}
