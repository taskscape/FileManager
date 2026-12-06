// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
//****************************************************************************

#pragma once

#include <string> // CMcpConfig::Roots (the confinement allowlist is text, C.7)

// Global data
extern HINSTANCE DLLInstance; // Handle to SPL - language-independent resources
extern HINSTANCE HLanguage;   // Handle to SLG - language-dependent resources

// Salamander general interface - available from Salamander launch until the plugin shuts down
extern CSalamanderGeneralAbstract* SalamanderGeneral;

char* LoadStr(int resID);

// Plugin menu commands. IDs are frozen (mcp-spec.md C.5.2) so help mapping,
// translations, and UI tests can refer to them across versions.
#define CMD_START 1
#define CMD_STOP 2
#define CMD_STATUS 3
#define CMD_COPY_TOKEN 4
#define CMD_CONFIG 5

// Persisted configuration (mcp-spec.md C.7). The confinement allowlist and its
// read-beyond flag are persisted and consumed now (they are what the wired MCP
// endpoint confines disk operations against); the full option set and the editing
// dialog are still T4.1. Keep the std::string member last so the int members stay
// aggregate-initializable.
struct CMcpConfig
{
    int Version;         // config schema version (CURRENT_CONFIG_VERSION)
    int AutoStart;       // start the loopback server on plugin load (0 = no)
    int PortMode;        // 0 = ephemeral, 1 = fixed Port
    int Port;            // fixed port when PortMode == 1
    int ReadBeyondRoots; // 1 = reads may escape the roots; writes are always confined (C.6.3)
    int DefaultOverwrite; // default for an omitted fs_copy/fs_move overwrite flag (C.7; 0 = never)
    int AuditMaxKB;      // audit-log rotation threshold in KiB (C.7 AuditMaxKB; 0 = no rotation)
    std::string Roots;   // newline/';'-separated disk roots (C.7 AllowRoots); empty = fail-closed
    std::string AuditPath; // audit-log file (C.7 AuditPath); empty = a writable default is used
};

extern CMcpConfig Config;

//
// ****************************************************************************
// CPluginInterface
//

// MCP Server commands shown in Salamander's Plugins menu.
class CPluginInterfaceForMenuExt : public CPluginInterfaceForMenuExtAbstract
{
public:
    // Live enable/disable for the server commands (mcp-spec.md C.5.2): Start is
    // enabled only when stopped, Stop and Copy Token only when running. Items that
    // are always available (Status, Configuration) register with callGetState FALSE
    // and never reach here. Defined in menu.cpp.
    virtual DWORD WINAPI GetMenuItemState(int id, DWORD eventMask);
    virtual BOOL WINAPI ExecuteMenuItem(CSalamanderForOperationsAbstract* salamander, HWND parent,
                                        int id, DWORD eventMask);
    virtual BOOL WINAPI HelpForMenuItem(HWND parent, int id);
    virtual void WINAPI BuildMenu(HWND parent, CSalamanderBuildMenuAbstract* salamander) {}
};

// Plugin entry point that registers MCP Server with Salamander.
class CPluginInterface : public CPluginInterfaceAbstract
{
public:
    virtual void WINAPI About(HWND parent);

    // T0.2: stops the loopback listener and joins its worker before unload
    // (mcp-spec.md C.5.3 #5). T4.6 extends this to abort long-running operations
    // and close the status/config windows once those exist.
    virtual BOOL WINAPI Release(HWND parent, BOOL force);

    virtual void WINAPI LoadConfiguration(HWND parent, HKEY regKey, CSalamanderRegistryAbstract* registry);
    virtual void WINAPI SaveConfiguration(HWND parent, HKEY regKey, CSalamanderRegistryAbstract* registry);
    virtual void WINAPI Configuration(HWND parent);

    virtual void WINAPI Connect(HWND parent, CSalamanderConnectAbstract* salamander);

    virtual void WINAPI ReleasePluginDataInterface(CPluginDataInterfaceAbstract* pluginData) {}

    virtual CPluginInterfaceForArchiverAbstract* WINAPI GetInterfaceForArchiver() { return NULL; }
    virtual CPluginInterfaceForViewerAbstract* WINAPI GetInterfaceForViewer() { return NULL; }
    virtual CPluginInterfaceForMenuExtAbstract* WINAPI GetInterfaceForMenuExt();
    virtual CPluginInterfaceForFSAbstract* WINAPI GetInterfaceForFS() { return NULL; }
    virtual CPluginInterfaceForThumbLoaderAbstract* WINAPI GetInterfaceForThumbLoader() { return NULL; }

    virtual void WINAPI Event(int event, DWORD param) {}
    virtual void WINAPI ClearHistory(HWND parent) {}
    virtual void WINAPI AcceptChangeOnPathNotification(const char* path, BOOL includingSubdirs) {}

    virtual void WINAPI PasswordManagerEvent(HWND parent, int event) {}
};

// Plugin interface provided to Salamander
extern CPluginInterface PluginInterface;

// Opens the About window
void OnAbout(HWND hParent);
