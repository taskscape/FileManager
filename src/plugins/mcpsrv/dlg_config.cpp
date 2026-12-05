// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP Server configuration dialog implementation (see dlg_config.h). Binds the
// persisted CMcpConfig to IDD_MCP_CONFIG (mcp-spec.md C.8 / T4.1): port mode,
// auto-start, the root allowlist, the read-beyond-roots and default-overwrite
// toggles, and the audit path and rotation threshold.
//
//****************************************************************************

#include "precomp.h"

#include <string>
#include <vector>

#include "dlg_config.h"

void OpenMcpConfigDialog(HWND parent)
{
    // Modal; on OK the base CDialog has already run Validate + Transfer, so the
    // global Config now holds the edited values. Salamander persists Config through
    // SaveConfiguration; the settings take effect on the next Start.
    CMcpConfigDialog(parent).Execute();
}

CMcpConfigDialog::CMcpConfigDialog(HWND parent)
    : CDialog(HLanguage, IDD_MCP_CONFIG, IDH_CONFIG, parent)
{
}

void CMcpConfigDialog::Validate(CTransferInfo& ti)
{
    // Only a Fixed port needs a value in range; an Automatic port ignores the field.
    if (IsDlgButtonChecked(HWindow, IDC_MCP_PORT_FIXED) == BST_CHECKED)
    {
        int port = 0;
        ti.EditLine(IDC_MCP_PORT, port); // reads + validates the field is numeric
        if (ti.IsGood() && (port < 1 || port > 65535))
        {
            SalamanderGeneral->SalMessageBox(HWindow, LoadStr(IDS_CFG_PORT_RANGE),
                                             LoadStr(IDS_PLUGINNAME), MB_OK | MB_ICONEXCLAMATION);
            ti.ErrorOn(IDC_MCP_PORT);
        }
    }
    // AuditMaxKB: 0 (no rotation) or any positive KB is valid; ES_NUMBER blocks a
    // negative, and the int binder in Transfer rejects a non-number.
}

void CMcpConfigDialog::Transfer(CTransferInfo& ti)
{
    // Port mode: the two radios share one logical value (0 = ephemeral, 1 = fixed).
    int portMode = Config.PortMode;
    ti.RadioButton(IDC_MCP_PORT_EPHEMERAL, 0, portMode);
    ti.RadioButton(IDC_MCP_PORT_FIXED, 1, portMode);
    Config.PortMode = portMode;

    ti.EditLine(IDC_MCP_PORT, Config.Port);
    ti.CheckBox(IDC_MCP_AUTOSTART, Config.AutoStart);
    ti.CheckBox(IDC_MCP_READBEYOND, Config.ReadBeyondRoots);
    ti.CheckBox(IDC_MCP_DEFAULTOVERWRITE, Config.DefaultOverwrite);
    ti.EditLine(IDC_MCP_AUDITMAXKB, Config.AuditMaxKB);

    // The std::string audit path and the root listbox are not CTransferInfo field
    // types, so move them by hand in the direction this pass requests.
    if (ti.Type == ttDataToWindow)
    {
        SetDlgItemText(HWindow, IDC_MCP_AUDITPATH, Config.AuditPath.c_str());
        PopulateRoots(Config.Roots);
    }
    else
    {
        int len = GetWindowTextLength(GetDlgItem(HWindow, IDC_MCP_AUDITPATH));
        std::vector<char> buf(static_cast<size_t>(len) + 1);
        GetDlgItemText(HWindow, IDC_MCP_AUDITPATH, buf.data(), static_cast<int>(buf.size()));
        Config.AuditPath.assign(buf.data());
        CollectRoots(Config.Roots);
    }
}

void CMcpConfigDialog::UpdateEnableState()
{
    // The fixed-port edit is only meaningful for the Fixed radio; Remove only when a
    // root is selected -- so disabled controls never look actionable.
    BOOL fixed = (IsDlgButtonChecked(HWindow, IDC_MCP_PORT_FIXED) == BST_CHECKED);
    EnableWindow(GetDlgItem(HWindow, IDC_MCP_PORT), fixed);
    BOOL hasSel = (SendMessage(GetDlgItem(HWindow, IDC_MCP_ROOTS), LB_GETCURSEL, 0, 0) != LB_ERR);
    EnableWindow(GetDlgItem(HWindow, IDC_MCP_ROOT_REMOVE), hasSel);
}

void CMcpConfigDialog::PopulateRoots(const std::string& roots)
{
    HWND list = GetDlgItem(HWindow, IDC_MCP_ROOTS);
    SendMessage(list, LB_RESETCONTENT, 0, 0);
    // The stored allowlist is newline/';'-separated (C.7); split on either and drop
    // surrounding whitespace and duplicates so the listbox shows one root per line.
    std::string token;
    auto flush = [&]() {
        size_t b = token.find_first_not_of(" \t");
        size_t e = token.find_last_not_of(" \t");
        if (b != std::string::npos)
        {
            std::string t = token.substr(b, e - b + 1);
            if (!t.empty() &&
                SendMessage(list, LB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)t.c_str()) == LB_ERR)
                SendMessage(list, LB_ADDSTRING, 0, (LPARAM)t.c_str());
        }
        token.clear();
    };
    for (char c : roots)
    {
        if (c == '\n' || c == '\r' || c == ';')
            flush();
        else
            token.push_back(c);
    }
    flush();
}

void CMcpConfigDialog::CollectRoots(std::string& roots)
{
    roots.clear();
    HWND list = GetDlgItem(HWindow, IDC_MCP_ROOTS);
    int count = static_cast<int>(SendMessage(list, LB_GETCOUNT, 0, 0));
    for (int i = 0; i < count; ++i)
    {
        int len = static_cast<int>(SendMessage(list, LB_GETTEXTLEN, i, 0));
        if (len <= 0)
            continue;
        std::vector<char> buf(static_cast<size_t>(len) + 1);
        SendMessage(list, LB_GETTEXT, i, (LPARAM)buf.data());
        buf[len] = 0;
        // Newline-separated on save; ParseRootAllowlist accepts newline or ';'.
        if (!roots.empty())
            roots += "\r\n";
        roots += buf.data();
    }
}

void CMcpConfigDialog::AddRoot()
{
    // GetTargetDirectory needs a buffer of at least MAX_PATH; a heap vector keeps a
    // long resulting path safe and introduces no fixed MAX_PATH array.
    std::vector<char> path(MAX_PATH + 1);
    path[0] = 0;
    if (!SalamanderGeneral->GetTargetDirectory(HWindow, HWindow, LoadStr(IDS_CFG_BROWSE_ROOT_TITLE),
                                               LoadStr(IDS_CFG_BROWSE_ROOT_TEXT), path.data(), FALSE, NULL))
        return;
    // "Validated to existing roots" (C.8): only an existing directory may be added.
    DWORD attrs = GetFileAttributes(path.data());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        std::vector<char> msg(path.size() + 128);
        _snprintf_s(msg.data(), msg.size(), _TRUNCATE, LoadStr(IDS_CFG_ROOT_NOT_DIR), path.data());
        SalamanderGeneral->SalMessageBox(HWindow, msg.data(), LoadStr(IDS_PLUGINNAME),
                                         MB_OK | MB_ICONEXCLAMATION);
        return;
    }
    HWND list = GetDlgItem(HWindow, IDC_MCP_ROOTS);
    if (SendMessage(list, LB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)path.data()) == LB_ERR)
    {
        int idx = static_cast<int>(SendMessage(list, LB_ADDSTRING, 0, (LPARAM)path.data()));
        if (idx >= 0)
            SendMessage(list, LB_SETCURSEL, idx, 0);
    }
    UpdateEnableState();
}

void CMcpConfigDialog::RemoveSelectedRoot()
{
    HWND list = GetDlgItem(HWindow, IDC_MCP_ROOTS);
    int sel = static_cast<int>(SendMessage(list, LB_GETCURSEL, 0, 0));
    if (sel != LB_ERR)
    {
        SendMessage(list, LB_DELETESTRING, sel, 0);
        int count = static_cast<int>(SendMessage(list, LB_GETCOUNT, 0, 0));
        if (count > 0)
            SendMessage(list, LB_SETCURSEL, (sel < count ? sel : count - 1), 0);
    }
    UpdateEnableState();
}

void CMcpConfigDialog::BrowseAuditPath()
{
    std::vector<char> file(MAX_PATH + 1);
    file[0] = 0;
    // Seed the dialog with the current path so it opens near it.
    int cur = GetWindowTextLength(GetDlgItem(HWindow, IDC_MCP_AUDITPATH));
    if (cur > 0)
    {
        if (static_cast<size_t>(cur) + 1 > file.size())
            file.resize(static_cast<size_t>(cur) + 1);
        GetDlgItemText(HWindow, IDC_MCP_AUDITPATH, file.data(), static_cast<int>(file.size()));
    }
    // Double-NUL-terminated filter (literal sizes, not MAX_PATH).
    static const char filter[] = "Log files (*.log)\0*.log\0All Files (*.*)\0*.*\0";
    OPENFILENAME ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = HWindow;
    ofn.lpstrFilter = filter;
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file.data();
    ofn.nMaxFile = static_cast<DWORD>(file.size());
    ofn.lpstrTitle = LoadStr(IDS_CFG_AUDIT_TITLE);
    ofn.lpstrDefExt = "log";
    // The log need not exist yet, so do not require it; still confirm an overwrite.
    ofn.Flags = OFN_HIDEREADONLY | OFN_NOTESTFILECREATE | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (SalamanderGeneral->SafeGetSaveFileName(&ofn))
        SetDlgItemText(HWindow, IDC_MCP_AUDITPATH, file.data());
}

INT_PTR CMcpConfigDialog::DialogProc(UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch (uMsg)
    {
    case WM_INITDIALOG:
    {
        // Center on the parent, then let the base populate the controls (it runs
        // TransferData(ttDataToWindow)); only then is the enable state meaningful.
        if (Parent != NULL)
            SalamanderGeneral->MultiMonCenterWindow(HWindow, Parent, TRUE);
        INT_PTR r = CDialog::DialogProc(uMsg, wParam, lParam);
        UpdateEnableState();
        return r;
    }

    case WM_COMMAND:
    {
        switch (LOWORD(wParam))
        {
        case IDC_MCP_PORT_EPHEMERAL:
        case IDC_MCP_PORT_FIXED:
            if (HIWORD(wParam) == BN_CLICKED)
            {
                UpdateEnableState();
                if (LOWORD(wParam) == IDC_MCP_PORT_FIXED)
                    SetFocus(GetDlgItem(HWindow, IDC_MCP_PORT));
            }
            return TRUE;
        case IDC_MCP_ROOTS:
            if (HIWORD(wParam) == LBN_SELCHANGE)
                UpdateEnableState();
            return TRUE;
        case IDC_MCP_ROOT_ADD:
            if (HIWORD(wParam) == BN_CLICKED)
                AddRoot();
            return TRUE;
        case IDC_MCP_ROOT_REMOVE:
            if (HIWORD(wParam) == BN_CLICKED)
                RemoveSelectedRoot();
            return TRUE;
        case IDC_MCP_AUDITBROWSE:
            if (HIWORD(wParam) == BN_CLICKED)
                BrowseAuditPath();
            return TRUE;
        }
        break; // OK / Cancel / Help fall through to the base handler
    }
    }
    return CDialog::DialogProc(uMsg, wParam, lParam);
}
