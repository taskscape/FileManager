// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP disk file-ops boundary probe (mcp-spec.md T2.1 acceptance).
//
// Compiled by tools/test-mcp-fileops.ps1 from the plug-in's server/fileops_win.cpp
// and the host-independent engine's path_kind.cpp, with ONLY the engine and
// server include paths and the Windows SDK (kernel32) — no plug-in, host, SDK
// plug-in, or WinLib libraries. It exercises CFileOpsWin (the Win32 \\?\ IFileOps
// backend) against a REAL temp file system through an in-memory double for the
// progress seam, proving list/stat/copy/move/delete/mkdir behave per the spec:
// long \\?\ paths, large trees, overwrite and allowDelete guards, resolved-path
// confinement to the allowlist, cooperative cancellation that leaves no partial
// target, and the rule that a recursive delete removes a directory reparse point
// without ever traversing into its target. It also checks the T2.2 reliability
// invariant (C.6.5): a copy publishes atomically through a temp sibling, so after
// a successful OR a cancelled copy no `*.mcpsrv-tmp-*` sibling is left behind.
//
// Like the engine probe, fileops_win.cpp is compiled here exactly as it is in
// mcpsrv.spl (PrecompiledHeader=NotUsing), so a regression in the disk backend
// fails this probe rather than only surfacing once the server is assembled.
//
// Capability-gated cases (a second volume for a cross-volume move; creating a
// junction, which needs an NTFS temp volume) print a SKIP note and do not fail,
// mirroring the repository's second-volume UI-test convention.

#include <windows.h>
#include <winioctl.h>

#include "fileops_win.h"
#include "mcp_engine.h"
#include "mcp_model.h"
#include "path_kind.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace
{

int g_failures = 0;

void Check(bool condition, const char* what)
{
    if (condition)
        std::printf("  ok   %s\n", what);
    else
    {
        std::printf("  FAIL %s\n", what);
        ++g_failures;
    }
}

void Skip(const char* what, const char* why)
{
    std::printf("  skip %s (%s)\n", what, why);
}

// --- conversions / small Win32 helpers --------------------------------------

std::wstring W(const std::string& s)
{
    if (s.empty())
        return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string U8(const std::wstring& w)
{
    if (w.empty())
        return std::string();
    const int n =
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

// Builds a PathSpec the way the engine does before dispatch: raw + normalized
// \\?\ form. Normalization failure leaves `normalized` empty (the backend then
// reports the form error itself).
mcp::PathSpec Spec(const std::string& raw)
{
    mcp::PathSpec s = mcp::MakePathSpec(raw);
    std::string reason;
    mcp::NormalizeDiskPath(raw, s.normalized, reason);
    return s;
}

bool ExistsW(const std::wstring& w)
{
    return GetFileAttributesW(w.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool IsDirW(const std::wstring& w)
{
    const DWORD a = GetFileAttributesW(w.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

uint64_t SizeW(const std::wstring& w)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
}

bool WriteFileOfSize(const std::wstring& w, uint64_t bytes)
{
    HANDLE h =
        CreateFileW(w.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    std::vector<char> chunk(64 * 1024, 'x');
    uint64_t left = bytes;
    bool ok = true;
    while (left > 0)
    {
        const DWORD n = static_cast<DWORD>(left < chunk.size() ? left : chunk.size());
        DWORD written = 0;
        if (!WriteFile(h, chunk.data(), n, &written, nullptr) || written != n)
        {
            ok = false;
            break;
        }
        left -= n;
    }
    CloseHandle(h);
    return ok;
}

// Best-effort recursive remove for test teardown. Independent of the code under
// test so a backend bug cannot leave the temp tree un-cleaned; a directory
// reparse point is removed as a link, never traversed.
void RemoveTreeW(const std::wstring& w)
{
    const DWORD a = GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES)
        return;
    if ((a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT))
    {
        const std::wstring pat = w + L"\\*";
        WIN32_FIND_DATAW fd;
        HANDLE h =
            FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0)
                    continue;
                RemoveTreeW(w + L"\\" + fd.cFileName);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryW(w.c_str());
    }
    else if (a & FILE_ATTRIBUTE_DIRECTORY)
    {
        RemoveDirectoryW(w.c_str()); // directory reparse point: remove the link only
    }
    else
    {
        if (a & FILE_ATTRIBUTE_READONLY)
            SetFileAttributesW(w.c_str(), a & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
        DeleteFileW(w.c_str());
    }
}

// Creates an NTFS directory junction (mount point) at linkDir pointing to
// targetPlain. Junctions need no special privilege (unlike symlinks), but the
// volume must be NTFS. Returns false if the volume cannot host one.
struct ReparseJunctionHeader
{
    DWORD ReparseTag;
    WORD ReparseDataLength;
    WORD Reserved;
    WORD SubstituteNameOffset;
    WORD SubstituteNameLength;
    WORD PrintNameOffset;
    WORD PrintNameLength;
    WCHAR PathBuffer[1];
};

bool CreateJunction(const std::wstring& linkDir, const std::wstring& targetPlain)
{
    if (!CreateDirectoryW(linkDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        return false;
    HANDLE h = CreateFileW(linkDir.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    const std::wstring subst = L"\\??\\" + targetPlain;
    const std::wstring print = targetPlain;
    const size_t substBytes = subst.size() * sizeof(wchar_t);
    const size_t printBytes = print.size() * sizeof(wchar_t);
    const size_t pathBytes = substBytes + sizeof(wchar_t) + printBytes + sizeof(wchar_t);
    const size_t headerLen = offsetof(ReparseJunctionHeader, PathBuffer);

    std::vector<char> buf(headerLen + pathBytes, 0);
    ReparseJunctionHeader* rb = reinterpret_cast<ReparseJunctionHeader*>(buf.data());
    rb->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    rb->Reserved = 0;
    rb->ReparseDataLength = static_cast<WORD>(8 + pathBytes); // the 4 WORDs + the path buffer
    rb->SubstituteNameOffset = 0;
    rb->SubstituteNameLength = static_cast<WORD>(substBytes);
    rb->PrintNameOffset = static_cast<WORD>(substBytes + sizeof(wchar_t));
    rb->PrintNameLength = static_cast<WORD>(printBytes);

    char* pathBase = reinterpret_cast<char*>(rb->PathBuffer);
    std::memcpy(pathBase + rb->SubstituteNameOffset, subst.c_str(), substBytes);
    std::memcpy(pathBase + rb->PrintNameOffset, print.c_str(), printBytes);

    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, rb,
                                    static_cast<DWORD>(headerLen + pathBytes), nullptr, 0, &returned, nullptr);
    CloseHandle(h);
    if (!ok)
        RemoveDirectoryW(linkDir.c_str());
    return ok != 0;
}

// Progress seam double. Counts reports; optionally requests a cooperative stop
// once `reports` exceeds `stopAfter` (negative = never stop).
class ProgressDouble : public mcp::IMcpProgress
{
public:
    void Report(uint64_t done, uint64_t total, const std::wstring&) override
    {
        ++reports;
        lastDone = done;
        lastTotal = total;
    }
    bool StopRequested() override { return stopAfter >= 0 && reports > stopAfter; }

    int reports = 0;
    uint64_t lastDone = 0;
    uint64_t lastTotal = 0;
    int stopAfter = -1;
};

// True if any temp-publish sibling (`*.mcpsrv-tmp-*`, the name CopyOneFile uses
// while a copy is in flight) remains in `dirW`. After a successful OR a cancelled
// copy there must be none: the rename-publish moved it into place, or the
// cancel/cleanup removed it (mcp-spec.md C.6.5).
bool AnyTempSibling(const std::wstring& dirW)
{
    const std::wstring pattern = dirW + L"\\*.mcpsrv-tmp-*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    const bool any = (h != INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE)
        FindClose(h);
    return any;
}

} // namespace

int main()
{
    std::printf("MCP disk file-ops probe (T2.1)\n");

    // --- temp sandbox + allowlist -------------------------------------------
    std::vector<wchar_t> tempBuf(MAX_PATH + 1);
    const DWORD tlen = GetTempPathW(static_cast<DWORD>(tempBuf.size()), tempBuf.data());
    if (tlen == 0 || tlen > tempBuf.size())
    {
        std::printf("  FAIL could not resolve %%TEMP%%\n");
        return 1;
    }
    std::wstring tempBase(tempBuf.data(), tlen);
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc); // a monotonic counter, not wrap-prone GetTickCount
    wchar_t uniq[64];
    std::swprintf(uniq, 64, L"mcp_fileops_%lu_%llx", GetCurrentProcessId(),
                  static_cast<unsigned long long>(qpc.QuadPart));
    std::wstring rootW = tempBase + uniq; // e.g. C:\Users\...\Temp\mcp_fileops_pid_counter
    if (!CreateDirectoryW(rootW.c_str(), nullptr))
    {
        std::printf("  FAIL could not create the temp sandbox\n");
        return 1;
    }
    const std::string rootU8 = U8(rootW);

    // Allowlist: exactly the sandbox, writes confined, reads confined (no
    // ReadBeyondRoots) so confinement failures surface for reads too.
    mcp::RootAllowlist policy = mcp::ParseRootAllowlist(rootU8, false);
    Check(policy.roots.size() == 1, "allowlist parsed the sandbox root");

    CFileOpsWin ops(policy);
    mcp::IFileOps& fs = ops;
    ProgressDouble noStop; // shared no-op progress for the non-cancellation cases

    // --- fs_mkdir ------------------------------------------------------------
    {
        const std::string nested = rootU8 + "\\a\\b\\c";
        mcp::OpResult r = fs.MakeDir(Spec(nested));
        Check(r.ok && r.flag, "mkdir creates a nested directory chain");
        Check(IsDirW(W(nested)), "the nested directory exists on disk");

        mcp::OpResult again = fs.MakeDir(Spec(nested));
        Check(again.ok && !again.flag, "mkdir is idempotent (created:false when it already exists)");
    }

    // --- fs_list / fs_stat ---------------------------------------------------
    {
        const std::string dir = rootU8 + "\\listing";
        fs.MakeDir(Spec(dir));
        Check(WriteFileOfSize(W(dir + "\\file1.txt"), 5), "fixture: file1.txt (5 bytes)");
        fs.MakeDir(Spec(dir + "\\sub"));

        mcp::ListResult lr = fs.List(Spec(dir));
        Check(lr.ok && lr.entries.size() == 2, "list returns the directory's two entries");
        bool sawFile = false, sawDir = false;
        for (size_t i = 0; i < lr.entries.size(); ++i)
        {
            if (lr.entries[i].name == "file1.txt")
                sawFile = lr.entries[i].size == 5 && (lr.entries[i].attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
            if (lr.entries[i].name == "sub")
                sawDir = (lr.entries[i].attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        }
        Check(sawFile, "list reports the file with its real size and file attribute");
        Check(sawDir, "list reports the subdirectory with the directory attribute");

        mcp::StatResult sf = fs.Stat(Spec(dir + "\\file1.txt"));
        Check(sf.ok && sf.exists && sf.size == 5, "stat reports an existing file's size");
        mcp::StatResult sd = fs.Stat(Spec(dir));
        Check(sd.ok && sd.exists && (sd.attrs & FILE_ATTRIBUTE_DIRECTORY), "stat reports a directory");
        mcp::StatResult sn = fs.Stat(Spec(dir + "\\nope.txt"));
        Check(sn.ok && !sn.exists, "stat of an absent path is ok with exists:false");

        mcp::ListResult le = fs.List(Spec(dir + "\\sub"));
        Check(le.ok && le.entries.empty(), "list of an empty directory is ok with no entries");
    }

    // --- fs_copy (file) + overwrite guard + verification ---------------------
    {
        const std::string src = rootU8 + "\\copy_src.bin";
        const std::string dst = rootU8 + "\\copy_dst.bin";
        Check(WriteFileOfSize(W(src), 4096), "fixture: 4096-byte copy source");

        mcp::OpFlags noOverwrite;
        mcp::OpResult c = fs.Copy(Spec(src), Spec(dst), noOverwrite, noStop);
        Check(c.ok && c.bytes == 4096 && c.flag, "copy reports bytesCopied and verified:true");
        Check(SizeW(W(dst)) == 4096, "the copied file has the full size");

        mcp::OpResult c2 = fs.Copy(Spec(src), Spec(dst), noOverwrite, noStop);
        Check(!c2.ok && c2.errorCode == "exists", "copy without overwrite refuses an existing target");

        mcp::OpFlags overwrite;
        overwrite.overwrite = true;
        mcp::OpResult c3 = fs.Copy(Spec(src), Spec(dst), overwrite, noStop);
        Check(c3.ok, "copy with overwrite:true replaces the target");
        // C.6.5: a successful copy published atomically — no temp sibling lingers.
        Check(!AnyTempSibling(rootW), "a successful copy leaves no temp-publish sibling behind");
    }

    // --- fs_copy (tree) ------------------------------------------------------
    {
        const std::string tree = rootU8 + "\\tree";
        fs.MakeDir(Spec(tree + "\\d1\\d2"));
        WriteFileOfSize(W(tree + "\\root.bin"), 1000);
        WriteFileOfSize(W(tree + "\\d1\\a.bin"), 2000);
        WriteFileOfSize(W(tree + "\\d1\\d2\\b.bin"), 4000);
        const uint64_t expected = 7000;

        const std::string copy = rootU8 + "\\tree_copy";
        mcp::OpFlags f;
        mcp::OpResult r = fs.Copy(Spec(tree), Spec(copy), f, noStop);
        Check(r.ok && r.bytes == expected && r.flag, "copy of a tree sums bytes and verifies");
        Check(SizeW(W(copy + "\\d1\\d2\\b.bin")) == 4000, "a deeply nested file is copied intact");
    }

    // --- fs_move (same volume) + overwrite guard -----------------------------
    {
        const std::string src = rootU8 + "\\mv_src.txt";
        const std::string dst = rootU8 + "\\mv_dst.txt";
        WriteFileOfSize(W(src), 123);
        mcp::OpFlags f;
        mcp::OpResult m = fs.Move(Spec(src), Spec(dst), f, noStop);
        Check(m.ok && m.flag, "move renames within a volume (moved:true)");
        Check(!ExistsW(W(src)) && SizeW(W(dst)) == 123, "move removed the source and kept the target");

        const std::string s2 = rootU8 + "\\mv2.txt";
        WriteFileOfSize(W(s2), 1);
        mcp::OpResult mo = fs.Move(Spec(s2), Spec(dst), f, noStop);
        Check(!mo.ok && mo.errorCode == "exists", "move without overwrite refuses an existing target");
        mcp::OpFlags ovw;
        ovw.overwrite = true;
        mcp::OpResult mo2 = fs.Move(Spec(s2), Spec(dst), ovw, noStop);
        Check(mo2.ok && !ExistsW(W(s2)), "move with overwrite:true replaces the target");
    }

    // --- fs_delete guards ----------------------------------------------------
    {
        const std::string f = rootU8 + "\\del_me.txt";
        WriteFileOfSize(W(f), 10);
        mcp::OpFlags noGuard;
        mcp::OpResult d0 = fs.Delete(Spec(f), noGuard, noStop);
        Check(!d0.ok && d0.errorCode == "allowDeleteRequired", "delete refuses without allowDelete");
        Check(ExistsW(W(f)), "the file survived the guarded refusal");

        mcp::OpFlags guard;
        guard.allowDelete = true;
        mcp::OpResult d1 = fs.Delete(Spec(f), guard, noStop);
        Check(d1.ok && d1.flag && !ExistsW(W(f)), "delete with allowDelete removes the file");

        const std::string tree = rootU8 + "\\del_tree";
        fs.MakeDir(Spec(tree + "\\inner"));
        WriteFileOfSize(W(tree + "\\inner\\x.bin"), 1);
        mcp::OpResult dn = fs.Delete(Spec(tree), guard, noStop); // allowDelete but not recursive
        Check(!dn.ok && dn.errorCode == "notEmpty", "delete of a non-empty tree needs recursive");
        mcp::OpFlags rec;
        rec.allowDelete = true;
        rec.recursive = true;
        mcp::OpResult dr = fs.Delete(Spec(tree), rec, noStop);
        Check(dr.ok && !ExistsW(W(tree)), "recursive delete removes the whole tree");
    }

    // --- confinement to the allowlist (resolved path) ------------------------
    {
        // The sandbox's own parent (%TEMP%) exists but is outside the single root.
        std::wstring parentW;
        {
            const size_t sep = rootW.find_last_of(L'\\');
            parentW = (sep == std::wstring::npos) ? rootW : rootW.substr(0, sep);
        }
        const std::string parentU8 = U8(parentW);
        mcp::ListResult lr = fs.List(Spec(parentU8));
        Check(!lr.ok && lr.errorCode == "accessDenied", "list outside the allowlist is refused");
        mcp::OpResult mk = fs.MakeDir(Spec(parentU8 + "\\mcp_escape_dir"));
        Check(!mk.ok && mk.errorCode == "accessDenied", "mkdir outside the allowlist is refused");
    }

    // --- long \\?\ path ------------------------------------------------------
    {
        std::string longDir = rootU8 + "\\long";
        for (int i = 0; i < 8; ++i)
            longDir += "\\sxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"; // 50 chars each
        const bool overMaxPath = (longDir.size() > 260);
        mcp::OpResult mk = fs.MakeDir(Spec(longDir));
        // A path past MAX_PATH can only be queried through its \\?\ form.
        Check(overMaxPath && mk.ok && IsDirW(W(Spec(longDir).normalized)),
              "mkdir builds a path longer than MAX_PATH");
        const std::string longFile = longDir + "\\leaf.bin";
        Check(WriteFileOfSize(W(Spec(longFile).normalized), 42), "fixture: file at a long path");
        mcp::StatResult st = fs.Stat(Spec(longFile));
        Check(st.ok && st.exists && st.size == 42, "stat resolves a path longer than MAX_PATH");
    }

    // --- cooperative cancellation leaves no partial target -------------------
    {
        const std::string src = rootU8 + "\\cancel_src.bin";
        const std::string dst = rootU8 + "\\cancel_dst.bin";
        Check(WriteFileOfSize(W(src), 8ull * 1024 * 1024), "fixture: 8 MiB cancel source");
        ProgressDouble cancel;
        cancel.stopAfter = 0; // request a stop on the first progress callback
        mcp::OpFlags f;
        mcp::OpResult c = fs.Copy(Spec(src), Spec(dst), f, cancel);
        Check(!c.ok && c.errorCode == "cancelled", "a cancelled copy reports cancelled");
        Check(!ExistsW(W(dst)), "a cancelled copy leaves no partial target under the final name");
        // C.6.5: the atomic temp-publish must leave no half-written temp behind.
        Check(!AnyTempSibling(rootW), "a cancelled copy leaves no temp-publish sibling behind");
    }

    // --- recursive delete does not traverse a directory reparse point --------
    {
        const std::string real = rootU8 + "\\reparse_real";
        fs.MakeDir(Spec(real));
        Check(WriteFileOfSize(W(real + "\\sentinel.txt"), 7), "fixture: junction target with a sentinel");

        const std::string container = rootU8 + "\\reparse_box";
        fs.MakeDir(Spec(container));
        const std::wstring linkW = W(container + "\\link");
        if (!CreateJunction(linkW, W(real)))
        {
            Skip("recursive delete preserves a junction's target", "could not create an NTFS junction");
        }
        else
        {
            mcp::OpFlags rec;
            rec.allowDelete = true;
            rec.recursive = true;
            mcp::OpResult dr = fs.Delete(Spec(container), rec, noStop);
            Check(dr.ok && !ExistsW(W(container)), "recursive delete removes the container and the junction");
            Check(ExistsW(W(real)) && SizeW(W(real + "\\sentinel.txt")) == 7,
                  "the junction's target and its contents were NOT traversed or deleted");
        }
    }

    // --- cross-volume move (capability-gated) --------------------------------
    {
        const char* second = std::getenv("FILEMANAGER_MCP_SECOND_VOLUME");
        if (second == nullptr || second[0] == '\0')
        {
            Skip("cross-volume move", "set FILEMANAGER_MCP_SECOND_VOLUME to a writable dir on another volume");
        }
        else
        {
            const std::string secondRoot = std::string(second);
            // The destination volume must be in the allowlist for a write, so build
            // a fresh policy covering both roots and a backend bound to it.
            mcp::RootAllowlist twoRoots = mcp::ParseRootAllowlist(rootU8 + ";" + secondRoot, false);
            CFileOpsWin xops(twoRoots);
            mcp::IFileOps& xfs = xops;

            const std::string src = rootU8 + "\\xvol_src";
            xfs.MakeDir(Spec(src + "\\sub"));
            WriteFileOfSize(W(src + "\\top.bin"), 2048);
            WriteFileOfSize(W(src + "\\sub\\deep.bin"), 4096);
            const std::string dst = secondRoot + "\\xvol_dst";
            mcp::OpFlags f;
            mcp::OpResult m = xfs.Move(Spec(src), Spec(dst), f, noStop);
            Check(m.ok && m.flag, "cross-volume move reports moved:true");
            Check(!ExistsW(W(src)) && SizeW(W(dst + "\\sub\\deep.bin")) == 4096,
                  "cross-volume move copied the whole tree then removed the source");
            RemoveTreeW(W(dst));
        }
    }

    // --- teardown ------------------------------------------------------------
    RemoveTreeW(rootW);

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
