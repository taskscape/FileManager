// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

#include "precomp.h"
#include "explorer_replacement.h"
#include <deque>
#include <utility>

namespace
{
constexpr wchar_t BackupRoot[] = L"Software\\Taskscape\\FileManager\\ExplorerReplacement";
constexpr wchar_t CommandName[] = L"Command";
constexpr wchar_t DelegateName[] = L"DelegateExecute";
constexpr wchar_t OpenArgument[] = L"--open-folder";
constexpr wchar_t DisableArgument[] = L"--disable-explorer-replacement";
constexpr ULONG_PTR FolderRequestId = 0x464D4F46; // File Manager open-folder message discriminator.
constexpr DWORD LaunchTimeout = 30000;
constexpr const wchar_t* Verbs[] = {L"open", L"explore"};

struct CRegistryValue
{
    DWORD Type = REG_NONE;
    std::wstring Data;
    bool operator==(const CRegistryValue& other) const { return Type == other.Type && Data == other.Data; }
};

bool IsMissing(LSTATUS status)
{
    return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}

LSTATUS ReadValue(const std::wstring& key, const wchar_t* name, CRegistryValue& value)
{
    value = {};
    DWORD bytes = 0;
    constexpr DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;
    LSTATUS result = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, flags, &value.Type, NULL, &bytes);
    if (IsMissing(result))
    {
        value.Type = REG_NONE;
        return ERROR_SUCCESS;
    }
    if (result != ERROR_SUCCESS)
        return result;
    if (bytes > 65536 || bytes % sizeof(wchar_t) != 0)
        return ERROR_INVALID_DATA;

    value.Data.resize(bytes / sizeof(wchar_t) + 1);
    bytes = static_cast<DWORD>(value.Data.size() * sizeof(wchar_t));
    result = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, flags, &value.Type, value.Data.data(), &bytes);
    if (result != ERROR_SUCCESS)
        return result;
    // The size includes the string terminator, even for an empty DelegateExecute value.
    if (bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t) != 0)
        return ERROR_INVALID_DATA;
    value.Data.resize(bytes / sizeof(wchar_t) - 1);
    return ERROR_SUCCESS;
}

LSTATUS WriteValue(const std::wstring& key, const wchar_t* name, const CRegistryValue& value)
{
    if (value.Type != REG_NONE)
        return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, value.Type, value.Data.c_str(),
                              static_cast<DWORD>((value.Data.size() + 1) * sizeof(wchar_t)));

    const LSTATUS result = RegDeleteKeyValueW(HKEY_CURRENT_USER, key.c_str(), name);
    return IsMissing(result) ? ERROR_SUCCESS : result;
}

std::wstring OwnCommand()
{
    std::wstring location(32768, L'\0');
    const DWORD length = GetModuleFileNameW(NULL, location.data(), static_cast<DWORD>(location.size()));
    if (length == 0 || length == location.size())
        return {};
    location.resize(length);
    return L"\"" + location + L"\" " + OpenArgument + L" \"%1\"";
}

LSTATUS ChangeVerb(const wchar_t* verb, bool enable, const CRegistryValue& desired)
{
    const std::wstring key = std::wstring(L"Software\\Classes\\Folder\\shell\\") + verb + L"\\command";
    const std::wstring backup = std::wstring(BackupRoot) + L'\\' + verb;
    const CRegistryValue disabledDelegate{REG_SZ, L""};
    CRegistryValue owner, command, delegate, previousCommand, previousDelegate;
    LSTATUS result = ReadValue(backup, CommandName, owner);
    if (result != ERROR_SUCCESS || (!enable && owner.Type == REG_NONE) ||
        (!enable && desired.Type != REG_NONE && !(owner == desired)))
        return result;
    if ((result = ReadValue(key, NULL, command)) != ERROR_SUCCESS ||
        (result = ReadValue(key, DelegateName, delegate)) != ERROR_SUCCESS)
        return result;

    if (enable && owner.Type == REG_NONE)
    {
        // Record both prior values before publishing ownership or touching the Shell keys.
        if ((result = WriteValue(backup, NULL, command)) != ERROR_SUCCESS ||
            (result = WriteValue(backup, DelegateName, delegate)) != ERROR_SUCCESS ||
            (result = WriteValue(backup, CommandName, desired)) != ERROR_SUCCESS)
            return result;
        owner = desired;
        previousCommand = command;
        previousDelegate = delegate;
    }
    else if ((result = ReadValue(backup, NULL, previousCommand)) != ERROR_SUCCESS ||
             (result = ReadValue(backup, DelegateName, previousDelegate)) != ERROR_SUCCESS)
        return result;

    if (enable)
    {
        if (!(owner == desired) || (!(command == owner) && !(command == previousCommand)) ||
            (!(delegate == disabledDelegate) && !(delegate == previousDelegate)))
            return ERROR_ALREADY_EXISTS;
        if ((result = WriteValue(key, NULL, desired)) != ERROR_SUCCESS)
            return result;
        // Windows normally delegates Open/Explore to Explorer, even when a command string exists.
        return WriteValue(key, DelegateName, disabledDelegate);
    }

    if (command == owner)
    {
        // Restore only values that still belong to this registration. Respect a later handler change.
        if (delegate == disabledDelegate && (result = WriteValue(key, DelegateName, previousDelegate)) != ERROR_SUCCESS)
            return result;
        if ((result = WriteValue(key, NULL, previousCommand)) != ERROR_SUCCESS)
            return result;
    }
    result = RegDeleteTreeW(HKEY_CURRENT_USER, backup.c_str());
    return IsMissing(result) ? ERROR_SUCCESS : result;
}

std::deque<std::string>& FolderRequests()
{
    // Both accessors run on the main thread. A sent message can append during a modal loop.
    static std::deque<std::string> requests;
    return requests;
}
}

bool HasExplorerReplacement()
{
    for (const wchar_t* verb : Verbs)
    {
        CRegistryValue owner;
        if (ReadValue(std::wstring(BackupRoot) + L'\\' + verb, CommandName, owner) == ERROR_SUCCESS && owner.Type != REG_NONE)
            return true;
    }
    return false;
}

LSTATUS SetExplorerReplacement(bool enable, bool thisInstallationOnly)
{
    // Serialize opt-in, rollback and opt-out across File Manager processes.
    HANDLE mutex = CreateMutexW(NULL, FALSE, L"Local\\Taskscape.FileManager.ExplorerRegistration");
    if (mutex == NULL)
        return GetLastError();
    const DWORD wait = WaitForSingleObject(mutex, 5000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
    {
        const LSTATUS result = wait == WAIT_TIMEOUT ? ERROR_BUSY : GetLastError();
        CloseHandle(mutex);
        return result;
    }

    CRegistryValue desired;
    if (enable || thisInstallationOnly)
        desired = {REG_SZ, OwnCommand()};
    LSTATUS result = ERROR_SUCCESS;
    if ((enable || thisInstallationOnly) && desired.Data.empty())
        result = ERROR_INVALID_NAME;
    else if (enable)
    {
        for (const wchar_t* verb : Verbs)
        {
            result = ChangeVerb(verb, true, desired);
            if (result != ERROR_SUCCESS)
            {
                // Roll back our writes. A journal survives any failed restore so opt-out can retry.
                for (const wchar_t* rollback : Verbs)
                    ChangeVerb(rollback, false, desired);
                break;
            }
        }
    }
    else
    {
        for (const wchar_t* verb : Verbs)
        {
            const LSTATUS status = ChangeVerb(verb, false, desired);
            if (result == ERROR_SUCCESS)
                result = status;
        }
    }
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
    return result;
}

ExplorerArgument ReadExplorerArgument(std::wstring& folder)
{
    // The registered verb supplies one quoted item. Retain the last backslash in a root such as C:\\.
    std::wstring line(GetCommandLineW());
    const size_t exeEnd = line.front() == L'"' ? line.find(L'"', 1) : line.find_first_of(L" \t");
    if (exeEnd == std::wstring::npos)
        return ExplorerArgument::None;
    const size_t first = line.find_first_not_of(L" \t", exeEnd + 1);
    if (first == std::wstring::npos)
        return ExplorerArgument::None;
    line = line.substr(first, line.find_last_not_of(L" \t") - first + 1);
    if (line == DisableArgument)
        return ExplorerArgument::Disable;
    const size_t optionEnd = line.find_first_of(L" \t");
    if (line.substr(0, optionEnd) != OpenArgument)
        return ExplorerArgument::None;
    const size_t target = line.find_first_not_of(L" \t", _countof(OpenArgument) - 1);
    if (target == std::wstring::npos || line[target] != L'"' || line.find(L'"', target + 1) != line.size() - 1 ||
        target + 2 >= line.size())
        return ExplorerArgument::Invalid;
    folder = line.substr(target + 1, line.size() - target - 2);
    return ExplorerArgument::OpenFolder;
}

bool OpenWithWindowsExplorer(const std::wstring& target)
{
    // Invoke Explorer itself for namespace objects, avoiding the overridden open/explore verb.
    if (target.find(L'"') != std::wstring::npos)
        return false;
    wchar_t windows[MAX_PATH];
    const UINT length = GetWindowsDirectoryW(windows, _countof(windows));
    if (length == 0 || length >= _countof(windows))
        return false;
    const std::wstring exe = std::wstring(windows) + L"\\explorer.exe";
    std::wstring args = L"\"" + exe + L"\" /root,\"" + target + L"\"";
    STARTUPINFOW startup = {sizeof(startup)};
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(exe.c_str(), args.data(), NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process))
        return false;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

bool CExplorerLaunchLock::Acquire()
{
    // The existing process list scopes activation by user, session and integrity level.
    wchar_t name[96];
    DWORD integrity = 0;
    BYTE sid[16] = {};
    if (!GetProcessIntegrityLevel(&integrity) || !GetSidMD5(sid))
        return false;
    swprintf_s(name, L"Local\\Taskscape.FileManager.FolderLaunch.%lu.", integrity);
    size_t position = wcslen(name);
    for (BYTE byte : sid)
    {
        swprintf_s(name + position, _countof(name) - position, L"%02x", static_cast<unsigned>(byte));
        position += 2;
    }
    Mutex = CreateMutexW(NULL, FALSE, name);
    if (Mutex == NULL)
        return false;
    const DWORD result = WaitForSingleObject(Mutex, LaunchTimeout);
    if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED)
        return true;
    CloseHandle(Mutex);
    Mutex = NULL;
    return false;
}

void CExplorerLaunchLock::Release()
{
    if (Mutex != NULL)
    {
        ReleaseMutex(Mutex);
        CloseHandle(Mutex);
        Mutex = NULL;
    }
}

bool SendExplorerFolder(HWND window, DWORD pid, const char* path)
{
    DWORD actualPid = 0;
    GetWindowThreadProcessId(window, &actualPid);
    if (actualPid != pid)
        return false;
    AllowSetForegroundWindow(pid);
    COPYDATASTRUCT data = {FolderRequestId, static_cast<DWORD>(strlen(path) + 1), const_cast<char*>(path)};
    DWORD_PTR accepted = 0;
    // Do not start a second window when acceptance is uncertain.
    return SendMessageTimeoutW(window, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data), SMTO_BLOCK | SMTO_ERRORONEXIT,
                               LaunchTimeout, &accepted) != 0 && accepted == TRUE;
}

bool IsExplorerFolderRequest(const COPYDATASTRUCT* data)
{
    return data != NULL && data->dwData == FolderRequestId;
}

bool QueueExplorerFolder(HWND window, const COPYDATASTRUCT& data)
{
    const char* path = static_cast<const char*>(data.lpData);
    if (path == NULL || data.cbData <= 1 || data.cbData > ExplorerFolderPayloadCapacity ||
        memchr(path, '\0', data.cbData) != path + data.cbData - 1)
        return false;
    auto& requests = FolderRequests();
    if (requests.size() >= 128)
        return false;
    requests.emplace_back(path, data.cbData - 1);
    PostMessage(window, WM_USER_WAKEUP_FROM_IDLE, 0, 0);
    return true;
}

bool TakeExplorerFolder(std::string& path)
{
    auto& requests = FolderRequests();
    if (requests.empty())
        return false;
    path = std::move(requests.front());
    requests.pop_front();
    return true;
}
