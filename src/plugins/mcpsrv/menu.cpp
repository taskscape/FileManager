// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Plugins-menu command handling. T0.1 scaffold: the commands are registered
// and routed, but each reports "not yet implemented" until the server,
// status window, and configuration dialog land (mcp-spec.md Part B, Phase 4).
//
//****************************************************************************

#include "precomp.h"

// ****************************************************************************
// MENU SECTION
// ****************************************************************************

BOOL WINAPI
CPluginInterfaceForMenuExt::ExecuteMenuItem(CSalamanderForOperationsAbstract* salamander,
                                            HWND parent, int id, DWORD eventMask)
{
    CALL_STACK_MESSAGE3("CPluginInterfaceForMenuExt::ExecuteMenuItem( , , %d, %X)", id, eventMask);

    switch (id)
    {
    case CMD_START:
    case CMD_STOP:
    case CMD_STATUS:
    case CMD_COPY_TOKEN:
    case CMD_CONFIG:
        // Placeholder until the corresponding feature is implemented; keeps the
        // menu wiring verifiable now without pretending the server exists.
        SalamanderGeneral->ShowMessageBox(LoadStr(IDS_NOT_IMPLEMENTED), LoadStr(IDS_PLUGINNAME), MSGBOX_INFO);
        break;

    default:
        SalamanderGeneral->ShowMessageBox("Unknown command.", LoadStr(IDS_PLUGINNAME), MSGBOX_ERROR);
        break;
    }
    return FALSE; // do not clear the panel selection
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
