// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Plugins-menu command handling. T0.2 wires Start / Stop / Status to the
// loopback listener (CMcpServer); Copy Token and Configuration remain "not yet
// implemented" until their later phases (mcp-spec.md Part B, Phase 4).
//
//****************************************************************************

#include "precomp.h"

#include "server/listener.h"

// ****************************************************************************
// MENU SECTION
// ****************************************************************************

BOOL WINAPI
CPluginInterfaceForMenuExt::ExecuteMenuItem(CSalamanderForOperationsAbstract* salamander,
                                            HWND parent, int id, DWORD eventMask)
{
    CALL_STACK_MESSAGE3("CPluginInterfaceForMenuExt::ExecuteMenuItem( , , %d, %X)", id, eventMask);

    // All menu commands run on the main thread; the server serializes internally
    // and offloads the blocking accept loop to a worker (mcp-spec.md C.5.3).
    switch (id)
    {
    case CMD_START:
    {
        if (MCPServer.IsRunning())
        {
            // Single instance (C.5.3): a second Start just reports the live endpoint.
            char endpoint[64];
            MCPServer.GetEndpoint(endpoint, sizeof(endpoint));
            char msg[256];
            _snprintf_s(msg, _TRUNCATE, LoadStr(IDS_SERVER_ALREADY_RUNNING), endpoint);
            SalamanderGeneral->ShowMessageBox(msg, LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
            break;
        }
        char err[256];
        // Snapshot the persisted configuration for this run. Disk operations are
        // confined to the allowlist (empty => fail-closed, C.6.3/C.7); every tool
        // call is written to the rotating audit log (C.6.4).
        CMcpServerStartParams startParams;
        startParams.PortMode = Config.PortMode;
        startParams.Port = Config.Port;
        startParams.Roots = Config.Roots;
        startParams.ReadBeyondRoots = Config.ReadBeyondRoots != 0;
        startParams.DefaultOverwrite = Config.DefaultOverwrite != 0;
        startParams.AuditPath = Config.AuditPath;
        startParams.AuditMaxKB = Config.AuditMaxKB;
        if (MCPServer.Start(startParams, err, sizeof(err)))
        {
            char endpoint[64];
            MCPServer.GetEndpoint(endpoint, sizeof(endpoint));
            // The token is surfaced here and in Status so a client can be configured;
            // it is minted fresh on every Start and never persisted (C.6.2/C.7).
            char token[MCP_TOKEN_HEX_LEN + 1];
            MCPServer.GetToken(token, sizeof(token));
            char msg[512];
            _snprintf_s(msg, _TRUNCATE, LoadStr(IDS_SERVER_STARTED), endpoint, token);
            SalamanderGeneral->ShowMessageBox(msg, LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
        }
        else
        {
            char msg[512];
            _snprintf_s(msg, _TRUNCATE, LoadStr(IDS_SERVER_START_FAILED), err);
            SalamanderGeneral->ShowMessageBox(msg, LoadStr(IDS_PLUGINNAME), MSGBOX_ERROR);
        }
        break;
    }

    case CMD_STOP:
        if (!MCPServer.IsRunning())
            SalamanderGeneral->ShowMessageBox(LoadStr(IDS_SERVER_NOT_RUNNING), LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
        else
        {
            MCPServer.Stop(FALSE);
            SalamanderGeneral->ShowMessageBox(LoadStr(IDS_SERVER_STOPPED), LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
        }
        break;

    case CMD_STATUS:
        if (MCPServer.IsRunning())
        {
            char endpoint[64];
            MCPServer.GetEndpoint(endpoint, sizeof(endpoint));
            char token[MCP_TOKEN_HEX_LEN + 1];
            MCPServer.GetToken(token, sizeof(token));
            char msg[512];
            _snprintf_s(msg, _TRUNCATE, LoadStr(IDS_STATUS_RUNNING), endpoint, token, MCPServer.GetAcceptedCount());
            SalamanderGeneral->ShowMessageBox(msg, LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
        }
        else
            SalamanderGeneral->ShowMessageBox(LoadStr(IDS_STATUS_STOPPED), LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
        break;

    case CMD_COPY_TOKEN:
    {
        if (!MCPServer.IsRunning())
        {
            SalamanderGeneral->ShowMessageBox(LoadStr(IDS_SERVER_NOT_RUNNING), LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
            break;
        }
        // Copy the live session token to the clipboard so the user can paste it into
        // their MCP client. It is a local secret (C.6.2): scrub our stack copy right
        // after and never log it; CopyTextToClipboard shows its own confirmation.
        char token[MCP_TOKEN_HEX_LEN + 1];
        MCPServer.GetToken(token, sizeof(token));
        SalamanderGeneral->CopyTextToClipboard(token, -1, TRUE, parent);
        SecureZeroMemory(token, sizeof(token));
        break;
    }

    case CMD_CONFIG:
        // The Configuration dialog (IDD_MCP_CONFIG) lands in T4.1's dialog increment
        // (mcp-spec.md C.8); until then this command and the Plugins-Manager
        // Configuration entry surface the same honest note.
        SalamanderGeneral->ShowMessageBox(LoadStr(IDS_NOT_IMPLEMENTED), LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
        break;

    default:
        SalamanderGeneral->ShowMessageBox("Unknown command.", LoadStr(IDS_PLUGINNAME), MSGBOX_ERROR);
        break;
    }
    return FALSE; // do not clear the panel selection
}

DWORD WINAPI
CPluginInterfaceForMenuExt::GetMenuItemState(int id, DWORD eventMask)
{
    CALL_STACK_MESSAGE3("CPluginInterfaceForMenuExt::GetMenuItemState(%d, %X)", id, eventMask);
    // The server is global, not panel-bound, so the enabled state depends only on
    // whether the listener is running (mcp-spec.md C.5.2); eventMask is irrelevant.
    (void)eventMask;
    BOOL running = MCPServer.IsRunning();
    switch (id)
    {
    case CMD_START:
        return running ? 0 : MENU_ITEM_STATE_ENABLED; // Start: only when stopped
    case CMD_STOP:
    case CMD_COPY_TOKEN:
        return running ? MENU_ITEM_STATE_ENABLED : 0; // Stop / Copy Token: only when running
    default:
        return MENU_ITEM_STATE_ENABLED; // Status / Configuration: always available
    }
}

BOOL WINAPI
CPluginInterfaceForMenuExt::HelpForMenuItem(HWND parent, int id)
{
    int helpID = 0;
    switch (id)
    {
    case CMD_START:
        helpID = IDH_START;
        break;
    case CMD_STOP:
        helpID = IDH_STOP;
        break;
    case CMD_STATUS:
        helpID = IDH_STATUS;
        break;
    case CMD_COPY_TOKEN:
        helpID = IDH_COPYTOKEN;
        break;
    case CMD_CONFIG:
        helpID = IDH_CONFIG;
        break;
    }
    if (helpID != 0)
        SalamanderGeneral->OpenHtmlHelp(parent, HHCDisplayContext, helpID, FALSE);
    return helpID != 0;
}
