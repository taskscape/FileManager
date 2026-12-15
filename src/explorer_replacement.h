// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

// Folder handlers and their recovery information belong to the interactive Windows user.
bool HasExplorerReplacement();
LSTATUS SetExplorerReplacement(bool enable, bool thisInstallationOnly = false);

enum class ExplorerArgument
{
    None,
    OpenFolder,
    Disable,
    Invalid
};

ExplorerArgument ReadExplorerArgument(std::wstring& folder);
bool OpenWithWindowsExplorer(const std::wstring& target);

// A launch must remain serialized until it has handed off its request or published its main window.
class CExplorerLaunchLock
{
    HANDLE Mutex = NULL;

public:
    CExplorerLaunchLock() = default;
    ~CExplorerLaunchLock() { Release(); }
    CExplorerLaunchLock(const CExplorerLaunchLock&) = delete;
    CExplorerLaunchLock& operator=(const CExplorerLaunchLock&) = delete;
    bool Acquire();
    void Release();
};

// Keep the existing terminated UTF-8 limit for both local startup and WM_COPYDATA.
inline constexpr DWORD ExplorerFolderPayloadCapacity = 2 * MAX_PATH;
bool SendExplorerFolder(HWND window, DWORD pid, const char* path);
bool IsExplorerFolderRequest(const COPYDATASTRUCT* data);
bool QueueExplorerFolder(HWND window, const COPYDATASTRUCT& data);
bool TakeExplorerFolder(std::string& path);
