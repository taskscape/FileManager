// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP Server configuration dialog (IDD_MCP_CONFIG, mcp-spec.md C.8 / T4.1): a
// modal WinLib CDialog over the persisted CMcpConfig. Simple fields bind through
// CTransferInfo; the std::string audit path and the root-allowlist listbox are
// moved by hand per transfer direction. Edits update the in-memory Config, which
// Salamander persists through SaveConfiguration; they take effect on the next
// Start (a running server keeps the settings it was started with). Host-only, so
// it uses the plug-in PCH (CDialog comes from WinLib).
//
//****************************************************************************

#pragma once

// Opens the modal configuration dialog centered on 'parent' and, on OK, writes the
// edited values back into the global Config. Shared by the Plugins-Manager
// Configuration entry and the Configuration... menu command.
void OpenMcpConfigDialog(HWND parent);

class CMcpConfigDialog : public CDialog
{
public:
    explicit CMcpConfigDialog(HWND parent);

    virtual void Validate(CTransferInfo& ti);
    virtual void Transfer(CTransferInfo& ti);

protected:
    virtual INT_PTR DialogProc(UINT uMsg, WPARAM wParam, LPARAM lParam);

private:
    // Enable the fixed-port edit only for the Fixed radio, and Remove only when a
    // root is selected, so the dialog state always matches what is actionable.
    void UpdateEnableState();
    void AddRoot();              // browse for a folder, validate it exists, append it
    void RemoveSelectedRoot();
    void BrowseAuditPath();
    void PopulateRoots(const std::string& roots); // split the config string into the listbox
    void CollectRoots(std::string& roots);        // join the listbox back into a config string
};
