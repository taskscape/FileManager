// SPDX-FileCopyrightText: 2023 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

//#define WIN32_LEAN_AND_MEAN // exclude rarely-used stuff from Windows headers

#include <windows.h>
#include <winioctl.h>
#include <crtdbg.h>
#include <ostream>
#include <commctrl.h>
#include <stdio.h>

#if defined(_DEBUG) && defined(_MSC_VER) // without passing file+line to 'new' operator, list of memory leaks shows only 'crtdbg.h(552)'
#define new new (_NORMAL_BLOCK, __FILE__, __LINE__)
#endif

#include "spl_com.h"
#include "spl_base.h"
#include "spl_gen.h"
#include "spl_arc.h"
#include "spl_gui.h"
#include "spl_menu.h"
#include "dbg.h"

#include "array2.h"

#include "config.h"
#include <stdlib.h>

#ifndef SALAMANDER_UTF8_WINAPI
#define SALAMANDER_UTF8_WINAPI

static WCHAR* Utf8AllocWide(const char* src)
{
    if (src == NULL)
        return NULL;
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src, -1, NULL, 0);
    if (len <= 0)
        return NULL;
    WCHAR* buf = (WCHAR*)malloc(len * sizeof(WCHAR));
    if (buf == NULL)
        return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src, -1, buf, len) == 0)
    {
        free(buf);
        return NULL;
    }
    return buf;
}

static BOOL WideToUtf8Buffer(const WCHAR* src, char* dst, int dstSize)
{
    if (dst == NULL || dstSize <= 0)
        return FALSE;
    if (src == NULL)
    {
        dst[0] = 0;
        return TRUE;
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, dstSize, NULL, NULL);
    if (len == 0)
        dst[0] = 0;
    return len != 0;
}

// ZIP metadata stores LANGIDs, while the modern locale APIs require a locale name. The only consumers of
// this name are the plug-in's ANSI combo boxes (CB_ADDSTRING/CB_SELECTSTRING), so emit ACP here to match
// them; converting those combo-box boundaries to Unicode is the alternative but is left to that migration.
static BOOL GetLanguageNameFromLangId(DWORD languageId, char* dst, int dstSize)
{
    WCHAR localeName[LOCALE_NAME_MAX_LENGTH];
    WCHAR languageName[LOCALE_NAME_MAX_LENGTH];
    LANGID primaryLanguage = (LANGID)languageId; // SFX metadata historically stores LANGIDs in DWORD fields.
    LCID languageLcid = MAKELCID(MAKELANGID(primaryLanguage, SUBLANG_NEUTRAL), SORT_DEFAULT);

    if (dst == NULL || dstSize <= 0)
        return FALSE;
    dst[0] = 0;
    return LCIDToLocaleName(languageLcid, localeName, _countof(localeName), 0) != 0 &&
           GetLocaleInfoEx(localeName, LOCALE_SLANGUAGE, languageName, _countof(languageName)) != 0 &&
           WideCharToMultiByte(CP_ACP, 0, languageName, -1, dst, dstSize, NULL, NULL) != 0;
}

static BOOL ConvertFindDataWToUtf8Local(const WIN32_FIND_DATAW* src, WIN32_FIND_DATAA* dst)
{
    if (dst == NULL || src == NULL)
        return FALSE;
    ZeroMemory(dst, sizeof(*dst));
    dst->dwFileAttributes = src->dwFileAttributes;
    dst->ftCreationTime = src->ftCreationTime;
    dst->ftLastAccessTime = src->ftLastAccessTime;
    dst->ftLastWriteTime = src->ftLastWriteTime;
    dst->nFileSizeHigh = src->nFileSizeHigh;
    dst->nFileSizeLow = src->nFileSizeLow;
    dst->dwReserved0 = src->dwReserved0;
    dst->dwReserved1 = src->dwReserved1;
    WideToUtf8Buffer(src->cFileName, dst->cFileName, (int)sizeof(dst->cFileName));
    WideToUtf8Buffer(src->cAlternateFileName, dst->cAlternateFileName, (int)sizeof(dst->cAlternateFileName));
    return TRUE;
}

static HANDLE CreateFileUtf8Local(const char* fileName, DWORD desiredAccess, DWORD shareMode,
                                 LPSECURITY_ATTRIBUTES securityAttributes, DWORD creationDisposition,
                                 DWORD flagsAndAttributes, HANDLE templateFile)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    WCHAR* fileNameW = Utf8AllocWide(fileName);
    if (fileNameW == NULL)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    h = CreateFileW(fileNameW, desiredAccess, shareMode, securityAttributes,
                    creationDisposition, flagsAndAttributes, templateFile);
    free(fileNameW);
    return h;
}

static BOOL DeleteFileUtf8Local(const char* fileName)
{
    BOOL ok = FALSE;
    WCHAR* fileNameW = Utf8AllocWide(fileName);
    if (fileNameW == NULL)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ok = DeleteFileW(fileNameW);
    free(fileNameW);
    return ok;
}

static BOOL MoveFileUtf8Local(const char* srcName, const char* destName)
{
    BOOL ok = FALSE;
    WCHAR* srcNameW = Utf8AllocWide(srcName);
    WCHAR* destNameW = Utf8AllocWide(destName);
    if (srcNameW == NULL || destNameW == NULL)
    {
        free(srcNameW);
        free(destNameW);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ok = MoveFileW(srcNameW, destNameW);
    free(srcNameW);
    free(destNameW);
    return ok;
}

static BOOL CopyFileUtf8Local(const char* existingFileName, const char* newFileName, BOOL failIfExists)
{
    BOOL ok = FALSE;
    WCHAR* existingW = Utf8AllocWide(existingFileName);
    WCHAR* newW = Utf8AllocWide(newFileName);
    if (existingW == NULL || newW == NULL)
    {
        free(existingW);
        free(newW);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ok = CopyFileW(existingW, newW, failIfExists);
    free(existingW);
    free(newW);
    return ok;
}

static DWORD GetFileAttributesUtf8Local(const char* fileName)
{
    DWORD attrs = INVALID_FILE_ATTRIBUTES;
    WCHAR* fileNameW = Utf8AllocWide(fileName);
    if (fileNameW == NULL)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return attrs;
    }
    attrs = GetFileAttributesW(fileNameW);
    free(fileNameW);
    return attrs;
}

static BOOL SetFileAttributesUtf8Local(const char* fileName, DWORD attrs)
{
    BOOL ok = FALSE;
    WCHAR* fileNameW = Utf8AllocWide(fileName);
    if (fileNameW == NULL)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ok = SetFileAttributesW(fileNameW, attrs);
    free(fileNameW);
    return ok;
}

static BOOL CreateDirectoryUtf8Local(const char* dirName, LPSECURITY_ATTRIBUTES securityAttributes)
{
    BOOL ok = FALSE;
    WCHAR* dirNameW = Utf8AllocWide(dirName);
    if (dirNameW == NULL)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ok = CreateDirectoryW(dirNameW, securityAttributes);
    free(dirNameW);
    return ok;
}

static BOOL RemoveDirectoryUtf8Local(const char* dirName)
{
    BOOL ok = FALSE;
    WCHAR* dirNameW = Utf8AllocWide(dirName);
    if (dirNameW == NULL)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ok = RemoveDirectoryW(dirNameW);
    free(dirNameW);
    return ok;
}

static HANDLE FindFirstFileUtf8Local(const char* fileName, WIN32_FIND_DATAA* findFileData)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    WCHAR* fileNameW = Utf8AllocWide(fileName);
    if (fileNameW == NULL)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    WIN32_FIND_DATAW dataW;
    h = FindFirstFileW(fileNameW, &dataW);
    free(fileNameW);
    if (h == INVALID_HANDLE_VALUE)
        return h;
    if (findFileData != NULL)
        ConvertFindDataWToUtf8Local(&dataW, findFileData);
    return h;
}

static BOOL FindNextFileUtf8Local(HANDLE hFindFile, WIN32_FIND_DATAA* findFileData)
{
    WIN32_FIND_DATAW dataW;
    if (!FindNextFileW(hFindFile, &dataW))
        return FALSE;
    if (findFileData != NULL)
        ConvertFindDataWToUtf8Local(&dataW, findFileData);
    return TRUE;
}

#ifndef SALAMANDER_WINAPI_MACROS_GUARD
#define SALAMANDER_WINAPI_MACROS_GUARD
#ifdef CreateFile
#pragma push_macro("CreateFile")
#undef CreateFile
#define SALAMANDER_POP_CREATEFILE
#endif
#ifdef DeleteFile
#pragma push_macro("DeleteFile")
#undef DeleteFile
#define SALAMANDER_POP_DELETEFILE
#endif
#ifdef MoveFile
#pragma push_macro("MoveFile")
#undef MoveFile
#define SALAMANDER_POP_MOVEFILE
#endif
#ifdef CopyFile
#pragma push_macro("CopyFile")
#undef CopyFile
#define SALAMANDER_POP_COPYFILE
#endif
#ifdef GetFileAttributes
#pragma push_macro("GetFileAttributes")
#undef GetFileAttributes
#define SALAMANDER_POP_GETFILEATTRIBUTES
#endif
#ifdef SetFileAttributes
#pragma push_macro("SetFileAttributes")
#undef SetFileAttributes
#define SALAMANDER_POP_SETFILEATTRIBUTES
#endif
#ifdef CreateDirectory
#pragma push_macro("CreateDirectory")
#undef CreateDirectory
#define SALAMANDER_POP_CREATEDIRECTORY
#endif
#ifdef RemoveDirectory
#pragma push_macro("RemoveDirectory")
#undef RemoveDirectory
#define SALAMANDER_POP_REMOVEDIRECTORY
#endif
#ifdef FindFirstFile
#pragma push_macro("FindFirstFile")
#undef FindFirstFile
#define SALAMANDER_POP_FINDFIRSTFILE
#endif
#ifdef FindNextFile
#pragma push_macro("FindNextFile")
#undef FindNextFile
#define SALAMANDER_POP_FINDNEXTFILE
#endif
#endif // SALAMANDER_WINAPI_MACROS_GUARD
#define CreateFile CreateFileUtf8Local
#define DeleteFile DeleteFileUtf8Local
#define MoveFile MoveFileUtf8Local
#define CopyFile CopyFileUtf8Local
#define GetFileAttributes GetFileAttributesUtf8Local
#define SetFileAttributes SetFileAttributesUtf8Local
#define CreateDirectory CreateDirectoryUtf8Local
#define RemoveDirectory RemoveDirectoryUtf8Local
#define FindFirstFile FindFirstFileUtf8Local
#define FindNextFile FindNextFileUtf8Local

#ifdef SALAMANDER_RESTORE_WINAPI_MACROS
#ifdef SALAMANDER_POP_CREATEFILE
#pragma pop_macro("CreateFile")
#undef SALAMANDER_POP_CREATEFILE
#endif
#ifdef SALAMANDER_POP_DELETEFILE
#pragma pop_macro("DeleteFile")
#undef SALAMANDER_POP_DELETEFILE
#endif
#ifdef SALAMANDER_POP_MOVEFILE
#pragma pop_macro("MoveFile")
#undef SALAMANDER_POP_MOVEFILE
#endif
#ifdef SALAMANDER_POP_COPYFILE
#pragma pop_macro("CopyFile")
#undef SALAMANDER_POP_COPYFILE
#endif
#ifdef SALAMANDER_POP_GETFILEATTRIBUTES
#pragma pop_macro("GetFileAttributes")
#undef SALAMANDER_POP_GETFILEATTRIBUTES
#endif
#ifdef SALAMANDER_POP_SETFILEATTRIBUTES
#pragma pop_macro("SetFileAttributes")
#undef SALAMANDER_POP_SETFILEATTRIBUTES
#endif
#ifdef SALAMANDER_POP_CREATEDIRECTORY
#pragma pop_macro("CreateDirectory")
#undef SALAMANDER_POP_CREATEDIRECTORY
#endif
#ifdef SALAMANDER_POP_REMOVEDIRECTORY
#pragma pop_macro("RemoveDirectory")
#undef SALAMANDER_POP_REMOVEDIRECTORY
#endif
#ifdef SALAMANDER_POP_FINDFIRSTFILE
#pragma pop_macro("FindFirstFile")
#undef SALAMANDER_POP_FINDFIRSTFILE
#endif
#ifdef SALAMANDER_POP_FINDNEXTFILE
#pragma pop_macro("FindNextFile")
#undef SALAMANDER_POP_FINDNEXTFILE
#endif
#endif // SALAMANDER_RESTORE_WINAPI_MACROS

// UTF-8 aware DrawText: plug-in UI strings (paths, file names, labels) are kept as UTF-8, so convert
// to UTF-16 and call DrawTextW. The ANSI DrawText would reinterpret the bytes through the legacy code
// page and mangle diacritics (and could cut a multi-byte sequence when truncating with DT_*_ELLIPSIS).
static int DrawTextUtf8Local(HDC hDC, const char* text, int textLen, LPRECT rect, UINT format)
{
    if (text == NULL)
        return 0;
    if (textLen == -1)
        textLen = (int)strlen(text);
    int wideLen = MultiByteToWideChar(CP_UTF8, 0, text, textLen, NULL, 0);
    if (wideLen <= 0)
        return DrawTextW(hDC, L"", 0, rect, format);
    WCHAR* wideText = (WCHAR*)malloc((size_t)(wideLen + 1) * sizeof(WCHAR));
    if (wideText == NULL)
        return 0;
    MultiByteToWideChar(CP_UTF8, 0, text, textLen, wideText, wideLen + 1);
    wideText[wideLen] = 0;
    int result = DrawTextW(hDC, wideText, wideLen, rect, format);
    free(wideText);
    return result;
}
#endif // SALAMANDER_UTF8_WINAPI

