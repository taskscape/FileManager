// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP Server plugin entry point and host registration. T0.1 scaffold:
// loads, registers its Plugins menu commands and configuration hooks, and
// unloads cleanly. The loopback MCP server, tool dispatch, and FTP bridge
// are added by later phases (see mcp-spec.md Part B).
//
//****************************************************************************

#include "precomp.h"

#include <vector> // sized buffer for the variable-length allowlist registry value

#include "server/listener.h"

// Plugin interface object whose methods are called by Salamander
CPluginInterface PluginInterface;
// Additional interfaces exposed by CPluginInterface
CPluginInterfaceForMenuExt InterfaceForMenuExt;

// Global data
const char* PluginNameEN = "MCPServer";    // Non-translated plugin name (mcp-spec.md C.5.1), used before the language module loads and for debugging
const char* PluginNameShort = "MCPServer"; // Plugin name passed to SetBasicPluginData

HINSTANCE DLLInstance = NULL; // Handle to SPL - language-independent resources
HINSTANCE HLanguage = NULL;   // Handle to SLG - language-dependent resources

// Salamander general interface - available from Salamander launch until the plugin shuts down
CSalamanderGeneralAbstract* SalamanderGeneral = NULL;

// Variable required by "dbg.h"
CSalamanderDebugAbstract* SalamanderDebug = NULL;

// Variable required by "spl_com.h"
int SalamanderVersion = 0;

// Persisted configuration with safe defaults (ephemeral port, server off, and an
// empty allowlist: disk operations are fail-closed until the user names a root).
CMcpConfig Config = {
    1, // Version (see CURRENT_CONFIG_VERSION)
    0, // AutoStart: off by default (mcp-spec.md D-06: the server is opt-in)
    0, // PortMode: ephemeral
    0, // Port
    0, // ReadBeyondRoots: off by default (reads confined to the roots too, C.6.3)
       // Roots: empty std::string (deny-all until configured)
};

// Config schema version; bump when the stored layout changes so LoadConfiguration can migrate.
#define CURRENT_CONFIG_VERSION 1

static const char* CONFIG_VERSION = "Version";
static const char* CONFIG_AUTOSTART = "Auto Start";
static const char* CONFIG_PORTMODE = "Port Mode";
static const char* CONFIG_PORT = "Port";
static const char* CONFIG_READBEYOND = "Read Beyond Roots";
static const char* CONFIG_ROOTS = "Roots";

// An upper bound on the persisted allowlist text so a corrupt or hostile registry
// value cannot make LoadConfiguration over-allocate (the allowlist is a short list
// of disk roots, not a document).
static const DWORD MCP_MAX_ROOTS_BYTES = 64u * 1024u;

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
    if (fdwReason == DLL_PROCESS_ATTACH)
    {
        DLLInstance = hinstDLL;

        INITCOMMONCONTROLSEX initCtrls;
        initCtrls.dwSize = sizeof(INITCOMMONCONTROLSEX);
        initCtrls.dwICC = ICC_BAR_CLASSES;
        if (!InitCommonControlsEx(&initCtrls))
        {
            MessageBox(NULL, "InitCommonControlsEx failed!", "Error", MB_OK | MB_ICONERROR);
            return FALSE; // DLL won't start
        }
    }

    return TRUE; // DLL can be loaded
}

// ****************************************************************************

char* LoadStr(int resID)
{
    return SalamanderGeneral->LoadStr(HLanguage, resID);
}

void OnAbout(HWND hParent)
{
    char buf[1000];
    _snprintf_s(buf, _TRUNCATE,
                "%s " VERSINFO_VERSION "\n\n" VERSINFO_COPYRIGHT "\n\n"
                "%s",
                LoadStr(IDS_PLUGINNAME),
                LoadStr(IDS_PLUGIN_DESCRIPTION));
    SalamanderGeneral->SalMessageBox(hParent, buf, LoadStr(IDS_ABOUT), MB_OK | MB_ICONINFORMATION);
}

//
// ****************************************************************************
// SalamanderPluginGetReqVer
//

int WINAPI SalamanderPluginGetReqVer()
{
    return LAST_VERSION_OF_SALAMANDER;
}

//
// ****************************************************************************
// SalamanderPluginEntry
//

CPluginInterfaceAbstract* WINAPI SalamanderPluginEntry(CSalamanderPluginEntryAbstract* salamander)
{
    // Set SalamanderDebug for "dbg.h"
    SalamanderDebug = salamander->GetSalamanderDebug();
    // Set SalamanderVersion for "spl_com.h"
    SalamanderVersion = salamander->GetVersion();
    HANDLES_CAN_USE_TRACE();
    CALL_STACK_MESSAGE1("SalamanderPluginEntry()");

    // Verify Salamander is at the minimum supported version before continuing
    if (SalamanderVersion < LAST_VERSION_OF_SALAMANDER)
    { // Reject older versions
        MessageBox(salamander->GetParentWindow(),
                   REQUIRE_LAST_VERSION_OF_SALAMANDER,
                   PluginNameEN, MB_OK | MB_ICONERROR);
        return NULL;
    }

    // Load the language module (.slg)
    HLanguage = salamander->LoadLanguageModule(salamander->GetParentWindow(), PluginNameEN);
    if (HLanguage == NULL)
        return NULL;

    // Acquire Salamander's general interface
    SalamanderGeneral = salamander->GetSalamanderGeneral();

    // Register the name of the help file
    SalamanderGeneral->SetHelpFileName("mcpsrv.chm");

    // Declare configuration + load/save so the Plugins Manager offers Configuration
    // and Salamander persists our registry subkey (mcp-spec.md C.5.1).
    salamander->SetBasicPluginData(LoadStr(IDS_PLUGINNAME),
                                   FUNCTION_CONFIGURATION | FUNCTION_LOADSAVECONFIGURATION,
                                   VERSINFO_VERSION_NO_PLATFORM, VERSINFO_COPYRIGHT,
                                   LoadStr(IDS_PLUGIN_DESCRIPTION), PluginNameShort,
                                   NULL, NULL);

    // Register the plugin home page URL
    salamander->SetPluginHomePageURL(LoadStr(IDS_PLUGIN_HOME));

    return &PluginInterface;
}

//
// ****************************************************************************
// CPluginInterface
//

void WINAPI
CPluginInterface::About(HWND parent)
{
    OnAbout(parent);
}

BOOL WINAPI
CPluginInterface::Release(HWND parent, BOOL force)
{
    CALL_STACK_MESSAGE2("CPluginInterface::Release(, %d)", force);
    // Stop the loopback listener and cooperatively join its accept worker so no
    // socket or thread outlives the plug-in (mcp-spec.md C.5.3 #5). Stop() shows
    // no UI, which also satisfies the no-UI-under-IsCriticalShutdown requirement.
    // The skeleton has no long-running operations yet, so unload never has to be
    // refused; T4.6 adds operation abort and the force==FALSE "busy" path.
    MCPServer.Stop(force);
    return TRUE;
}

void WINAPI
CPluginInterface::LoadConfiguration(HWND parent, HKEY regKey, CSalamanderRegistryAbstract* registry)
{
    CALL_STACK_MESSAGE1("CPluginInterface::LoadConfiguration(, ,)");
    if (regKey != NULL)
    {
        DWORD v;
        if (registry->GetValue(regKey, CONFIG_AUTOSTART, REG_DWORD, &v, sizeof(DWORD)))
            Config.AutoStart = (v != 0) ? 1 : 0;
        if (registry->GetValue(regKey, CONFIG_PORTMODE, REG_DWORD, &v, sizeof(DWORD)))
            Config.PortMode = (v != 0) ? 1 : 0;
        if (registry->GetValue(regKey, CONFIG_PORT, REG_DWORD, &v, sizeof(DWORD)))
        {
            // Clamp to a valid TCP port; 0 means "let the OS choose" under ephemeral mode.
            Config.Port = (v <= 65535) ? (int)v : 0;
        }
        if (registry->GetValue(regKey, CONFIG_READBEYOND, REG_DWORD, &v, sizeof(DWORD)))
            Config.ReadBeyondRoots = (v != 0) ? 1 : 0;
        // The allowlist is variable-length text: size it from the stored value and
        // cap it, so a malformed registry value cannot drive a large allocation.
        DWORD rootsSize = 0;
        if (registry->GetSize(regKey, CONFIG_ROOTS, REG_SZ, rootsSize) &&
            rootsSize > 0 && rootsSize <= MCP_MAX_ROOTS_BYTES)
        {
            std::vector<char> buf(rootsSize);
            if (registry->GetValue(regKey, CONFIG_ROOTS, REG_SZ, buf.data(), rootsSize))
            {
                buf[rootsSize - 1] = 0; // defend against a non-terminated stored value
                Config.Roots.assign(buf.data());
            }
        }
    }
}

void WINAPI
CPluginInterface::SaveConfiguration(HWND parent, HKEY regKey, CSalamanderRegistryAbstract* registry)
{
    CALL_STACK_MESSAGE1("CPluginInterface::SaveConfiguration(, ,)");
    DWORD v = CURRENT_CONFIG_VERSION;
    registry->SetValue(regKey, CONFIG_VERSION, REG_DWORD, &v, sizeof(DWORD));
    v = Config.AutoStart;
    registry->SetValue(regKey, CONFIG_AUTOSTART, REG_DWORD, &v, sizeof(DWORD));
    v = Config.PortMode;
    registry->SetValue(regKey, CONFIG_PORTMODE, REG_DWORD, &v, sizeof(DWORD));
    v = Config.Port;
    registry->SetValue(regKey, CONFIG_PORT, REG_DWORD, &v, sizeof(DWORD));
    v = Config.ReadBeyondRoots;
    registry->SetValue(regKey, CONFIG_READBEYOND, REG_DWORD, &v, sizeof(DWORD));
    // Persist the allowlist text with its terminator so GetSize/GetValue round-trips.
    registry->SetValue(regKey, CONFIG_ROOTS, REG_SZ, Config.Roots.c_str(),
                       (DWORD)(Config.Roots.size() + 1));
}

void WINAPI
CPluginInterface::Configuration(HWND parent)
{
    // T0.1 placeholder: the real options dialog (port, allowlist, guards, audit)
    // is implemented by T4.1 / mcp-spec.md C.8. Surfacing a note keeps the
    // FUNCTION_CONFIGURATION contract honest without shipping a stub dialog.
    SalamanderGeneral->SalMessageBox(parent, LoadStr(IDS_NOT_IMPLEMENTED),
                                     LoadStr(IDS_PLUGINNAME), MB_OK | MB_ICONINFORMATION);
}

void WINAPI
CPluginInterface::Connect(HWND parent, CSalamanderConnectAbstract* salamander)
{
    CALL_STACK_MESSAGE1("CPluginInterface::Connect(,)");

    /* used by the export_mnu.py script, which generates salmenu.mnu for Translator
   keep it in sync with the salamander->AddMenuItem() calls below...
MENU_TEMPLATE_ITEM PluginMenu[] =
{
        {MNTT_PB, 0
        {MNTT_IT, IDS_MENU_START
        {MNTT_IT, IDS_MENU_STOP
        {MNTT_IT, IDS_MENU_STATUS
        {MNTT_SP, 0
        {MNTT_IT, IDS_MENU_COPYTOKEN
        {MNTT_IT, IDS_MENU_CONFIG
        {MNTT_PE, 0
};
*/

    // All commands stay enabled regardless of panel state (the server is global, not
    // path-bound). callGetState is FALSE until T4 wires live start/stop state.
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_START), 0, CMD_START, FALSE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_STOP), 0, CMD_STOP, FALSE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_STATUS), 0, CMD_STATUS, FALSE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
    salamander->AddMenuItem(-1, NULL, 0, 0, FALSE, 0, 0, MENU_SKILLLEVEL_ALL); // separator
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_COPYTOKEN), 0, CMD_COPY_TOKEN, FALSE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_CONFIG), 0, CMD_CONFIG, FALSE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
}

CPluginInterfaceForMenuExtAbstract* WINAPI
CPluginInterface::GetInterfaceForMenuExt()
{
    return &InterfaceForMenuExt;
}
