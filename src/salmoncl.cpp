// SPDX-FileCopyrightText: 2023 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

#include "precomp.h"
#include "common/utf8_message_box.h" // These diagnostics use the host's UTF-8 resource loader.

#include "salmoncl.h"

#include <strsafe.h>

CSalmonSharedMemory* SalmonSharedMemory = NULL;
HANDLE SalmonFileMapping = NULL;
HANDLE HSalmonProcess = NULL;

//****************************************************************************

// CAUTION: running from entry point, before RTL, global objects, etc. are initialized.
// do not call TRACE, HANDLES, RTL, ...

HANDLE GetBugReporterRegistryMutex()
{
    // rights fully open to all processes
    SECURITY_ATTRIBUTES secAttr;
    char secDesc[SECURITY_DESCRIPTOR_MIN_LENGTH];
    secAttr.nLength = sizeof(secAttr);
    secAttr.bInheritHandle = FALSE;
    secAttr.lpSecurityDescriptor = &secDesc;
    InitializeSecurityDescriptor(secAttr.lpSecurityDescriptor, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(secAttr.lpSecurityDescriptor, TRUE, 0, FALSE);
    // it would be handy to add the SID to the mutex name, because processes with a different SID run with a different HKCU tree
    // but for simplicity we ignore that and the mutex will be truly global
    const char* MUTEX_NAME = "Global\\TaskscapeLtdSalamanderBugReporterRegistryMutex";
    HANDLE hMutex = NOHANDLES(CreateMutex(&secAttr, FALSE, MUTEX_NAME));
    if (hMutex == NULL) // Create can already open an existing mutex, but may fail, so then try Open too
        hMutex = NOHANDLES(OpenMutex(SYNCHRONIZE, FALSE, MUTEX_NAME));
    return hMutex;
}

BOOL SalmonGetBugReportUID(DWORD64* uid)
{
    const char* BUG_REPORTER_KEY = "Software\\File Manager\\Bug Reporter";
    const char* BUG_REPORTER_UID = "ID";

    // this section runs during Salamander startup and theoretically concurrent registry read/write may occur
    // therefore we will guard access with a global mutex
    HANDLE hMutex = GetBugReporterRegistryMutex();
    if (hMutex != NULL)
        WaitForSingleObject(hMutex, INFINITE);
    *uid = 0;
    HKEY hKey;
    LONG res = NOHANDLES(RegOpenKeyEx(HKEY_CURRENT_USER, BUG_REPORTER_KEY, 0, KEY_READ, &hKey));
    if (res == ERROR_SUCCESS)
    {
        // try to read the old value, if it exists
        DWORD gettedType;
        DWORD bufferSize = sizeof(*uid);
        res = RegQueryValueEx(hKey, BUG_REPORTER_UID, 0, &gettedType, (BYTE*)uid, &bufferSize);
        if (res != ERROR_SUCCESS || gettedType != REG_QWORD)
            *uid = 0;
        NOHANDLES(RegCloseKey(hKey));
    }
    // if UID does not exist yet, create and store it
    if (*uid == 0)
    {
        GUID guid;
        if (CoCreateGuid(&guid) == S_OK)
        {
            // we will not store and send the whole GUID; half of it is enough, XORed with the other half
            DWORD64* dw64 = (DWORD64*)&guid;
            *uid = dw64[0] ^ dw64[1];

            // we will try to store it
            DWORD createType;
            LONG res2 = NOHANDLES(RegCreateKeyEx(HKEY_CURRENT_USER, BUG_REPORTER_KEY, 0, NULL, REG_OPTION_NON_VOLATILE,
                                                 KEY_READ | KEY_WRITE, NULL, &hKey, &createType));
            if (res2 == ERROR_SUCCESS)
            {
                res2 = RegSetValueEx(hKey, BUG_REPORTER_UID, 0, REG_QWORD, (BYTE*)uid, sizeof(*uid));
                if (res2 != ERROR_SUCCESS)
                    *uid = 0; // on failure we want zero
                NOHANDLES(RegCloseKey(hKey));
            }
        }
    }
    if (hMutex != NULL)
    {
        ReleaseMutex(hMutex);
        NOHANDLES(CloseHandle(hMutex));
    }

    return TRUE;
}

BOOL SalmonSharedMemInit(CSalmonSharedMemory* mem)
{
    SECURITY_ATTRIBUTES sa; // allow the handle to be inherited by the child process (they can then work directly with our event)
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;

    RtlFillMemory(mem, sizeof(CSalmonSharedMemory), 0);

    mem->Version = SALMON_SHARED_MEMORY_VERSION;
    // salmon will be started as a child process with bInheritHandles==TRUE, so it can access these handles directly
    mem->ProcessId = GetCurrentProcessId();
    mem->Process = NOHANDLES(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, TRUE, mem->ProcessId));
    mem->Fire = NOHANDLES(CreateEvent(&sa, TRUE, FALSE, NULL));      // "nonsignaled" state, manual
    mem->Done = NOHANDLES(CreateEvent(&sa, TRUE, FALSE, NULL));      // "nonsignaled" state, manual
    mem->SetSLG = NOHANDLES(CreateEvent(&sa, TRUE, FALSE, NULL));    // "nonsignaled" state, manual
    mem->CheckBugs = NOHANDLES(CreateEvent(&sa, TRUE, FALSE, NULL)); // "nonsignaled" state, manual

    // we now put the bug-report path into LOCAL_APPDATA, where Windows WER normally stores minidumps
    // we do not create the path immediately; we take care of that only at the moment of the crash
    // The reporter starts before normal profile configuration. Route its shared
    // path now so an isolated crash cannot leave reports that block later tests
    // in the user's live Local AppData directory. The ANSI helper needs no global objects.
    const BOOL reportRootReady = IsFileManagerUiTestSandboxRequested()
        ? GetFileManagerUiTestDataRoot(mem->BugPath, _countof(mem->BugPath)) &&
          SUCCEEDED(StringCchCatA(mem->BugPath, _countof(mem->BugPath), "\\appdata"))
        : GetKnownFolderPathToAnsi(FOLDERID_LocalAppData, mem->BugPath, _countof(mem->BugPath));
    if (reportRootReady)
    {
        int len = (int)strlen(mem->BugPath);
        if (len > 0 && mem->BugPath[len - 1] == '\\') // better verify the trailing backslash at the end of the path
            mem->BugPath[len - 1] = 0;
        // The shared-memory bug-report path must remain complete for the child reporter.
        if (!AdoptPresentedApplicationDataDirectory(mem->BugPath, _countof(mem->BugPath)))
            mem->BugPath[0] = 0;
    }
    else
        mem->BugPath[0] = 0; // Never retain a partial or unvalidated report destination.

    // base of the name for bug reports
    strcpy(mem->BugName, "AS" VERSINFO_SAL_SHORT_VERSION);

    return (mem->Process != NULL && mem->Fire != NULL && mem->Done != NULL && mem->SetSLG != NULL &&
            mem->CheckBugs != NULL && mem->BugPath[0] != 0);
}

void GetStartupSLGName(char* slgName, DWORD slgNameMax)
{
    // extract from the registry the SLG name that will probably be used
    // later during Salamander runtime another one may be selected and changed additionally
    // this only serves as a default; if no record is found, pass an empty string
    slgName[0] = 0;

    char keyName[MAX_PATH];
    sprintf(keyName, "%s\\%s", SalamanderConfigurationRoots[0], SALAMANDER_CONFIG_REG);
    HKEY hKey;
    LONG res = NOHANDLES(RegOpenKeyEx(HKEY_CURRENT_USER, keyName, 0, KEY_READ, &hKey));
    if (res == ERROR_SUCCESS)
    {
        DWORD gettedType;
        res = SalRegQueryValueEx(hKey, CONFIG_LANGUAGE_REG, 0, &gettedType, (BYTE*)slgName, &slgNameMax);
        if (res != ERROR_SUCCESS || gettedType != REG_SZ)
            slgName[0] = 0;
        RegCloseKey(hKey);
    }
}

BOOL SalmonStartProcess(const char* fileMappingName) //Configuration.LoadedSLGName
{
    STARTUPINFO si;
    PROCESS_INFORMATION pi;
    char cmd[2 * MAX_PATH];
    char rtlDir[MAX_PATH];
    char oldCurDir[MAX_PATH];
    char slgName[MAX_PATH];
#define MAX_ENV_PATH 32766
    char envPATH[MAX_ENV_PATH];
    BOOL ret;

    HSalmonProcess = NULL;

    ret = FALSE;
    GetModuleFileName(NULL, cmd, MAX_PATH);
    *(strrchr(cmd, '\\') + 1) = 0;
    // Stop launch construction if the executable path cannot retain its complete identity.
    if (FAILED(StringCchCatA(cmd, _countof(cmd), "salmon.exe")))
        return FALSE;
    AddDoubleQuotesIfNeeded(cmd, MAX_PATH); // CreateProcess wants names with spaces in quotes (otherwise it tries various variants, see help)
    GetStartupSLGName(slgName, sizeof(slgName));
    // Keep the child command line bounded while retaining an empty optional language argument.
    size_t commandLength = strlen(cmd);
    if (commandLength >= _countof(cmd) ||
        _snprintf_s(cmd + commandLength, _countof(cmd) - commandLength, _TRUNCATE,
                    " \"%s\" \"%s\"", fileMappingName, slgName) < 0)
        return FALSE;
    memset(&si, 0, sizeof(STARTUPINFO));
    si.cb = sizeof(STARTUPINFO);
    si.wShowWindow = SW_SHOWNORMAL;
    GetModuleFileName(NULL, rtlDir, MAX_PATH);
    *(strrchr(rtlDir, '\\') + 1) = 0;
    GetCurrentDirectory(MAX_PATH, oldCurDir);

    // another attempt to solve the problem before we split SALMON.EXE into EXE+DLL
    // try extending the child process (SALMON.EXE) PATH environment variable with the path to the RTL
    if (GetEnvironmentVariable("PATH", envPATH, MAX_ENV_PATH) != 0)
    {
        if (strlen(envPATH) + 2 + strlen(rtlDir) < MAX_ENV_PATH)
        {
            char newPATH[MAX_ENV_PATH];
            // Construct the child-only PATH in one bounded operation rather than concatenating into a fixed array.
            if (SUCCEEDED(StringCchPrintfA(newPATH, _countof(newPATH), "%s;%s", envPATH, rtlDir)))
                SetEnvironmentVariable("PATH", newPATH);
            else
                envPATH[0] = 0;
        }
        else
            envPATH[0] = 0;
    }
    else
        envPATH[0] = 0;

    // originally we only passed rtlDir to CreateProcess, but in some combinations with UAC salmon.exe could not be started,
    // because it did not see the RTL: /viewtopic.php?f=2&t=6957&p=26548#p26548
    // we will also try setting the current directory
    // if that does not work, we can try passing NULL to CreateProcess instead of rtlDir; according to MSDN it should inherit current directory from the launching process
    SetCurrentDirectory(rtlDir);
    // EDIT 4/2014: I did several tests with Support@bluesware.ch and chr.mue@gmail.com, see the emails
    // I see two possible solutions: try extending the child process PATH environment variable to SALRTL.
    // The second option is to split SALMON.EXE into an EXE without the RTL and a DLL with an implicitly linked RTL. Before loading SALMON.DLL
    // from the already running SALMON.EXE it should be possible to set current dir and load SALMON.DLL runtime, which might pass.
    // ----
    // On my computer each of the three used path settings works by itself (ENV PATH, SetCurrentDirectory, and rtlDir parameter in CreateProcess call
    if (NOHANDLES(CreateProcess(NULL, cmd, NULL, NULL, TRUE, //bInheritHandles==TRUE, it needs to pass the event handles!
                                CREATE_DEFAULT_ERROR_MODE | HIGH_PRIORITY_CLASS, NULL,
                                rtlDir, &si, &pi)))
    {
        HSalmonProcess = pi.hProcess;                           // we need the salmon process handle so we can detect that it is alive
        AllowSetForegroundWindow(SalGetProcessId(pi.hProcess)); // bring salmon above us
        //NOHANDLES(CloseHandle(pi.hProcess)); // we calmly let them leak; they would be the last handles released before the process ends anyway
        //NOHANDLES(CloseHandle(pi.hThread));
        ret = TRUE;
    }
    SetCurrentDirectory(oldCurDir);
    if (envPATH[0] != 0)
        SetEnvironmentVariable("PATH", envPATH);
    return ret;
}

//BOOL IsSalmonRunning()
//{
//  if (HSalmonProcess != NULL)
//  {
//    DWORD waitRet = WaitForSingleObject(HSalmonProcess, 0);
//    return waitRet == WAIT_TIMEOUT;
//  }
//  return FALSE;
//}

// We want to be notified about SEH exceptions on x64 Windows 7 SP1 and later as well
// http://blog.paulbetts.org/index.php/2010/07/20/the-case-of-the-disappearing-onload-exception-user-mode-callback-exceptions-in-x64/
// http://connect.microsoft.com/VisualStudio/feedback/details/550944/hardware-exceptions-on-x64-machines-are-silently-caught-in-wndproc-messages
// http://support.microsoft.com/kb/976038
void EnableExceptionsOn64()
{
    typedef BOOL(WINAPI * FSetProcessUserModeExceptionPolicy)(DWORD dwFlags);
    typedef BOOL(WINAPI * FGetProcessUserModeExceptionPolicy)(LPDWORD dwFlags);
    typedef BOOL(WINAPI * FIsWow64Process)(HANDLE, PBOOL);
#define PROCESS_CALLBACK_FILTER_ENABLED 0x1

    HINSTANCE hDLL = LoadLibrary("KERNEL32.DLL");
    if (hDLL != NULL)
    {
        FIsWow64Process isWow64 = (FIsWow64Process)GetProcAddress(hDLL, "IsWow64Process");                                                      // Min: XP SP2
        FSetProcessUserModeExceptionPolicy set = (FSetProcessUserModeExceptionPolicy)GetProcAddress(hDLL, "SetProcessUserModeExceptionPolicy"); // Min: Vista with hotfix
        FGetProcessUserModeExceptionPolicy get = (FGetProcessUserModeExceptionPolicy)GetProcAddress(hDLL, "GetProcessUserModeExceptionPolicy"); // Min: Vista with hotfix
        if (isWow64 != NULL && set != NULL && get != NULL)
        {
            BOOL bIsWow64;
            if (isWow64(GetCurrentProcess(), &bIsWow64) && bIsWow64)
            {
                DWORD dwFlags;
                if (get(&dwFlags))
                    set(dwFlags & ~PROCESS_CALLBACK_FILTER_ENABLED);
            }
        }
        FreeLibrary(hDLL);
    }
}

BOOL SalmonInit()
{
    EnableExceptionsOn64();

    SalmonSharedMemory = NULL;
    char salmonFileMappingName[SALMON_FILEMAPPIN_NAME_SIZE];
    // allocation of shared space in pagefile.sys
    // Fold the 64-bit uptime so the fixed-width mapping-name seed does not repeat every 49.7 days.
    const CMonotonicTimePoint timeSeed = CMonotonicClock::Now();
    DWORD ti = ((DWORD)(timeSeed ^ (timeSeed >> 32)) >> 3) & 0xFFF;
    while (TRUE) // look for a unique name for file-mapping
    {
        // Mapping names stay within their fixed shared-memory protocol field.
        if (_snprintf_s(salmonFileMappingName, _countof(salmonFileMappingName), _TRUNCATE,
                        "Salmon%X", ti++) < 0)
            return FALSE;
        SalmonFileMapping = NOHANDLES(CreateFileMapping(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, // FIXME_X64 are we not passing x86/x64-incompatible data?
                                                        sizeof(CSalmonSharedMemory), salmonFileMappingName));
        if (SalmonFileMapping == NULL || GetLastError() != ERROR_ALREADY_EXISTS)
            break;
        NOHANDLES(CloseHandle(SalmonFileMapping));
    }
    if (SalmonFileMapping != NULL)
    {
        SalmonSharedMemory = (CSalmonSharedMemory*)NOHANDLES(MapViewOfFile(SalmonFileMapping, FILE_MAP_WRITE, 0, 0, 0)); // FIXME_X64 are we not passing x86/x64-incompatible data?
        if (SalmonSharedMemory != NULL)
        {
            ZeroMemory(SalmonSharedMemory, sizeof(CSalmonSharedMemory));
            if (SalmonSharedMemInit(SalmonSharedMemory))
            {
                SalmonGetBugReportUID(&SalmonSharedMemory->UID);

                // if salmon fails to start, still return TRUE - the problem will be reported later after loading SLG
                SalmonStartProcess(salmonFileMappingName);
                return TRUE;
            }
        }
    }
    // a serious (and unexpected) error occurred, block Salamander startup; the message will be in English (we have no SLG)
    return FALSE;
}

// the information that salmon is not running is enough to show once
static BOOL SalmonNotRunningReported = FALSE;

void SalmonSetSLG(const char* slgName)
{
    ResetEvent(SalmonSharedMemory->Done);

    strcpy(SalmonSharedMemory->SLGName, slgName);
    SetEvent(SalmonSharedMemory->SetSLG);

    // wait for signal from Salmon that it processed the task (event Done), or for the case when someone killed Salmon
    HANDLE arr[2];
    arr[0] = HSalmonProcess;
    arr[1] = SalmonSharedMemory->Done;
    DWORD waitRet = WaitForMultipleObjects(2, arr, FALSE, INFINITE);
    if (waitRet != WAIT_OBJECT_0 + 1) // someone killed salmon or something went wrong in communication
    {
        if (!SalmonNotRunningReported && HLanguage != NULL)
        {
            MessageBoxUtf8(NULL, LoadStr(IDS_SALMON_NOT_RUNNING), SALAMANDER_TEXT_VERSION, MB_OK | MB_ICONERROR);
            SalmonNotRunningReported = TRUE;
        }
    }
    ResetEvent(SalmonSharedMemory->Done);
}

void SalmonCheckBugs()
{
    ResetEvent(SalmonSharedMemory->Done);
    SetEvent(SalmonSharedMemory->CheckBugs);

    // wait for signal from Salmon that it processed the task (event Done), or for the case when someone killed Salmon
    HANDLE arr[2];
    arr[0] = HSalmonProcess;
    arr[1] = SalmonSharedMemory->Done;
    DWORD waitRet = WaitForMultipleObjects(2, arr, FALSE, INFINITE);
    if (waitRet != WAIT_OBJECT_0 + 1) // someone killed salmon or something went wrong in communication
    {
        if (!SalmonNotRunningReported && HLanguage != NULL)
        {
            MessageBoxUtf8(NULL, LoadStr(IDS_SALMON_NOT_RUNNING), SALAMANDER_TEXT_VERSION, MB_OK | MB_ICONERROR);
            SalmonNotRunningReported = TRUE;
        }
    }
    ResetEvent(SalmonSharedMemory->Done);
}

BOOL SalmonFireAndWait(const EXCEPTION_POINTERS* e, char* bugReportPath)
{
    SalmonSharedMemory->ThreadId = GetCurrentThreadId();
    SalmonSharedMemory->ExceptionRecord = *e->ExceptionRecord;
    SalmonSharedMemory->ContextRecord = *e->ContextRecord;
    SetEvent(SalmonSharedMemory->Fire);

    // wait for signal from Salmon that it processed the task (event Done), or for the case when someone killed Salmon
    HANDLE arr[2];
    arr[0] = HSalmonProcess;
    arr[1] = SalmonSharedMemory->Done;
    WaitForMultipleObjects(2, arr, FALSE, INFINITE);
    ResetEvent(SalmonSharedMemory->Done);

    strcpy(bugReportPath, SalmonSharedMemory->BugPath);
    SalPathAppend(bugReportPath, SalmonSharedMemory->BaseName, MAX_PATH);
    strcat(bugReportPath, ".TXT");

    return TRUE;
}
