// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP Server status window implementation (see dlg_status.h). The window lives on
// its own plug-in UI thread (CThread/CThreadQueue, mcp-spec.md C.5.3 #3): the
// CDialog is "modal" only on that thread, so the host message loop is never
// blocked, while the user sees an independent modeless window. A WM_TIMER refresh
// polls the listener's thread-safe queries and tails the audit file. The live
// token is fetched per refresh and never cached in a member, so no second copy of
// the secret outlives the moment it is shown (C.6.2); copy scrubs its stack buffer.
//
//****************************************************************************

#include "precomp.h"

#include <string>
#include <vector>

#include "dlg_status.h"
#include "server/listener.h" // MCPServer queries (endpoint/token/count/audit path)

// Module-private UI-thread and modeless-window registries (C.5.3 #3). The window
// runs its own loop on a CThreadQueue thread and is tracked in a CWindowQueue so
// Release can broadcast WM_CLOSE and wait for it to go (T4.6).
static CWindowQueue StatusWindows("MCP Status Windows");
static CThreadQueue StatusUiThreads("MCP Status UI Thread");

// UI thread -> itself: raise the single window when Status (or Start) is invoked
// again while it is already open (C.5.3 #2). A private WM_APP code avoids clashing
// with the main-thread marshaller's WM_APP+0x4D.
#define WM_MCP_STATUS_FOCUS (WM_APP + 0x51)

#define MCP_STATUS_TIMER_ID 1
#define MCP_STATUS_TIMER_MS 750       // indicator/count/tail refresh cadence
#define MCP_AUDIT_TAIL_BYTES 8192     // bounded tail read (status view only, never the whole log)

// ****************************************************************************
// CMcpStatusDialog
// ****************************************************************************

class CMcpStatusDialog : public CDialog
{
public:
    CMcpStatusDialog(HWND parent, BOOL alwaysOnTop);

protected:
    virtual INT_PTR DialogProc(UINT uMsg, WPARAM wParam, LPARAM lParam);

private:
    void Refresh();       // state, endpoint, count, button enables, token + audit tail
    void RefreshToken();  // apply the current mask/reveal state to the token field
    void LoadAuditTail(); // read the bounded tail of the resolved audit file into the edit

    HWND HParent;             // panel window used only to center; the dialog is owner-less
    BOOL BAlwaysOnTop;
    bool Revealed;            // token shown in full vs masked
    bool WasRunning;          // last observed run state, to re-apply the token field on edges
    unsigned long long LastAuditSize; // only reload the tail when the file actually grew/rotated
};

CMcpStatusDialog::CMcpStatusDialog(HWND parent, BOOL alwaysOnTop)
    // Owner-less (parent NULL) so the window is modeless from the host's view; the
    // panel HWND is kept separately only to center the window (C.8).
    : CDialog(HLanguage, IDD_MCP_STATUS, IDH_STATUS, NULL), HParent(parent),
      BAlwaysOnTop(alwaysOnTop), Revealed(false), WasRunning(false),
      LastAuditSize((unsigned long long)-1) // force the first tail load
{
}

void CMcpStatusDialog::RefreshToken()
{
    HWND field = GetDlgItem(HWindow, IDC_MCP_ST_TOKEN);
    if (!MCPServer.IsRunning())
    {
        SetWindowText(field, "");
        return;
    }
    char tok[MCP_TOKEN_HEX_LEN + 1];
    MCPServer.GetToken(tok, sizeof(tok));
    if (Revealed)
        SetWindowText(field, tok);
    else
    {
        // Masked view: asterisks of the token's own length. The length is a fixed
        // public constant, so this leaks nothing of the secret (C.6.2).
        std::string masked(strlen(tok), '*');
        SetWindowText(field, masked.c_str());
    }
    SecureZeroMemory(tok, sizeof(tok)); // never leave the secret on the stack
}

void CMcpStatusDialog::LoadAuditTail()
{
    HWND edit = GetDlgItem(HWindow, IDC_MCP_ST_AUDIT);
    std::wstring path;
    MCPServer.GetAuditPath(path);
    if (path.empty())
    {
        SetWindowText(edit, LoadStr(IDS_STATUS_AUDIT_NONE));
        LastAuditSize = (unsigned long long)-1;
        return;
    }
    // Shared read that tolerates the writer's append-open (FILE_APPEND_DATA +
    // FILE_SHARE_READ) and a rotation rename, so tailing never blocks the log.
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
    {
        SetWindowText(edit, LoadStr(IDS_STATUS_AUDIT_NONE));
        LastAuditSize = (unsigned long long)-1;
        return;
    }
    LARGE_INTEGER size;
    size.QuadPart = 0;
    GetFileSizeEx(h, &size);
    unsigned long long total = (unsigned long long)size.QuadPart;
    if (total == LastAuditSize)
    {
        CloseHandle(h);
        return; // unchanged since the last tick: leave the edit (and user scroll) alone
    }
    LastAuditSize = total;

    unsigned long long from = (total > MCP_AUDIT_TAIL_BYTES) ? total - MCP_AUDIT_TAIL_BYTES : 0;
    LARGE_INTEGER move;
    move.QuadPart = (LONGLONG)from;
    SetFilePointerEx(h, move, NULL, FILE_BEGIN);
    DWORD want = (DWORD)(total - from);
    std::vector<char> buf(want + 1);
    DWORD got = 0;
    if (want > 0)
        ReadFile(h, buf.data(), want, &got, NULL);
    CloseHandle(h);
    buf[got] = 0;

    // Dropped into the middle of a line when we skipped the head: discard the
    // partial first line so the view always starts on a record boundary.
    char* start = buf.data();
    if (from > 0)
    {
        char* nl = strchr(start, '\n');
        if (nl != NULL)
            start = nl + 1;
    }
    if (*start == 0)
    {
        SetWindowText(edit, LoadStr(IDS_STATUS_AUDIT_NONE));
        return;
    }

    // Audit lines are UTF-8 (audit.cpp); decode so non-ASCII paths display correctly
    // regardless of the ANSI dialog, then scroll to the newest entry.
    int wlen = MultiByteToWideChar(CP_UTF8, 0, start, -1, NULL, 0);
    if (wlen > 0)
    {
        std::vector<wchar_t> wide(wlen);
        MultiByteToWideChar(CP_UTF8, 0, start, -1, wide.data(), wlen);
        SetWindowTextW(edit, wide.data());
    }
    int len = GetWindowTextLength(edit);
    SendMessage(edit, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessage(edit, EM_SCROLLCARET, 0, 0);
}

void CMcpStatusDialog::Refresh()
{
    bool running = MCPServer.IsRunning() != FALSE;

    SetDlgItemText(HWindow, IDC_MCP_ST_STATE,
                   LoadStr(running ? IDS_STATUS_STATE_RUNNING : IDS_STATUS_STATE_STOPPED));

    if (running)
    {
        char endpoint[64];
        MCPServer.GetEndpoint(endpoint, sizeof(endpoint));
        SetDlgItemText(HWindow, IDC_MCP_ST_ENDPOINT, endpoint);
    }
    else
        SetDlgItemText(HWindow, IDC_MCP_ST_ENDPOINT, "");

    char conn[128];
    _snprintf_s(conn, _TRUNCATE, LoadStr(IDS_STATUS_CONN_FMT), MCPServer.GetAcceptedCount());
    SetDlgItemText(HWindow, IDC_MCP_ST_CONN, conn);

    // Enable only what is actionable in the current state, so disabled buttons never
    // look live (Start when stopped; Stop/token/endpoint actions when running).
    EnableWindow(GetDlgItem(HWindow, IDC_MCP_ST_START), !running);
    EnableWindow(GetDlgItem(HWindow, IDC_MCP_ST_STOP), running);
    EnableWindow(GetDlgItem(HWindow, IDC_MCP_ST_ENDPOINT_COPY), running);
    EnableWindow(GetDlgItem(HWindow, IDC_MCP_ST_TOKEN_COPY), running);
    EnableWindow(GetDlgItem(HWindow, IDC_MCP_ST_TOKEN_REVEAL), running);

    if (running != WasRunning)
    {
        WasRunning = running;
        if (!running)
        {
            // A stop invalidates the token: drop the reveal so a later Start never
            // shows the previous session's masking state as if revealed.
            Revealed = false;
            CheckDlgButton(HWindow, IDC_MCP_ST_TOKEN_REVEAL, BST_UNCHECKED);
        }
        RefreshToken();
    }

    LoadAuditTail();
}

INT_PTR CMcpStatusDialog::DialogProc(UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch (uMsg)
    {
    case WM_INITDIALOG:
    {
        // Let the base run first (focus, help wiring), then register, place, and
        // start the refresh so the window is tracked before it can be closed.
        INT_PTR r = CDialog::DialogProc(uMsg, wParam, lParam);
        StatusWindows.Add(new CWindowQueueItem(HWindow));
        if (HParent != NULL)
            SalamanderGeneral->MultiMonCenterWindow(HWindow, HParent, TRUE);
        if (BAlwaysOnTop) // static always-on-top, matching the checksum pattern
            SetWindowPos(HWindow, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE);
        WasRunning = !MCPServer.IsRunning(); // force the first token application
        Refresh();
        SetTimer(HWindow, MCP_STATUS_TIMER_ID, MCP_STATUS_TIMER_MS, NULL);
        return r;
    }

    case WM_TIMER:
        if (wParam == MCP_STATUS_TIMER_ID)
        {
            Refresh();
            return TRUE;
        }
        break;

    case WM_MCP_STATUS_FOCUS:
        if (IsIconic(HWindow))
            ShowWindow(HWindow, SW_RESTORE);
        SetForegroundWindow(HWindow);
        return TRUE;

    case WM_CLOSE:
        // The system menu / Close box and CWindowQueue::CloseAllWindows both send
        // WM_CLOSE; the base proc does not act on it, so end the modal loop here.
        EndDialog(HWindow, IDCANCEL);
        return TRUE;

    case WM_COMMAND:
    {
        switch (LOWORD(wParam))
        {
        case IDC_MCP_ST_START:
            if (HIWORD(wParam) == BN_CLICKED)
                // Start/Stop run on the main thread (only place SDK work is allowed);
                // PostMenuExtCommand is the documented any-thread hop (C.5.3 #1).
                SalamanderGeneral->PostMenuExtCommand(CMD_START, TRUE);
            return TRUE;
        case IDC_MCP_ST_STOP:
            if (HIWORD(wParam) == BN_CLICKED)
                SalamanderGeneral->PostMenuExtCommand(CMD_STOP, TRUE);
            return TRUE;
        case IDC_MCP_ST_ENDPOINT_COPY:
            if (HIWORD(wParam) == BN_CLICKED && MCPServer.IsRunning())
            {
                char endpoint[64];
                MCPServer.GetEndpoint(endpoint, sizeof(endpoint));
                SalamanderGeneral->CopyTextToClipboard(endpoint, -1, TRUE, HWindow);
            }
            return TRUE;
        case IDC_MCP_ST_TOKEN_COPY:
            if (HIWORD(wParam) == BN_CLICKED && MCPServer.IsRunning())
            {
                // The token is a local secret: copy it, then scrub our stack copy
                // immediately and never log it (C.6.2/C.6.4).
                char tok[MCP_TOKEN_HEX_LEN + 1];
                MCPServer.GetToken(tok, sizeof(tok));
                SalamanderGeneral->CopyTextToClipboard(tok, -1, TRUE, HWindow);
                SecureZeroMemory(tok, sizeof(tok));
            }
            return TRUE;
        case IDC_MCP_ST_TOKEN_REVEAL:
            if (HIWORD(wParam) == BN_CLICKED)
            {
                Revealed = (IsDlgButtonChecked(HWindow, IDC_MCP_ST_TOKEN_REVEAL) == BST_CHECKED);
                RefreshToken();
            }
            return TRUE;
        }
        break; // Close (IDCANCEL) and Help fall through to the base handler
    }

    case WM_DESTROY:
        KillTimer(HWindow, MCP_STATUS_TIMER_ID);
        StatusWindows.Remove(HWindow);
        break; // let the base run its own WM_DESTROY handling
    }
    return CDialog::DialogProc(uMsg, wParam, lParam);
}

// ****************************************************************************
// UI thread + entry points
// ****************************************************************************

class CMcpStatusThread : public CThread
{
public:
    CMcpStatusThread(HWND parent, BOOL alwaysOnTop)
        : CThread("MCP Status Window"), HParent(parent), BAlwaysOnTop(alwaysOnTop) {}

    virtual unsigned Body();

private:
    HWND HParent;
    BOOL BAlwaysOnTop;
};

unsigned CMcpStatusThread::Body()
{
    CALL_STACK_MESSAGE1("CMcpStatusThread::Body()");
    // Own apartment for any shell UI reached from the window and to satisfy C.5.3 #3.
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    {
        CMcpStatusDialog dlg(HParent, BAlwaysOnTop);
        dlg.Execute(); // modal on this thread only; returns when the window closes
    }
    if (SUCCEEDED(co))
        CoUninitialize();
    return 0;
}

void OpenMcpStatusWindow(HWND parent)
{
    // Single instance (C.5.3 #2): focus the open window rather than spawn a second.
    // Only ever called on the main thread, so the Empty() check is race-free.
    if (!StatusWindows.Empty())
    {
        StatusWindows.BroadcastMessage(WM_MCP_STATUS_FOCUS, 0, 0);
        return;
    }
    BOOL alwaysOnTop = FALSE;
    // GetConfigParameter is a main-thread call; read it here and hand the result to
    // the UI thread (which must not touch the SDK beyond PostMenuExtCommand).
    SalamanderGeneral->GetConfigParameter(SALCFG_ALWAYSONTOP, &alwaysOnTop, sizeof(alwaysOnTop), NULL);
    CMcpStatusThread* t = new CMcpStatusThread(parent, alwaysOnTop);
    if (t != NULL && t->Create(StatusUiThreads) == NULL)
        delete t; // Create failed: the thread never started, so we still own the object
}

void CloseAllMcpStatusWindows(BOOL force)
{
    // Broadcast WM_CLOSE and wait for the queue to drain, then make sure the UI
    // threads have exited before the plug-in/WinLib are torn down (C.5.3 #5). No UI
    // is shown here, so this is safe under IsCriticalShutdown().
    StatusWindows.CloseAllWindows(force, 5000, 0);
    StatusUiThreads.KillAll(force, 5000, 2000);
}
