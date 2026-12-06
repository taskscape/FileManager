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
#include "dlg_config.h" // the Configuration dialog (IDD_MCP_CONFIG, T4.1)
#include "dlg_status.h" // the status window (IDD_MCP_STATUS, T4.5) torn down on unload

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
    1,    // Version (see CURRENT_CONFIG_VERSION)
    0,    // AutoStart: off by default (mcp-spec.md D-06: the server is opt-in)
    0,    // PortMode: ephemeral
    0,    // Port
    0,    // ReadBeyondRoots: off by default (reads confined to the roots too, C.6.3)
    0,    // DefaultOverwrite: off by default (C.7: an omitted overwrite flag never overwrites)
    4096, // AuditMaxKB: C.7 default rotation threshold
          // Roots / AuditPath: empty std::string (deny-all; a default audit path is used)
};

// Config schema version; bump when the stored layout changes so LoadConfiguration can migrate.
#define CURRENT_CONFIG_VERSION 1

// Registry value names match the C.7 configuration table verbatim so the on-disk
// layout is the documented one (AllowRoots, AuditPath, AuditMaxKB).
static const char* CONFIG_VERSION = "Version";
static const char* CONFIG_AUTOSTART = "Auto Start";
static const char* CONFIG_PORTMODE = "Port Mode";
static const char* CONFIG_PORT = "Port";
static const char* CONFIG_READBEYOND = "ReadBeyondRoots";
static const char* CONFIG_DEFAULTOVERWRITE = "DefaultOverwrite";
static const char* CONFIG_ROOTS = "AllowRoots";
static const char* CONFIG_AUDITPATH = "AuditPath";
static const char* CONFIG_AUDITMAXKB = "AuditMaxKB";

// Upper bounds on the persisted variable-length strings so a corrupt or hostile
// registry value cannot make LoadConfiguration over-allocate (these are a short
// root list and a file path, not documents).
static const DWORD MCP_MAX_ROOTS_BYTES = 64u * 1024u;
static const DWORD MCP_MAX_AUDITPATH_BYTES = 8u * 1024u;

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

// WinLib routes a dialog's F1/Help button here; forward to the plug-in's .chm so
// the Configuration dialog's Help button (IDH_CONFIG) opens context help.
void WINAPI HTMLHelpCallback(HWND hWindow, UINT helpID)
{
    SalamanderGeneral->OpenHtmlHelp(hWindow, HHCDisplayContext, helpID, FALSE);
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

    // Initialize WinLib before any CDialog is constructed (the Configuration dialog
    // is a WinLib CDialog, T4.1); SetupWinLibHelp wires dialog Help to our .chm.
    if (!InitializeWinLib(PluginNameShort /* do not translate! */, DLLInstance))
        return NULL;
    SetupWinLibHelp(HTMLHelpCallback);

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
    // A voluntary unload (force==FALSE) defers to an in-flight operation rather than
    // cutting it off (mcp-spec.md C.5.3 #5 / T4.6): inform the user and refuse by
    // returning FALSE, so Salamander retries or forces later. No UI may be shown
    // under a critical shutdown -- but a critical shutdown always forces, so this
    // branch is not reached then; the guard is belt-and-braces. A forced unload
    // falls through and tears everything down unconditionally.
    if (!force && MCPServer.IsOperationInProgress())
    {
        if (!SalamanderGeneral->IsCriticalShutdown())
            SalamanderGeneral->SalMessageBox(parent, LoadStr(IDS_UNLOAD_BUSY),
                                             LoadStr(IDS_PLUGINNAME), MB_OK | MB_ICONINFORMATION);
        return FALSE;
    }
    // Close the status window and join its UI thread first, so no UI thread touches
    // the listener (or WinLib) during/after teardown (C.5.3 #5 / T4.5). Then stop the
    // listener, cooperatively joining its accept worker (CThreadQueue::KillThread =
    // RequestStop + bounded WaitForSafeJoin, never TerminateThread) so no socket or
    // thread outlives the plug-in. Neither call shows UI, so both are safe under
    // IsCriticalShutdown().
    CloseAllMcpStatusWindows(force);
    MCPServer.Stop(force);
    // Release WinLib on the unload path (paired with InitializeWinLib in the entry);
    // safe only because every path that reaches here unloads (the busy refusal above
    // returned first), so WinLib is never torn down while a dialog is still up.
    ReleaseWinLib(DLLInstance);
    return TRUE;
}

// Loads a bounded REG_SZ value into 'out' (left unchanged when absent, oversized,
// or unreadable). Sizing the buffer from GetSize stops a hostile registry value
// from forcing a large allocation; the explicit terminator defends against a
// stored value that is not NUL-terminated.
static void LoadRegString(CSalamanderRegistryAbstract* registry, HKEY regKey, const char* name,
                          DWORD maxBytes, std::string& out)
{
    DWORD size = 0;
    if (registry->GetSize(regKey, name, REG_SZ, size) && size > 0 && size <= maxBytes)
    {
        std::vector<char> buf(size);
        if (registry->GetValue(regKey, name, REG_SZ, buf.data(), size))
        {
            buf[size - 1] = 0;
            out.assign(buf.data());
        }
    }
}

// Isolated-test-only allowlist seam. Driving the native folder-picker in the
// Configuration dialog from a .NET UI test is unreliable after a mid-test
// RestartFileManager (the common item dialog's path edit silently no-ops), which
// would make the confined disk<->FTP transfer tests flaky in the main gate. So --
// exactly like SeedTestFtpBookmarkIfRequested in the FTP plug-in -- an isolated
// test profile injects the allowed root(s) here via an environment variable. It
// is inert in production: it does nothing unless FILEMANAGER_UI_ISOLATED == "1",
// it only ever ADDS roots (it never clears confinement or touches
// ReadBeyondRoots), and it is idempotent so a repeated LoadConfiguration cannot
// duplicate a root. The value is one or more roots separated by ';' or newlines,
// the exact format ParseRootAllowlist already accepts.
static void SeedTestMcpRootsIfRequested()
{
    static bool alreadySeeded = false;
    if (alreadySeeded)
        return;

    char isolated[8];
    if (GetEnvironmentVariableA("FILEMANAGER_UI_ISOLATED", isolated, _countof(isolated)) == 0 ||
        strcmp(isolated, "1") != 0)
        return;

    char roots[4096];
    DWORD len = GetEnvironmentVariableA("FILEMANAGER_UI_MCP_ROOTS", roots, _countof(roots));
    if (len == 0 || len >= _countof(roots))
        return; // unset, or too long to be a plausible test root list -> leave the allowlist untouched

    if (!Config.Roots.empty() && Config.Roots.back() != ';' && Config.Roots.back() != '\n')
        Config.Roots.push_back(';');
    Config.Roots.append(roots);
    alreadySeeded = true;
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
        if (registry->GetValue(regKey, CONFIG_DEFAULTOVERWRITE, REG_DWORD, &v, sizeof(DWORD)))
            Config.DefaultOverwrite = (v != 0) ? 1 : 0;
        if (registry->GetValue(regKey, CONFIG_AUDITMAXKB, REG_DWORD, &v, sizeof(DWORD)))
        {
            // Clamp to a sane ceiling (1 GiB in KiB); 0 keeps the "no rotation" option.
            Config.AuditMaxKB = (v <= 1024u * 1024u) ? (int)v : 4096;
        }
        // The allowlist and audit path are variable-length text; size each from its
        // stored value and cap it so a malformed registry value cannot over-allocate.
        LoadRegString(registry, regKey, CONFIG_ROOTS, MCP_MAX_ROOTS_BYTES, Config.Roots);
        LoadRegString(registry, regKey, CONFIG_AUDITPATH, MCP_MAX_AUDITPATH_BYTES, Config.AuditPath);
    }

    // Test-only: let an isolated UI profile add allowed roots deterministically
    // (inert in production; runs whether or not stored config exists).
    SeedTestMcpRootsIfRequested();

    // Auto-start (C.7 AutoStart): start the server through the normal menu path once
    // Salamander is idle (fully loaded, no modal open), rather than binding a socket
    // mid-load. PostMenuExtCommand(.., waitForSalIdle=TRUE) marshals CMD_START onto
    // the main thread at that point (mcp-spec.md C.5.2/C.5.3). A fresh install has
    // no stored config (regKey == NULL) so AutoStart stays its safe default of 0.
    if (Config.AutoStart)
        SalamanderGeneral->PostMenuExtCommand(CMD_START, TRUE);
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
    v = Config.DefaultOverwrite;
    registry->SetValue(regKey, CONFIG_DEFAULTOVERWRITE, REG_DWORD, &v, sizeof(DWORD));
    v = Config.AuditMaxKB;
    registry->SetValue(regKey, CONFIG_AUDITMAXKB, REG_DWORD, &v, sizeof(DWORD));
    // Persist the variable-length strings with their terminator so GetSize/GetValue round-trips.
    registry->SetValue(regKey, CONFIG_ROOTS, REG_SZ, Config.Roots.c_str(),
                       (DWORD)(Config.Roots.size() + 1));
    registry->SetValue(regKey, CONFIG_AUDITPATH, REG_SZ, Config.AuditPath.c_str(),
                       (DWORD)(Config.AuditPath.size() + 1));
}

void WINAPI
CPluginInterface::Configuration(HWND parent)
{
    // The options dialog (port mode, allowlist, guards, audit) edits the in-memory
    // Config; Salamander persists it through SaveConfiguration (T4.1 / mcp-spec.md C.8).
    OpenMcpConfigDialog(parent);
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

    // The server is global, not path-bound, so panel state never gates these items
    // (state_or/state_and stay MENU_EVENT_TRUE). Start/Stop/Copy-Token pass
    // callGetState=TRUE so Salamander queries GetMenuItemState for live enablement
    // (Start when stopped; Stop and Copy Token when running). Status and
    // Configuration are always available, so they skip the callback (mcp-spec.md
    // C.5.2).
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_START), 0, CMD_START, TRUE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_STOP), 0, CMD_STOP, TRUE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_STATUS), 0, CMD_STATUS, FALSE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
    salamander->AddMenuItem(-1, NULL, 0, 0, FALSE, 0, 0, MENU_SKILLLEVEL_ALL); // separator
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_COPYTOKEN), 0, CMD_COPY_TOKEN, TRUE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
    salamander->AddMenuItem(-1, LoadStr(IDS_MENU_CONFIG), 0, CMD_CONFIG, FALSE,
                            MENU_EVENT_TRUE, MENU_EVENT_TRUE, MENU_SKILLLEVEL_ALL);
}

CPluginInterfaceForMenuExtAbstract* WINAPI
CPluginInterface::GetInterfaceForMenuExt()
{
    return &InterfaceForMenuExt;
}
