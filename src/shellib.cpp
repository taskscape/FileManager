// SPDX-FileCopyrightText: 2023 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

#include "precomp.h"
#include "common/unicode_shell_link.h"

#include "shellib.h"
#include "cfgdlg.h"
#include "plugins.h"
extern "C"
{
#include "shexreg.h"
}
#include "salshlib.h"

#include <strsafe.h>

// original location in fileswnd.h (here only for MakeCopyOfName in CImpDropTarget::ProcessClipboardData)
extern BOOL OurClipDataObject; // TRUE during "paste" of our IDataObject
                               // (detection of our own copy/move routine with foreign data)

void* LastSafeDataObject = NULL;

DWORD ExecuteAssociationTlsIndex = TLS_OUT_OF_INDEXES; // allows only one call at a time (prevents recursion) in each thread

BOOL DragFromPluginFSEffectIsFromPlugin = FALSE;

//*****************************************************************************
//
// CCopyMoveRecord
//

CCopyMoveRecord::CCopyMoveRecord(const char* fileName, const char* mapName)
{
    FileName = AllocChars(fileName);
    MapName = AllocChars(mapName);
}

CCopyMoveRecord::CCopyMoveRecord(const wchar_t* fileName, const char* mapName)
{
    FileName = AllocChars(fileName);
    MapName = AllocChars(mapName);
}

CCopyMoveRecord::CCopyMoveRecord(const char* fileName, const wchar_t* mapName)
{
    FileName = AllocChars(fileName);
    MapName = AllocChars(mapName);
}

CCopyMoveRecord::CCopyMoveRecord(const wchar_t* fileName, const wchar_t* mapName)
{
    FileName = AllocChars(fileName);
    MapName = AllocChars(mapName);
}

char* CCopyMoveRecord::AllocChars(const char* name)
{
    if (name == NULL)
        return NULL;

    int l = (int)strlen(name);
    char* newName = (char*)malloc(l + 1);
    if (newName != NULL)
        memcpy(newName, name, l + 1);
    else
        TRACE_E(LOW_MEMORY);
    return newName;
}

char* CCopyMoveRecord::AllocChars(const wchar_t* name)
{
    if (name == NULL)
        return NULL;

    // First get required buffer size for UTF-8 conversion
    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, name, -1, NULL, 0, NULL, NULL);
    if (utf8Len == 0)
    {
        TRACE_E("AllocChars: WideCharToMultiByte failed to get size");
        return NULL;
    }
    
    char* newName = (char*)malloc(utf8Len);
    if (newName != NULL)
    {
        int result = WideCharToMultiByte(CP_UTF8, 0, name, -1, newName, utf8Len, NULL, NULL);
        if (result == 0)
        {
            free(newName);
            return NULL;
        }
    }
    else
        TRACE_E(LOW_MEMORY);
    return newName;
}

//*****************************************************************************
//
// DestroyCopyMoveData
//

void DestroyCopyMoveData(CCopyMoveData* data)
{
    if (data != NULL)
    {
        int i;
        for (i = 0; i < data->Count; i++)
        {
            if (data->At(i)->FileName != NULL)
                free(data->At(i)->FileName);
            if (data->At(i)->MapName != NULL)
                free(data->At(i)->MapName);
        }
        delete data;
    }
}

//*****************************************************************************
//
// CImpDropTarget
//

void CImpDropTarget::SetDirectory(const char* path, DWORD grfKeyState, POINTL pt,
                                  DWORD* effect, IDataObject* dataObject, BOOL tgtIsFile,
                                  int tgtType)
{
    CALL_STACK_MESSAGE5("CImpDropTarget::SetDirectory(%s, 0x%X, , , , %d, %d)", path,
                        grfKeyState, tgtIsFile, tgtType);

    if (path == NULL)
    {
        if (CurDirDropTarget != NULL)
        {
            CurDirDropTarget->DragLeave();
            CurDirDropTarget->Release();
        }
        CurDirDropTarget = NULL;
        CurDir[0] = 0;
        TgtType = idtttWindows;
        return;
    }

    TgtType = tgtType;
    if (tgtType == idtttWindows)
    {
        if (strcmp(path, CurDir) != 0 || CurDirDropTarget == NULL)
        {
            if (CurDirDropTarget != NULL)
            {
                CurDirDropTarget->DragLeave();
                CurDirDropTarget->Release();
            }
            if (tgtIsFile && dataObject != NULL && IsFakeDataObject(dataObject, NULL, NULL, 0))
                CurDirDropTarget = NULL;
            else
                CurDirDropTarget = CreateIDropTarget(OwnerWindow, path);
            if (CurDirDropTarget != NULL && dataObject != NULL && effect != NULL)
            {
                if (CurDirDropTarget->DragEnter(dataObject, grfKeyState, pt, effect) != S_OK)
                { // drop-target error -> release it
                    CurDirDropTarget->Release();
                    CurDirDropTarget = NULL;
                    CurDir[0] = 0;
                    return;
                }
            }
            strcpy(CurDir, path);
        }
    }
    else // archives + FS
    {
        if (CurDirDropTarget != NULL)
        {
            CurDirDropTarget->DragLeave();
            CurDirDropTarget->Release();
        }
        CurDirDropTarget = NULL;
        strcpy(CurDir, path);
    }
}

const char* FindNextString(const char* txt)
{
    while (*txt++ != 0)
        ;
    return txt;
}

const wchar_t* FindNextString(const wchar_t* txt)
{
    while (*txt++ != 0)
        ;
    return txt;
}

BOOL CImpDropTarget::ProcessClipboardData(BOOL copy, const DROPFILES* data,
                                          const char* mapA, const wchar_t* mapW)
{
    CALL_STACK_MESSAGE4("CImpDropTarget::ProcessClipboardData(%d, , %s, %S)", copy, mapA, mapW);
    BOOL ret = FALSE;
    CCopyMoveData* array = new CCopyMoveData(100, 50);
    if (array != NULL)
    {
        // array->MakeCopyOfName will be TRUE if it's our own copy & paste from clipboard
        // (copying with the condition that if target already exists, it will create "Copy of ...")
        //    array->MakeCopyOfName = copy && OurClipDataObject && mapA == NULL && mapW == NULL;  // to work even through drag&drop
        array->MakeCopyOfName = copy && mapA == NULL && mapW == NULL; // only our data-object gets here

        if (data->fWide)
        {
            const wchar_t* fileW = (wchar_t*)(((char*)data) + data->pFiles);
            while (1) // double null terminated, does not handle empty strings (at the start)
            {
                if (*fileW == 0)
                {
                    ret = DoCopyMove(copy, CurDir, array, DoCopyMoveParam);
                    array = NULL; // released by DoCopyMove
                    break;
                }
                CCopyMoveRecord* cr;
                if (mapA != NULL)
                    cr = new CCopyMoveRecord(fileW, mapA);
                else
                    cr = new CCopyMoveRecord(fileW, mapW);
                if (cr != NULL)
                {
                    if (cr->FileName == NULL)
                    {
                        delete cr;
                        break;
                    }
                    array->Add(cr);
                }
                else
                    break;
                if (!array->IsGood())
                {
                    array->ResetState();
                    break;
                }
                fileW = FindNextString(fileW);
                if (mapA != NULL && *mapA != 0)
                    mapA = FindNextString(mapA);
                else if (mapW != NULL && *mapW != 0)
                    mapW = FindNextString(mapW);
            }
        }
        else
        {
            const char* fileA = ((char*)data) + data->pFiles;
            while (1) // double null terminated, does not handle empty strings (at the start)
            {
                if (*fileA == 0)
                {
                    ret = DoCopyMove(copy, CurDir, array, DoCopyMoveParam);
                    array = NULL; // released by DoCopyMove
                    break;
                }
                CCopyMoveRecord* cr;
                if (mapA != NULL)
                    cr = new CCopyMoveRecord(fileA, mapA);
                else
                    cr = new CCopyMoveRecord(fileA, mapW);
                if (cr != NULL)
                    array->Add(cr);
                else
                    break;
                if (!array->IsGood())
                {
                    array->ResetState();
                    break;
                }
                fileA = FindNextString(fileA);
                if (mapA != NULL && *mapA != 0)
                    mapA = FindNextString(mapA);
                else if (mapW != NULL && *mapW != 0)
                    mapW = FindNextString(mapW);
            }
        }
        if (array != NULL)
            DestroyCopyMoveData(array);
    }
    return ret;
}

BOOL CImpDropTarget::TryCopyOrMove(BOOL copy, IDataObject* pDataObject, UINT CF_FileMapA,
                                   UINT CF_FileMapW, BOOL cfFileMapA, BOOL cfFileMapW)
{
    CALL_STACK_MESSAGE2("CImpDropTarget::TryCopyOrMove(%d, , , , ,)", copy);

    FORMATETC formatEtc;
    formatEtc.cfFormat = CF_HDROP;
    formatEtc.ptd = NULL;
    formatEtc.dwAspect = DVASPECT_CONTENT;
    formatEtc.lindex = -1;
    formatEtc.tymed = TYMED_HGLOBAL;

    STGMEDIUM stgMedium;
    stgMedium.tymed = TYMED_HGLOBAL;
    stgMedium.hGlobal = NULL;
    stgMedium.pUnkForRelease = NULL;

    BOOL ret = FALSE;
    if (pDataObject->GetData(&formatEtc, &stgMedium) == S_OK)
    {
        if (stgMedium.tymed == TYMED_HGLOBAL && stgMedium.hGlobal != NULL)
        {
            DROPFILES* data = (DROPFILES*)HANDLES(GlobalLock(stgMedium.hGlobal));
            if (data != NULL)
            {
                if (cfFileMapA || cfFileMapW)
                {
                    formatEtc.cfFormat = (CLIPFORMAT)(cfFileMapA ? CF_FileMapA : CF_FileMapW);
                    formatEtc.ptd = NULL;
                    formatEtc.dwAspect = DVASPECT_CONTENT;
                    formatEtc.lindex = -1;
                    formatEtc.tymed = TYMED_HGLOBAL;

                    STGMEDIUM stgMediumMap;
                    stgMediumMap.tymed = TYMED_HGLOBAL;
                    stgMediumMap.hGlobal = NULL;
                    stgMediumMap.pUnkForRelease = NULL;

                    if (pDataObject->GetData(&formatEtc, &stgMediumMap) == S_OK)
                    {
                        if (stgMediumMap.tymed == TYMED_HGLOBAL && stgMediumMap.hGlobal != NULL)
                        {
                            void* map = HANDLES(GlobalLock(stgMediumMap.hGlobal));

                            if (map != NULL)
                            {
                                ret = ProcessClipboardData(copy, data,
                                                           (char*)(cfFileMapA ? map : NULL),
                                                           (wchar_t*)(cfFileMapA ? NULL : map));
                                HANDLES(GlobalUnlock(stgMediumMap.hGlobal));
                            }
                        }
                        ReleaseStgMedium(&stgMediumMap);
                    }
                }
                else
                    ret = ProcessClipboardData(copy, data, NULL, NULL);
                HANDLES(GlobalUnlock(stgMedium.hGlobal));
            }
        }
        ReleaseStgMedium(&stgMedium);
    }
    return ret;
}

// Decides whether a drag/drop IDataObject is a "simple" file-name selection
// that Salamander can consume directly: enumerates its formats, accepts
// CF_HDROP / FILENAMEMAP A+W, and detects the truncated Remote-Desktop format
// names (XP quirk) where GetData must not be called (it would copy files
// remotely and hang). When 'namesList' is given, the extracted paths are
// returned in it. Returns FALSE for complex/fake objects.
BOOL IsSimpleSelection(IDataObject* pDataObject, CDragDropOperData* namesList)
{
    CALL_STACK_MESSAGE1("IsSimpleSelection()");
    BOOL ret = FALSE;
    if (pDataObject != NULL && !IsFakeDataObject(pDataObject, NULL, NULL, 0)) // from an archive/FS it is not accepted this way
    {
        IEnumFORMATETC* enumFormat;
        if (pDataObject->EnumFormatEtc(DATADIR_GET, &enumFormat) == S_OK)
        {
            BOOL cfHDrop = FALSE;
            BOOL cfFileMapA = FALSE;
            BOOL cfFileMapW = FALSE;
            UINT CF_FileMapA = RegisterClipboardFormat(CFSTR_FILENAMEMAPA);
            UINT CF_FileMapW = RegisterClipboardFormat(CFSTR_FILENAMEMAPW);

            // If we detect truncated versions of format names, it's most likely Remote Desktop
            // and we must not call pDataObject->GetData(), because we would trigger copying
            // of files to our temp on the remote machine and we would be frozen during that time
            // From Windows Vista onwards the problem is fixed and names are no longer truncated, so this patch
            // only affects XP.
            BOOL cfRemoteDesktop1 = FALSE;
            BOOL cfRemoteDesktop2 = FALSE;
            BOOL cfRemoteDesktop3 = FALSE;
            UINT CF_RemoteDesktop1 = RegisterClipboardFormat("Preferred DropEf");
            UINT CF_RemoteDesktop2 = RegisterClipboardFormat("Shell Object Off");
            UINT CF_RemoteDesktop3 = RegisterClipboardFormat("Shell IDList Arr");

            FORMATETC formatEtc;
            enumFormat->Reset();
            while (enumFormat->Next(1, &formatEtc, NULL) == S_OK)
            {
                // debug only
                // char formatName[1000];
                // if (GetClipboardFormatName(formatEtc.cfFormat, formatName, 1000) == 0)
                //   formatName[0] = 0;
                // TRACE_I("formatEtc.cfFormat="<<formatEtc.cfFormat<<" tymed="<<formatEtc.tymed<<" name:"<<formatName);

                if (formatEtc.cfFormat == CF_FileMapA)
                    cfFileMapA = TRUE;
                if (formatEtc.cfFormat == CF_FileMapW)
                    cfFileMapW = TRUE;
                if (formatEtc.cfFormat == CF_HDROP)
                    cfHDrop = TRUE;
                if (formatEtc.cfFormat == CF_RemoteDesktop1)
                    cfRemoteDesktop1 = TRUE;
                if (formatEtc.cfFormat == CF_RemoteDesktop2)
                    cfRemoteDesktop2 = TRUE;
                if (formatEtc.cfFormat == CF_RemoteDesktop3)
                    cfRemoteDesktop3 = TRUE;
            }
            enumFormat->Release();

            BOOL remoteDesktop = cfRemoteDesktop1 && cfRemoteDesktop2 && cfRemoteDesktop3; // the data comes from Remote Desktop

            if (cfHDrop && !cfFileMapA && !cfFileMapW && !remoteDesktop) // no name mapping (we block the Recycle Bin)
            {
                FORMATETC formatEtc2;
                formatEtc2.cfFormat = CF_HDROP;
                formatEtc2.ptd = NULL;
                formatEtc2.dwAspect = DVASPECT_CONTENT;
                formatEtc2.lindex = -1;
                formatEtc2.tymed = TYMED_HGLOBAL;

                STGMEDIUM stgMedium;
                stgMedium.tymed = TYMED_HGLOBAL;
                stgMedium.hGlobal = NULL;
                stgMedium.pUnkForRelease = NULL;

                if (pDataObject->GetData(&formatEtc2, &stgMedium) == S_OK)
                {
                    if (stgMedium.tymed == TYMED_HGLOBAL && stgMedium.hGlobal != NULL)
                    {
                        DROPFILES* data = (DROPFILES*)HANDLES(GlobalLock(stgMedium.hGlobal));
                        if (data != NULL)
                        {
                            int prefixLen = -1;
                            wchar_t prefixBuf[MAX_PATH];
                            prefixBuf[0] = 0;
                            if (data->fWide)
                            {
                                char mulbyteName[MAX_PATH];
                                wchar_t* prefix = prefixBuf;
                                const wchar_t* fileW = (wchar_t*)(((char*)data) + data->pFiles);
                                while (1) // double null terminated, does not handle empty strings (at the start)
                                {
                                    if (*fileW == 0) // no more names, success!
                                    {
                                        if (namesList != NULL) // add to namesList the common path of all names
                                        {
                                            if (WideCharToMultiByte(CP_ACP, 0, prefix, prefixLen + 1, mulbyteName, MAX_PATH, NULL, NULL) == 0)
                                            {
                                                DWORD err = GetLastError();
                                                TRACE_E("IsSimpleSelection(): WideCharToMultiByte: " << GetErrorText(err));
                                                mulbyteName[0] = 0;
                                            }
                                            strcpy(namesList->SrcPath, mulbyteName);
                                            if (prefixLen < 3)
                                                SalPathAddBackslash(namesList->SrcPath, MAX_PATH);
                                        }
                                        ret = TRUE;
                                        break;
                                    }

                                    // test for common path of all contained names
                                    const wchar_t* s = fileW;
                                    const wchar_t* lastBackslash = NULL; // last backslash (except the one at the end of string)
                                    while (*s != 0)
                                    {
                                        if (*s == L'\\' && *(s + 1) != 0)
                                            lastBackslash = s;
                                        s++;
                                    }
                                    if (lastBackslash != NULL)
                                    {
                                        if (lastBackslash - fileW == prefixLen)
                                        {
                                            if (CompareStringW(LOCALE_USER_DEFAULT, NORM_IGNORECASE, fileW,
                                                               prefixLen, prefix, prefixLen) != CSTR_EQUAL)
                                            {
                                                ret = FALSE; // path change, error
                                                break;
                                            }
                                        }
                                        else
                                        {
                                            if (prefixLen == -1)
                                            {
                                                prefixLen = (int)(lastBackslash - fileW);
                                                if (prefixLen >= MAX_PATH)
                                                    prefixLen = MAX_PATH - 1;
                                                memmove(prefix, fileW, prefixLen * sizeof(wchar_t));
                                                prefix[prefixLen] = 0;
                                            }
                                            else
                                            {
                                                ret = FALSE; // path change, error
                                                break;
                                            }
                                        }

                                        if (namesList != NULL) // add to namesList current file or directory name
                                        {
                                            if (s > fileW && *(s - 1) == L'\\')
                                                s--; // optional trim of trailing backslash
                                            int len;
                                            if ((len = WideCharToMultiByte(CP_ACP, 0, lastBackslash + 1,
                                                                           (int)(s - (lastBackslash + 1)), mulbyteName,
                                                                           MAX_PATH, NULL, NULL)) == 0)
                                            {
                                                DWORD err = GetLastError();
                                                TRACE_E("IsSimpleSelection(): WideCharToMultiByte: " << GetErrorText(err));
                                                mulbyteName[0] = 0;
                                            }
                                            else
                                                mulbyteName[min(MAX_PATH - 1, len)] = 0;
                                            char* add = DupStr(mulbyteName);
                                            if (add != NULL)
                                            {
                                                namesList->Names.Add(add);
                                                if (!namesList->Names.IsGood())
                                                {
                                                    namesList->Names.ResetState();
                                                    free(add);
                                                    ret = FALSE; // insufficient memory for file/directory names, error
                                                    break;
                                                }
                                            }
                                            else
                                            {
                                                ret = FALSE; // insufficient memory for file/directory names, error
                                                break;
                                            }
                                        }
                                    }
                                    else
                                    {
                                        ret = FALSE; // not a full path, error
                                        break;
                                    }

                                    fileW = FindNextString(fileW);
                                }
                            }
                            else
                            {
                                char* prefix = (char*)prefixBuf;
                                const char* fileA = ((char*)data) + data->pFiles;
                                while (1) // double null terminated, does not handle empty strings (at the start)
                                {
                                    if (*fileA == 0) // no more names, success!
                                    {
                                        if (namesList != NULL) // add to namesList the common path of all names
                                        {
                                            strcpy(namesList->SrcPath, prefix);
                                            if (prefixLen < 3)
                                                SalPathAddBackslash(namesList->SrcPath, MAX_PATH);
                                        }
                                        ret = TRUE;
                                        break;
                                    }

                                    // test for common path of all contained names
                                    const char* s = fileA;
                                    const char* lastBackslash = NULL; // last backslash (except the one at the end of string)
                                    while (*s != 0)
                                    {
                                        if (*s == '\\' && *(s + 1) != 0)
                                            lastBackslash = s;
                                        s++;
                                    }
                                    if (lastBackslash != NULL)
                                    {
                                        if (lastBackslash - fileA == prefixLen)
                                        {
                                            if (StrICmpEx(fileA, prefixLen, prefix, prefixLen) != 0)
                                            {
                                                ret = FALSE; // path change, error
                                                break;
                                            }
                                        }
                                        else
                                        {
                                            if (prefixLen == -1)
                                            {
                                                prefixLen = (int)(lastBackslash - fileA);
                                                if (prefixLen >= MAX_PATH)
                                                    prefixLen = MAX_PATH - 1;
                                                memmove(prefix, fileA, prefixLen);
                                                prefix[prefixLen] = 0;
                                            }
                                            else
                                            {
                                                ret = FALSE; // path change, error
                                                break;
                                            }
                                        }

                                        if (namesList != NULL) // add to namesList current file or directory name
                                        {
                                            if (s > fileA && *(s - 1) == '\\')
                                                s--; // optional trim of trailing backslash
                                            char* add = (char*)malloc(s - (lastBackslash + 1) + 1);
                                            if (add != NULL)
                                            {
                                                memcpy(add, lastBackslash + 1, s - (lastBackslash + 1));
                                                add[s - (lastBackslash + 1)] = 0;
                                                namesList->Names.Add(add);
                                                if (!namesList->Names.IsGood())
                                                {
                                                    namesList->Names.ResetState();
                                                    free(add);
                                                    ret = FALSE; // insufficient memory for file/directory names, error
                                                    break;
                                                }
                                            }
                                            else
                                            {
                                                ret = FALSE; // insufficient memory for file/directory names, error
                                                break;
                                            }
                                        }
                                    }
                                    else
                                    {
                                        ret = FALSE; // not a full path, error
                                        break;
                                    }

                                    fileA = FindNextString(fileA);
                                }
                            }
                            HANDLES(GlobalUnlock(stgMedium.hGlobal));
                        }
                    }
                    ReleaseStgMedium(&stgMedium);
                }
            }
        }
    }
    return ret;
}

STDMETHODIMP CImpDropTarget::QueryInterface(REFIID refiid, void FAR* FAR* ppv)
{
    if (refiid == IID_IUnknown || refiid == IID_IDropTarget)
    {
        *ppv = this;
        AddRef();
        return NOERROR;
    }
    else
    {
        *ppv = NULL;
        return E_NOINTERFACE;
    }
}

STDMETHODIMP CImpDropTarget::DragEnter(IDataObject* pDataObject,
                                       DWORD grfKeyState,
                                       POINTL pt, DWORD* pdwEffect)
{
    CALL_STACK_MESSAGE2("CImpDropTarget::DragEnter(, 0x%X, ,)", grfKeyState);

    DWORD origEffect = *pdwEffect;
    DWORD origKeyState = grfKeyState;
    if (EnterLeaveDrop != NULL)
        EnterLeaveDrop(TRUE, EnterLeaveDropParam);
    RButton = (grfKeyState & MK_RBUTTON) && !(grfKeyState & MK_LBUTTON);

    if (OldDataObject != NULL)
        OldDataObject->Release();
    OldDataObject = pDataObject;
    OldDataObjectIsFake = IsFakeDataObject(OldDataObject, &OldDataObjectSrcType,
                                           OldDataObjectSrcFSPath, 2 * MAX_PATH);

    OldDataObjectIsSimple = -1; // unknown value
    OldDataObject->AddRef();

    if (ImageDragging)
        ImageDragEnter(pt.x, pt.y);
    if (GetCurDir != NULL)
    {
        BOOL tgtFile;
        int tgtType;
        const char* tgtPath = GetCurDir(pt, GetCurDirParam, pdwEffect, RButton, tgtFile,
                                        grfKeyState, tgtType, OldDataObjectSrcType);
        SetDirectory(tgtPath, 0, pt, NULL, OldDataObject, tgtFile, tgtType);
        if (TgtType != idtttWindows && TgtType != idtttFullPluginFSPath)
        { // if selection is not from one path (probably only possible in Find), we cannot copy/move to archive or FS
            OldDataObjectIsSimple = IsSimpleSelection(OldDataObject, NULL);
            if (!OldDataObjectIsSimple)
                SetDirectory(NULL, 0, pt, NULL, OldDataObject, FALSE, idtttWindows);
        }
    }

    if (CurDirDropTarget != NULL) // only idtttWindows
    {
        HRESULT res = CurDirDropTarget->DragEnter(pDataObject, grfKeyState, pt, pdwEffect);
        if (res != S_OK) // drop-target error - we report it as "none" drop-effect, because
        {                // other drop-targets in the panel can still work
            LastEffect = -1;
            *pdwEffect = DROPEFFECT_NONE;
            CurDirDropTarget->Release(); // cancel drop-target, so drag-over is not called on it
            CurDirDropTarget = NULL;
        }
        else
        {
            if (OldDataObjectIsFake)
            { // our data-object (may not be from this process): default is Copy (fake is in TEMP, on same disk it would default to Move, so we work around it this way)
                if ((origKeyState & MK_SHIFT) != 0 && (origKeyState & MK_CONTROL) == 0 &&
                    (origEffect & DROPEFFECT_MOVE) != 0)
                {
                    *pdwEffect = DROPEFFECT_MOVE;
                }
                else
                {
                    if ((origEffect & DROPEFFECT_COPY) != 0)
                        *pdwEffect = DROPEFFECT_COPY;
                    else
                    {
                        if ((origEffect & DROPEFFECT_MOVE) != 0)
                            *pdwEffect = DROPEFFECT_MOVE;
                        else // drop-target error
                        {
                            *pdwEffect = DROPEFFECT_NONE;
                            pdwEffect = NULL;
                            CurDirDropTarget->DragLeave();
                            CurDirDropTarget->Release(); // cancel drop-target, so drag-over is not called on it
                            CurDirDropTarget = NULL;
                        }
                    }
                }
            }
            LastEffect = (pdwEffect != NULL) ? *pdwEffect : -1;
        }
    }
    else
    {
        if (TgtType == idtttArchive || TgtType == idtttPluginFS ||
            TgtType == idtttArchiveOnWinPath || TgtType == idtttFullPluginFSPath)
        {
            DWORD allowedEffects = *pdwEffect;
            if ((origKeyState & MK_SHIFT) != 0 && (origKeyState & MK_CONTROL) == 0 &&
                (*pdwEffect & DROPEFFECT_MOVE) != 0) // user wants Move
            {
                *pdwEffect = DROPEFFECT_MOVE;
            }
            else
            {
                if ((origKeyState & MK_SHIFT) == 0 && (origKeyState & MK_CONTROL) != 0 &&
                    (*pdwEffect & DROPEFFECT_COPY) != 0) // user wants Copy
                {
                    *pdwEffect = DROPEFFECT_COPY;
                }
            }
            // determine the default drop effect
            if (TgtType == idtttFullPluginFSPath && OldDataObjectSrcType == 2 /* FS */ &&
                OldDataObjectSrcFSPath[0] != 0 && GetFSToFSDropEffect != NULL)
            { // FS to FS: find out from the plug-in which effect it prefers
                GetFSToFSDropEffect(OldDataObjectSrcFSPath, CurDir, allowedEffects, origKeyState,
                                    pdwEffect, GetFSToFSDropEffectParam);
                DragFromPluginFSEffectIsFromPlugin = TRUE;
            }
            else // from disk into an archive + from disk onto an FS: Copy has priority
            {
                if ((*pdwEffect & DROPEFFECT_COPY) != 0)
                    *pdwEffect = DROPEFFECT_COPY;
                else
                {
                    if ((*pdwEffect & DROPEFFECT_MOVE) != 0)
                        *pdwEffect = DROPEFFECT_MOVE;
                    else
                        *pdwEffect = DROPEFFECT_NONE; // drop-target error
                }
            }
            if (*pdwEffect == DROPEFFECT_NONE)
                pdwEffect = NULL; // drop-target error
            LastEffect = (pdwEffect != NULL) ? *pdwEffect : -1;
        }
        else
        {
            *pdwEffect = DROPEFFECT_NONE;
            LastEffect = -1;
        }
    }
    return S_OK;
}

STDMETHODIMP CImpDropTarget::DragOver(DWORD grfKeyState, POINTL pt,
                                      DWORD* pdwEffect)
{
    CALL_STACK_MESSAGE2("CImpDropTarget::DragOver(0x%X, ,)", grfKeyState);

    DWORD origEffect = *pdwEffect;
    DWORD origKeyState = grfKeyState;
    RButton = (grfKeyState & MK_RBUTTON) && !(grfKeyState & MK_LBUTTON);

    if (ImageDragging)
        ImageDragMove(pt.x, pt.y);

    if (GetCurDir != NULL)
    {
        BOOL tgtFile;
        int tgtType;
        const char* tgtPath = GetCurDir(pt, GetCurDirParam, pdwEffect, RButton, tgtFile,
                                        grfKeyState, tgtType, OldDataObjectSrcType);
        SetDirectory(tgtPath, grfKeyState, pt, pdwEffect, OldDataObject, tgtFile, tgtType);
        if (TgtType != idtttWindows && TgtType != idtttFullPluginFSPath)
        { // if selection is not from one path (probably only possible in Find), we cannot copy/move to archive or FS
            if (OldDataObjectIsSimple == -1)
                OldDataObjectIsSimple = IsSimpleSelection(OldDataObject, NULL);
            if (!OldDataObjectIsSimple)
                SetDirectory(NULL, grfKeyState, pt, pdwEffect, OldDataObject, FALSE, idtttWindows);
        }
    }
    if (CurDirDropTarget != NULL) // only idtttWindows
    {
        HRESULT res = CurDirDropTarget->DragOver(grfKeyState, pt, pdwEffect);
        if (res == S_OK && OldDataObjectIsFake)
        { // our data-object (may not be from this process): default is Copy (fake is in TEMP, on same disk it would default to Move, so we work around it this way)
            if ((origKeyState & MK_SHIFT) != 0 && (origKeyState & MK_CONTROL) == 0 &&
                (origEffect & DROPEFFECT_MOVE) != 0)
            {
                *pdwEffect = DROPEFFECT_MOVE;
            }
            else
            {
                if ((origEffect & DROPEFFECT_COPY) != 0)
                    *pdwEffect = DROPEFFECT_COPY;
                else
                {
                    if ((origEffect & DROPEFFECT_MOVE) != 0)
                        *pdwEffect = DROPEFFECT_MOVE;
                    else // drop-target error
                    {
                        *pdwEffect = DROPEFFECT_NONE;
                        pdwEffect = NULL;
                        CurDirDropTarget->DragLeave();
                        CurDirDropTarget->Release(); // cancel drop-target, so drag-over is not called on it
                        CurDirDropTarget = NULL;
                    }
                }
            }
        }
        LastEffect = (pdwEffect != NULL) ? *pdwEffect : -1;
        return res;
    }
    else
    {
        if (TgtType == idtttArchive || TgtType == idtttPluginFS ||
            TgtType == idtttArchiveOnWinPath || TgtType == idtttFullPluginFSPath)
        {
            DWORD allowedEffects = *pdwEffect;
            if ((origKeyState & MK_SHIFT) != 0 && (origKeyState & MK_CONTROL) == 0 &&
                (*pdwEffect & DROPEFFECT_MOVE) != 0) // user wants Move
            {
                *pdwEffect = DROPEFFECT_MOVE;
            }
            else
            {
                if ((origKeyState & MK_SHIFT) == 0 && (origKeyState & MK_CONTROL) != 0 &&
                    (*pdwEffect & DROPEFFECT_COPY) != 0) // user wants Copy
                {
                    *pdwEffect = DROPEFFECT_COPY;
                }
            }
            // determine the default drop effect
            if (TgtType == idtttFullPluginFSPath && OldDataObjectSrcType == 2 /* FS */ &&
                OldDataObjectSrcFSPath[0] != 0 && GetFSToFSDropEffect != NULL)
            { // FS to FS: find out from the plug-in which effect it prefers
                GetFSToFSDropEffect(OldDataObjectSrcFSPath, CurDir, allowedEffects,
                                    origKeyState, pdwEffect, GetFSToFSDropEffectParam);
                DragFromPluginFSEffectIsFromPlugin = TRUE;
            }
            else // from disk into an archive + from disk onto an FS: Copy has priority
            {
                if ((*pdwEffect & DROPEFFECT_COPY) != 0)
                    *pdwEffect = DROPEFFECT_COPY;
                else
                {
                    if ((*pdwEffect & DROPEFFECT_MOVE) != 0)
                        *pdwEffect = DROPEFFECT_MOVE;
                    else
                        *pdwEffect = DROPEFFECT_NONE; // drop-target error
                }
            }
            if (*pdwEffect == DROPEFFECT_NONE)
                pdwEffect = NULL; // drop-target error
            LastEffect = (pdwEffect != NULL) ? *pdwEffect : -1;
        }
        else
        {
            *pdwEffect = DROPEFFECT_NONE;
            LastEffect = -1;
        }
        return S_OK;
    }
}

STDMETHODIMP CImpDropTarget::DragLeave()
{
    CALL_STACK_MESSAGE1("CImpDropTarget::DragLeave()");

    if (ImageDragging)
        ImageDragLeave();
    if (EnterLeaveDrop != NULL)
        EnterLeaveDrop(FALSE, EnterLeaveDropParam);

    RButton = FALSE;
    if (OldDataObject != NULL)
    {
        OldDataObject->Release();
        OldDataObject = NULL;
        OldDataObjectIsFake = FALSE;
        OldDataObjectIsSimple = -1; // unknown value
        OldDataObjectSrcType = 0;
        OldDataObjectSrcFSPath[0] = 0;
    }

    HRESULT ret = S_OK;
    if (CurDirDropTarget != NULL)
    {
        ret = CurDirDropTarget->DragLeave();
        CurDirDropTarget->Release();
        CurDirDropTarget = NULL;
    }
    if (DropEnd != NULL)
        DropEnd(FALSE, FALSE, DropEndParam, FALSE, FALSE, TgtType);
    TgtType = idtttWindows;
    LastEffect = -1;
    return ret;
}

// IDropTarget::Drop for drops onto Salamander (panels, command line, desktop
// integration). Resolves the drop target under 'pt' via GetCurDir/SetDirectory,
// restricts effects to what the source offered, and then either forwards the
// drop to the underlying directory's own IDropTarget (drops from Explorer)
// or performs the internal copy/move with confirmation. Right-button drops and
// confirmed drops show the context menu to pick the effect; non-simple
// selections cannot target archives/plug-in filesystems. Image-drag visuals
// are torn down and DROPEFFECT_NONE is reported when nothing is acceptable.
STDMETHODIMP CImpDropTarget::Drop(IDataObject* pDataObject, DWORD grfKeyState,
                                  POINTL pt, DWORD* pdwEffect)
{
    CALL_STACK_MESSAGE2("CImpDropTarget::Drop(, 0x%X, ,)", grfKeyState);

    DWORD lastEffect = LastEffect;
    LastEffect = -1; // simplified invalidation (does not need to be before every return)

    if (pdwEffect == NULL)
    {
        DragLeave();
        return E_INVALIDARG;
    }

    DWORD origEffect = *pdwEffect;
    DWORD origKeyState = grfKeyState;

    if (ImageDragging)
        ImageDragLeave();
    if (EnterLeaveDrop != NULL)
        EnterLeaveDrop(FALSE, EnterLeaveDropParam);

    DWORD defEffect = -1;
    if (RButton || ConfirmDropEnable != NULL && *ConfirmDropEnable)
    {
        if (GetCurDir != NULL) // we must let pdwEffect be limited when dragging within panel
        {
            BOOL tgtFile;
            int tgtType;
            const char* tgtPath = GetCurDir(pt, GetCurDirParam, pdwEffect, RButton, tgtFile,
                                            grfKeyState, tgtType, OldDataObjectSrcType);
            SetDirectory(tgtPath, grfKeyState, pt, pdwEffect, OldDataObject, tgtFile, tgtType);
            if (TgtType != idtttWindows && TgtType != idtttFullPluginFSPath)
            { // if the selection is not from a single path (probably only a risk in Find), we cannot copy/move into an archive or an FS
                if (OldDataObjectIsSimple == -1)
                    OldDataObjectIsSimple = IsSimpleSelection(OldDataObject, NULL);
                if (!OldDataObjectIsSimple)
                {
                    SetDirectory(NULL, grfKeyState, pt, pdwEffect, OldDataObject, FALSE, idtttWindows);
                    *pdwEffect = DROPEFFECT_NONE;
                    return DragLeave();
                }
            }
        }
        defEffect = *pdwEffect;

        if (TgtType == idtttWindows)
        {
            if (OldDataObjectIsFake)
            {
                if ((origKeyState & MK_SHIFT) != 0 && (origKeyState & MK_CONTROL) == 0 &&
                    (origEffect & DROPEFFECT_MOVE) != 0)
                {
                    defEffect = DROPEFFECT_MOVE;
                }
                else
                {
                    if ((origEffect & DROPEFFECT_COPY) != 0)
                        defEffect = DROPEFFECT_COPY;
                    else
                    {
                        if ((origEffect & DROPEFFECT_MOVE) != 0)
                            defEffect = DROPEFFECT_MOVE;
                        else
                            defEffect = 0; // drop-target error
                    }
                }
            }
            else
            {
                if (CurDirDropTarget != NULL) // determining the default drop effect
                {
                    CurDirDropTarget->DragOver(grfKeyState, pt, &defEffect);
                }
                else
                    defEffect = 0;
            }
        }
        else
        {
            if (TgtType == idtttArchive || TgtType == idtttPluginFS ||
                TgtType == idtttArchiveOnWinPath || TgtType == idtttFullPluginFSPath)
            {
                defEffect = *pdwEffect;
                if ((origKeyState & MK_SHIFT) != 0 && (origKeyState & MK_CONTROL) == 0 &&
                    (defEffect & DROPEFFECT_MOVE) != 0) // user wants Move
                {
                    defEffect = DROPEFFECT_MOVE;
                }
                else
                {
                    if ((origKeyState & MK_SHIFT) == 0 && (origKeyState & MK_CONTROL) != 0 &&
                        (defEffect & DROPEFFECT_COPY) != 0) // user wants Copy
                    {
                        defEffect = DROPEFFECT_COPY;
                    }
                }
                // determine the default drop effect
                if (TgtType == idtttFullPluginFSPath && OldDataObjectSrcType == 2 /* FS */ &&
                    OldDataObjectSrcFSPath[0] != 0 && GetFSToFSDropEffect != NULL)
                { // FS to FS: find out from the plug-in which effect it prefers
                    GetFSToFSDropEffect(OldDataObjectSrcFSPath, CurDir, *pdwEffect,
                                        origKeyState, &defEffect, GetFSToFSDropEffectParam);
                    if (defEffect == DROPEFFECT_NONE)
                        defEffect = 0; // drop-target error
                    DragFromPluginFSEffectIsFromPlugin = TRUE;
                }
                else // from disk into an archive + from disk onto an FS: Copy has priority
                {
                    if ((defEffect & DROPEFFECT_COPY) != 0)
                        defEffect = DROPEFFECT_COPY;
                    else
                    {
                        if ((defEffect & DROPEFFECT_MOVE) != 0)
                            defEffect = DROPEFFECT_MOVE;
                        else
                            defEffect = DROPEFFECT_NONE; // should not happen (handled via: TgtType==idtttWindows + CurDirDropTarget==NULL)
                    }
                }
            }
            else
                defEffect = 0;
        }

        if (ConfirmDrop != NULL && !ConfirmDrop(*pdwEffect, defEffect, grfKeyState))
        {
            *pdwEffect = DROPEFFECT_NONE;
            return DragLeave();
        }
        *pdwEffect = defEffect;
        origEffect = *pdwEffect;

        if (CurDirDropTarget != NULL) // info about the key change (shift+control for other...), apparently unnecessary since W2K
        {
            CurDirDropTarget->DragOver(grfKeyState, pt, &defEffect);
            defEffect = *pdwEffect;
        }
    }

    if (OldDataObject != NULL)
    {
        OldDataObject->Release();
        OldDataObject = NULL;
        OldDataObjectIsFake = FALSE;
        OldDataObjectIsSimple = -1; // unknown value
        OldDataObjectSrcType = 0;
        OldDataObjectSrcFSPath[0] = 0;
    }

    int dataObjectSrcType;
    char dataObjectSrcFSPath[2 * MAX_PATH];
    BOOL isFake = IsFakeDataObject(pDataObject, &dataObjectSrcType, dataObjectSrcFSPath, 2 * MAX_PATH);
    BOOL tgtFile = TRUE; // is the operation target a file?
    CDragDropOperData* namesList = new CDragDropOperData;
    if (GetCurDir != NULL)
    {
        int tgtType;
        const char* tgtPath = GetCurDir(pt, GetCurDirParam, pdwEffect, RButton, tgtFile,
                                        grfKeyState, tgtType, dataObjectSrcType);
        SetDirectory(tgtPath, grfKeyState, pt, pdwEffect, pDataObject, tgtFile, tgtType);
        if (TgtType != idtttWindows && TgtType != idtttFullPluginFSPath &&
            !IsSimpleSelection(pDataObject, namesList))
        { // if the selection is not from a single path (probably only a risk in Find), we cannot copy/move into an archive or an FS
            SetDirectory(NULL, grfKeyState, pt, pdwEffect, pDataObject, FALSE, idtttWindows);
            if (DropEnd != NULL)
                DropEnd(FALSE, FALSE, DropEndParam, FALSE, FALSE, TgtType);
            if (namesList != NULL)
                delete namesList;
            return S_OK;
        }
    }

    BOOL operationDone = FALSE;
    HRESULT ret = E_UNEXPECTED;
    if (TgtType == idtttWindows)
    {
        // determine defEffect
        BOOL ownRutine = !tgtFile && !isFake && (UseOwnRutine == NULL || UseOwnRutine(pDataObject));
        if (ownRutine && defEffect == -1)
        {
            if (lastEffect != -1)
                defEffect = lastEffect;
            else
            {
                defEffect = *pdwEffect;
                if (CurDirDropTarget != NULL) // determining the default drop effect
                {
                    CurDirDropTarget->DragOver(grfKeyState, pt, &defEffect);
                }
                else
                    defEffect = 0;
            }
        }

        // we try to handle it ourselves
        defEffect &= DROPEFFECT_COPY | DROPEFFECT_MOVE;
        if (ownRutine &&
            (defEffect == DROPEFFECT_COPY || defEffect == DROPEFFECT_MOVE) &&
            pDataObject != NULL && DoCopyMove != NULL)
        { // will we be able to perform the operation ourselves?
            IEnumFORMATETC* enumFormat;
            if (pDataObject->EnumFormatEtc(DATADIR_GET, &enumFormat) == S_OK)
            {
                BOOL cfHDrop = FALSE;
                BOOL cfFileMapA = FALSE;
                BOOL cfFileMapW = FALSE;
                UINT CF_FileMapA = RegisterClipboardFormat(CFSTR_FILENAMEMAPA);
                UINT CF_FileMapW = RegisterClipboardFormat(CFSTR_FILENAMEMAPW);

                FORMATETC formatEtc;
                enumFormat->Reset();
                while (enumFormat->Next(1, &formatEtc, NULL) == S_OK)
                {
                    if (formatEtc.cfFormat == CF_FileMapA)
                        cfFileMapA = TRUE;
                    if (formatEtc.cfFormat == CF_FileMapW)
                        cfFileMapW = TRUE;
                    if (formatEtc.cfFormat == CF_HDROP)
                        cfHDrop = TRUE;
                }
                enumFormat->Release();

                if (cfHDrop &&
                    TryCopyOrMove(defEffect == DROPEFFECT_COPY, pDataObject, CF_FileMapA,
                                  CF_FileMapW, cfFileMapA, cfFileMapW))
                {
                    if (CurDirDropTarget != NULL)
                    {
                        CurDirDropTarget->DragLeave();
                        CurDirDropTarget->Release();
                        CurDirDropTarget = NULL;
                        operationDone = TRUE;
                        ret = S_OK;
                    }
                }
            }
        }

        // if it's a "fake" directory (unpack from archive, copy/move from FS), we process it here
        if (!operationDone && isFake && CurDir[0] != 0)
        {
            // determine default drop effect - our data-object (may not be from this process): default is
            // Copy (fake is in TEMP, on same disk it would default to Move, so we work around it this way)
            if ((origKeyState & MK_SHIFT) != 0 && (origKeyState & MK_CONTROL) == 0 &&
                (origEffect & DROPEFFECT_MOVE) != 0)
            {
                *pdwEffect = DROPEFFECT_MOVE;
            }
            else
            {
                if ((origEffect & DROPEFFECT_COPY) != 0)
                    *pdwEffect = DROPEFFECT_COPY;
                else
                {
                    if ((origEffect & DROPEFFECT_MOVE) != 0)
                        *pdwEffect = DROPEFFECT_MOVE;
                    else
                        *pdwEffect = DROPEFFECT_NONE; // drop-target error
                }
            }

            if (*pdwEffect == DROPEFFECT_COPY || *pdwEffect == DROPEFFECT_MOVE)
            {
                BOOL success = FALSE;
                if (SalShExtSharedMemView != NULL)
                {
                    WaitForSingleObject(SalShExtSharedMemMutex, INFINITE);
                    if (SalShExtSharedMemView->DoDragDropFromSalamander)
                    {
                        // The shared-memory target is an operation identity and must never be published truncated.
                        if (SUCCEEDED(StringCchCopyA(SalShExtSharedMemView->TargetPath, MAX_PATH, CurDir)))
                        {
                            SalShExtSharedMemView->DropDone = TRUE;
                            SalShExtSharedMemView->PasteDone = FALSE;
                            SalShExtSharedMemView->Operation = *pdwEffect == DROPEFFECT_COPY ? SALSHEXT_COPY : SALSHEXT_MOVE;
                            success = TRUE;
                        }
                    }
                    ReleaseMutex(SalShExtSharedMemMutex);
                }
                if (success && CurDirDropTarget != NULL)
                {
                    CurDirDropTarget->DragLeave();
                    CurDirDropTarget->Release();
                    CurDirDropTarget = NULL;
                    operationDone = TRUE;
                    ret = S_OK;
                }
            }
        }

        // we cannot handle it ourselves, we let the system do it
        if (!operationDone && CurDirDropTarget != NULL)
        {
            ret = CurDirDropTarget->Drop(pDataObject, grfKeyState, pt, pdwEffect);
            CurDirDropTarget->Release();
            CurDirDropTarget = NULL;
        }
    }
    else // archives and FS
    {
        if (TgtType == idtttArchive || TgtType == idtttPluginFS ||
            TgtType == idtttArchiveOnWinPath || TgtType == idtttFullPluginFSPath)
        {
            DWORD allowedEffects = *pdwEffect;
            if ((origKeyState & MK_SHIFT) != 0 && (origKeyState & MK_CONTROL) == 0 &&
                (*pdwEffect & DROPEFFECT_MOVE) != 0) // user wants Move
            {
                *pdwEffect = DROPEFFECT_MOVE;
            }
            else
            {
                if ((origKeyState & MK_SHIFT) == 0 && (origKeyState & MK_CONTROL) != 0 &&
                    (*pdwEffect & DROPEFFECT_COPY) != 0) // user wants Copy
                {
                    *pdwEffect = DROPEFFECT_COPY;
                }
            }
            // determine the default drop effect
            if (TgtType == idtttFullPluginFSPath && dataObjectSrcType == 2 /* FS */ &&
                dataObjectSrcFSPath[0] != 0 && GetFSToFSDropEffect != NULL)
            { // FS to FS: find out from the plug-in which effect it prefers
                GetFSToFSDropEffect(dataObjectSrcFSPath, CurDir, allowedEffects,
                                    origKeyState, pdwEffect, GetFSToFSDropEffectParam);
                DragFromPluginFSEffectIsFromPlugin = TRUE;
            }
            else // from disk into an archive + from disk onto an FS: Copy has priority
            {
                if ((*pdwEffect & DROPEFFECT_COPY) != 0)
                    *pdwEffect = DROPEFFECT_COPY;
                else
                {
                    if ((*pdwEffect & DROPEFFECT_MOVE) != 0)
                        *pdwEffect = DROPEFFECT_MOVE;
                    else
                        *pdwEffect = DROPEFFECT_NONE; // should not happen (handled via: TgtType==idtttWindows + CurDirDropTarget==NULL)
                }
            }

            if (*pdwEffect != DROPEFFECT_NONE)
            {
                if (TgtType == idtttFullPluginFSPath) // drag&drop from FS to FS
                {
                    if (isFake && dataObjectSrcType == 2 /* FS */ && CurDir[0] != 0 &&      // "always true"
                        (*pdwEffect == DROPEFFECT_COPY || *pdwEffect == DROPEFFECT_MOVE) && // "always true"
                        SalShExtSharedMemView != NULL)
                    {
                        WaitForSingleObject(SalShExtSharedMemMutex, INFINITE);
                        if (SalShExtSharedMemView->DoDragDropFromSalamander)
                        {
                            // The shared-memory target is an operation identity and must never be published truncated.
                            if (SUCCEEDED(StringCchCopyA(SalShExtSharedMemView->TargetPath, 2 * MAX_PATH, CurDir)))
                            {
                                SalShExtSharedMemView->DropDone = TRUE;
                                SalShExtSharedMemView->PasteDone = FALSE;
                                SalShExtSharedMemView->Operation = *pdwEffect == DROPEFFECT_COPY ? SALSHEXT_COPY : SALSHEXT_MOVE;
                            }
                        }
                        ReleaseMutex(SalShExtSharedMemMutex);
                    }
                }
                else // TgtType: idtttArchive, idtttArchiveOnWinPath, idtttPluginFS
                {
                    if (DoDragDropOper != NULL && (*pdwEffect == DROPEFFECT_COPY || *pdwEffect == DROPEFFECT_MOVE) &&
                        namesList != NULL)
                    {
                        DoDragDropOper(*pdwEffect == DROPEFFECT_COPY, TgtType == idtttArchive || TgtType == idtttArchiveOnWinPath,
                                       TgtType == idtttArchiveOnWinPath ? CurDir : NULL,
                                       TgtType == idtttArchiveOnWinPath ? "" : CurDir, namesList, DoDragDropOperParam);
                        namesList = NULL; // DoDragDropOper will deallocate it, we won't do it here anymore
                    }
                }
                ret = S_OK;
            }
        }
    }

    if (DropEnd != NULL) // parameters 'operationDone' and 'isFake' are ignored in DropEnd for TgtType != idtttWindows
        DropEnd(TRUE, (*pdwEffect == DROPEFFECT_LINK), DropEndParam, operationDone, isFake, TgtType);
    TgtType = idtttWindows;
    if (namesList != NULL)
        delete namesList;
    return ret;
}

//*****************************************************************************
//
// CImpIDropSource
//

STDMETHODIMP CImpIDropSource::QueryInterface(REFIID refiid, void FAR* FAR* ppv)
{
    if (refiid == IID_IUnknown || refiid == IID_IDropSource)
    {
        *ppv = this;
        AddRef();
        return NOERROR;
    }
    else
    {
        *ppv = NULL;
        return E_NOINTERFACE;
    }
}

//*****************************************************************************
//
// InitializeShellib
//

BOOL InitializeShellib()
{
    CALL_STACK_MESSAGE1("InitializeShellib()");

    // OLE is now initialized directly in WinMainBody, because we attach SPY to it
    //  if (OleInitialize(NULL) != S_OK) // CoInitialize is no longer enough; for example, window registration for drag&drop then does not work
    //  {
    //    TRACE_E("Error in OleInitialize.");
    //    return FALSE;
    //  }
    if (ExecuteAssociationTlsIndex == TLS_OUT_OF_INDEXES)
        ExecuteAssociationTlsIndex = HANDLES(TlsAlloc());
    return TRUE;
}

//*****************************************************************************
//
// ReleaseShellib
//

void ReleaseShellib()
{
    __try
    {
        if (ExecuteAssociationTlsIndex != TLS_OUT_OF_INDEXES)
        {
            HANDLES(TlsFree(ExecuteAssociationTlsIndex));
            ExecuteAssociationTlsIndex = TLS_OUT_OF_INDEXES;
        }
        OleFlushClipboard(); // hand the system the data from the IDataObject we left on the clipboard (this IDataObject is released by that)
        // OLE is now uninitialized directly in WinMainBody (SPY)
        //    OleUninitialize();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        OCUExceptionHasOccured++;
    }
}

//*****************************************************************************
//
// GetItemIdListForFileName
//

LPITEMIDLIST GetItemIdListForFileName(LPSHELLFOLDER folder, const char* fileName,
                                      BOOL addUNCPrefix = FALSE, BOOL useEnumForPIDLs = FALSE,
                                      const char* enumNamePrefix = NULL)
{
    CALL_STACK_MESSAGE4("GetItemIdListForFileName(, %s, %d, %d,)", fileName, addUNCPrefix, useEnumForPIDLs);

    // if we're looking for a name ending with space/dot, we have no choice but to search slowly
    // using enumeration of the entire folder
    if (!useEnumForPIDLs && enumNamePrefix != NULL && !addUNCPrefix)
    {
        int len = (int)strlen(fileName);
        if (len > 0 && (fileName[len - 1] <= ' ' || fileName[len - 1] == '.'))
            useEnumForPIDLs = TRUE;
    }
    if (useEnumForPIDLs) // slower variant, unfortunately necessary for getting PIDL of share on server
    {
        LPITEMIDLIST foundPidl = NULL;
        LPENUMIDLIST enumIDList;
        if (SUCCEEDED(folder->EnumObjects(NULL, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN,
                                          &enumIDList)))
        {
            ULONG celt;
            LPITEMIDLIST idList;
            STRRET str;
            enumIDList->Reset();
            IMalloc* alloc;
            if (SUCCEEDED(CoGetMalloc(1, &alloc)))
            {
                int enumNamePrefixLen = enumNamePrefix == NULL ? 0 : (int)strlen(enumNamePrefix);
                if (enumNamePrefixLen > 0 && enumNamePrefix[enumNamePrefixLen - 1] == '\\')
                    enumNamePrefixLen--;
                while (1)
                {
                    if (enumIDList->Next(1, &idList, &celt) == NOERROR)
                    {
                        if (folder->GetDisplayNameOf(idList, SHGDN_FORPARSING, &str) == NOERROR)
                        {
                            char buf[MAX_PATH];
                            char* name;
                            switch (str.uType)
                            {
                            case STRRET_CSTR:
                                name = str.cStr;
                                break;
                            case STRRET_OFFSET:
                                name = (char*)idList + str.uOffset;
                                break;
                            case STRRET_WSTR:
                            {
                                WideCharToMultiByte(CP_ACP, 0, str.pOleStr, -1, buf, MAX_PATH, NULL, NULL);
                                buf[MAX_PATH - 1] = 0;
                                name = buf;
                                if (alloc->DidAlloc(str.pOleStr) == 1)
                                    alloc->Free(str.pOleStr);
                                break;
                            }
                            default:
                                name = NULL;
                            }

                            if (name != NULL)
                            {
                                if (*(name + strlen(name) - 1) == '\\')
                                    *(name + strlen(name) - 1) = 0;
                                if (enumNamePrefix != NULL && StrNICmp(name, enumNamePrefix, enumNamePrefixLen) == 0 &&
                                        name[enumNamePrefixLen] == '\\' && StrICmp(name + enumNamePrefixLen + 1, fileName) == 0 ||
                                    enumNamePrefix == NULL && StrICmp(name, fileName) == 0) // we have the share we are looking for
                                {
                                    foundPidl = idList;
                                    break; // pidl found (obtained)
                                }
                            }
                        }
                        if (alloc->DidAlloc(idList) == 1)
                            alloc->Free(idList);
                    }
                    else
                        break;
                }
                alloc->Release();
            }
            enumIDList->Release();
        }
        if (foundPidl != NULL)
            return foundPidl;
        else
            TRACE_E("GetItemIdListForFileName(): unable to find PIDL usign enumeration, trying to get it using ParseDisplayName...");
    }

    OLECHAR olePath[2 * MAX_PATH]; // 2x for UTF-8 encoded paths
    if (addUNCPrefix)
        olePath[0] = olePath[1] = L'\\';
    MultiByteToWideChar(CP_UTF8, 0, fileName, -1, olePath + (addUNCPrefix ? 2 : 0),
                        2 * MAX_PATH - (addUNCPrefix ? 2 : 0));
    olePath[2 * MAX_PATH - 1] = 0;

    LPITEMIDLIST pidl;
    ULONG chEaten;
    HRESULT ret;
    if (SUCCEEDED((ret = folder->ParseDisplayName(NULL, NULL, olePath, &chEaten,
                                                  &pidl, NULL))))
    {
        return pidl;
    }
    else
    {
        TRACE_E("ParseDisplayName error: 0x" << std::hex << ret << std::dec);
        return NULL;
    }
}

//*****************************************************************************
//
// DestroyItemIdList
//

void DestroyItemIdList(ITEMIDLIST** list, int itemsInList)
{
    CALL_STACK_MESSAGE2("DestroyItemIdList(, %d)", itemsInList);
    IMalloc* alloc;
    if (SUCCEEDED(CoGetMalloc(1, &alloc)))
    {
        int i;
        for (i = 0; i < itemsInList; i++)
        {
            if (list[i] != NULL && alloc->DidAlloc(list[i]) == 1)
            {
                alloc->Free(list[i]);
            }
        }
        alloc->Free(list);
        alloc->Release();
    }
}

//*****************************************************************************
//
// CreateItemIdList
//

ITEMIDLIST** CreateItemIdList(LPSHELLFOLDER folder, int files,
                              CEnumFileNamesFunction nextFile, void* param,
                              UINT& itemsInList, BOOL addUNCPrefix = FALSE,
                              BOOL useEnumForPIDLs = FALSE, const char* enumNamePrefix = NULL,
                              BOOL namesMustBeValid = FALSE)
{
    CALL_STACK_MESSAGE5("CreateItemIdList(, %d, , , , %d, %d, , %d)",
                        files, addUNCPrefix, useEnumForPIDLs, namesMustBeValid);
    if (files <= 0)
        return NULL;

    ITEMIDLIST** list = NULL;
    IMalloc* alloc;
    if (SUCCEEDED(CoGetMalloc(1, &alloc)))
    {
        list = (ITEMIDLIST**)alloc->Alloc(sizeof(ITEMIDLIST*) * files);
        alloc->Release();
    }
    if (list == NULL)
    {
        TRACE_E(LOW_MEMORY);
        return NULL;
    }
    memset(list, 0, sizeof(ITEMIDLIST*) * files);

    ITEMIDLIST* pidl = NULL;
    int i;
    for (i = 0; i < files; i++)
    {
        const char* fileName = nextFile(i, param);
        // e.g. for getting a functional data-object it's necessary that contained names are valid,
        // drag&drop of invalid name means operation on name with silently trimmed spaces/dots
        // at the end (instead of "a   " it takes "a"), we definitely don't want that
        if (namesMustBeValid && FileNameIsInvalid(fileName, FALSE))
        {
            TRACE_I("CreateItemIdList: unable to create IdList becuase of invalid name: \"" << fileName << "\"");
            pidl = NULL;
            break;
        }
        pidl = (ITEMIDLIST*)GetItemIdListForFileName(folder, fileName, addUNCPrefix, useEnumForPIDLs, enumNamePrefix);
        if (pidl != NULL)
            list[i] = pidl;
        else
            break; // some error
    }

    if (pidl == NULL)
    {
        DestroyItemIdList(list, files);
        itemsInList = 0;
        return NULL;
    }
    else
    {
        itemsInList = files;
        return list;
    }
}

//*****************************************************************************
//
// GetShellFolder
//

// Binds 'dir' to its shell namespace folder: returns the IShellFolder
// interface and full PIDL. Chooses the namespace root by path shape
// (ComputerFolder for drive paths, NetworkFolder for UNC), parses the display
// name into a PIDL relative to that root, and combines them. Bails out early
// on paths with components ending in spaces/dots, which the shell would
// silently trim to a different path. Returns FALSE when binding fails.
BOOL GetShellFolder(const char* dir, IShellFolder*& shellFolderObj, LPITEMIDLIST& pidlFolder)
{
    CALL_STACK_MESSAGE2("GetShellFolder(%s, ,)", dir);
    shellFolderObj = NULL;
    pidlFolder = NULL;
    HRESULT ret;
    LPSHELLFOLDER desktop;
    // if path contains components ending with spaces/dots, shell won't return
    // folder for the requested path, but for path created by trimming these
    // spaces/dots, so we better bail out early...
    if (PathContainsValidComponents((char*)dir, FALSE))
    {
        if (SUCCEEDED((ret = SHGetDesktopFolder(&desktop))))
        {
            BOOL isComputerFolder;
            const KNOWNFOLDERID* rootFolder;
            if (dir[0] != '\\')
            {
                rootFolder = &FOLDERID_ComputerFolder; // normal path
                isComputerFolder = TRUE;
            }
            else
            {
                rootFolder = &FOLDERID_NetworkFolder; // UNC - network resources
                isComputerFolder = FALSE;
            }
            LPITEMIDLIST rootFolderID;
            // The shell-folder resolver needs a namespace PIDL, which Known Folders provides without a CSIDL lookup.
            if (SUCCEEDED((ret = SHGetKnownFolderIDList(*rootFolder, KF_FLAG_DEFAULT, NULL, &rootFolderID))))
            {
                if (SUCCEEDED((ret = desktop->BindToObject(rootFolderID, NULL,
                                                           IID_IShellFolder,
                                                           (LPVOID*)&shellFolderObj))))
                {
                    char root[MAX_PATH];
                    GetRootPath(root, dir);
                    if (strlen(root) < strlen(dir)) // it's not a root path
                    {
                        strcpy(root, dir);
                        char* name = root + strlen(root);
                        if (*--name == '\\')
                            *name = 0;
                        else
                            name++;
                        while (*--name != '\\')
                            ;
                        char c = *++name;
                        *name = 0;
                        LPITEMIDLIST pidlUpperDir = GetItemIdListForFileName(shellFolderObj, root);
                        LPSHELLFOLDER folder2;
                        if (pidlUpperDir != NULL &&
                            SUCCEEDED((ret = shellFolderObj->BindToObject(pidlUpperDir, NULL,
                                                                          IID_IShellFolder, (LPVOID*)&folder2))))
                        {
                            shellFolderObj->Release();
                            shellFolderObj = folder2;
                            *name = c;
                            dir = name;
                        }
                        else
                            TRACE_E("BindToObject error: 0x" << std::hex << ret << std::dec); // dir remains unchanged
                        IMalloc* alloc;
                        if (pidlUpperDir != NULL && SUCCEEDED(CoGetMalloc(1, &alloc)))
                        {
                            if (alloc->DidAlloc(pidlUpperDir) == 1)
                                alloc->Free(pidlUpperDir);
                            alloc->Release();
                        }
                    }
                    else
                    {
                        if (isComputerFolder)
                        {
                            LPENUMIDLIST enumIDList;
                            if (SUCCEEDED((ret = shellFolderObj->EnumObjects(NULL, SHCONTF_FOLDERS | SHCONTF_INCLUDEHIDDEN,
                                                                             &enumIDList))))
                            {
                                ULONG celt;
                                LPITEMIDLIST idList;
                                STRRET str;
                                enumIDList->Reset();
                                IMalloc* alloc;
                                if (SUCCEEDED(CoGetMalloc(1, &alloc)))
                                {
                                    while (1)
                                    {
                                        ret = enumIDList->Next(1, &idList, &celt);
                                        if (ret == NOERROR)
                                        {
                                            ret = shellFolderObj->GetDisplayNameOf(idList, SHGDN_FORPARSING, &str);
                                            if (ret == NOERROR)
                                            {
                                                char buf[MAX_PATH];
                                                char* name;
                                                switch (str.uType)
                                                {
                                                case STRRET_CSTR:
                                                    name = str.cStr;
                                                    break;
                                                case STRRET_OFFSET:
                                                    name = (char*)idList + str.uOffset;
                                                    break;
                                                case STRRET_WSTR:
                                                {
                                                    WideCharToMultiByte(CP_ACP, 0, str.pOleStr, -1, buf, MAX_PATH, NULL, NULL);
                                                    buf[MAX_PATH - 1] = 0;
                                                    name = buf;
                                                    if (alloc->DidAlloc(str.pOleStr) == 1)
                                                        alloc->Free(str.pOleStr);
                                                    break;
                                                }
                                                default:
                                                    name = NULL;
                                                }

                                                if (name != NULL)
                                                {
                                                    if (strlen(name) <= 3 && StrNICmp(name, root, 2) == 0) // name = "c:" or "c:\"
                                                    {
                                                        pidlFolder = idList;
                                                        break; // pidl found (obtained)
                                                    }
                                                }
                                            }
                                            if (alloc->DidAlloc(idList) == 1)
                                                alloc->Free(idList);
                                        }
                                        else
                                            break;
                                    }
                                    alloc->Release();
                                }
                                enumIDList->Release();
                            }
                        }
                        else
                        {
                            if (!isComputerFolder) // we must get complex pidl, otherwise mapping doesn't work
                            {
                                *(root + strlen(root) - 1) = 0;
                                dir = root;
                                char* s = root + 2;
                                if (*s == 0) // network path "\\\\" (network root)
                                {
                                    shellFolderObj->Release();
                                    shellFolderObj = desktop;
                                    desktop = NULL;
                                    pidlFolder = rootFolderID;
                                    rootFolderID = NULL;
                                }
                                else
                                {
                                    BOOL setWait = (GetCursor() != LoadCursor(NULL, IDC_WAIT)); // already waiting?
                                    HCURSOR oldCur;
                                    if (setWait)
                                        oldCur = SetCursor(LoadCursor(NULL, IDC_WAIT));

                                    while (*s != 0 && *s != '\\')
                                        s++;
                                    BOOL dirIsOnlyServer = *s == 0;
                                    *s = 0;
                                    LPITEMIDLIST pidl = GetItemIdListForFileName(shellFolderObj, root);
                                    if (dirIsOnlyServer) // network path "\\\\server" (server on network)
                                    {
                                        pidlFolder = pidl;
                                        pidl = NULL;
                                    }
                                    else
                                    {
                                        *s = '\\';
                                        LPSHELLFOLDER folder2;
                                        if (pidl != NULL &&
                                            SUCCEEDED((ret = shellFolderObj->BindToObject(pidl, NULL,
                                                                                          IID_IShellFolder, (LPVOID*)&folder2))))
                                        {
                                            LPENUMIDLIST enumIDList;
                                            if (SUCCEEDED((ret = folder2->EnumObjects(NULL, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN,
                                                                                      &enumIDList))))
                                            {
                                                ULONG celt;
                                                LPITEMIDLIST idList;
                                                STRRET str;
                                                enumIDList->Reset();
                                                IMalloc* alloc;
                                                if (SUCCEEDED(CoGetMalloc(1, &alloc)))
                                                {
                                                    while (1)
                                                    {
                                                        ret = enumIDList->Next(1, &idList, &celt);
                                                        if (ret == NOERROR)
                                                        {
                                                            ret = folder2->GetDisplayNameOf(idList, SHGDN_FORPARSING, &str);
                                                            if (ret == NOERROR)
                                                            {
                                                                char buf[MAX_PATH];
                                                                char* name;
                                                                switch (str.uType)
                                                                {
                                                                case STRRET_CSTR:
                                                                    name = str.cStr;
                                                                    break;
                                                                case STRRET_OFFSET:
                                                                    name = (char*)idList + str.uOffset;
                                                                    break;
                                                                case STRRET_WSTR:
                                                                {
                                                                    WideCharToMultiByte(CP_ACP, 0, str.pOleStr, -1, buf, MAX_PATH, NULL, NULL);
                                                                    buf[MAX_PATH - 1] = 0;
                                                                    name = buf;
                                                                    if (alloc->DidAlloc(str.pOleStr) == 1)
                                                                        alloc->Free(str.pOleStr);
                                                                    break;
                                                                }
                                                                default:
                                                                    name = NULL;
                                                                }

                                                                if (name != NULL)
                                                                {
                                                                    if (*(name + strlen(name) - 1) == '\\')
                                                                        *(name + strlen(name) - 1) = 0;
                                                                    if (StrICmp(name, root) == 0)
                                                                    {
                                                                        pidlFolder = idList;
                                                                        LPSHELLFOLDER swap = shellFolderObj;
                                                                        shellFolderObj = folder2;
                                                                        folder2 = swap;
                                                                        break; // pidl found (obtained)
                                                                    }
                                                                }
                                                            }
                                                            if (alloc->DidAlloc(idList) == 1)
                                                                alloc->Free(idList);
                                                        }
                                                        else
                                                            break;
                                                    }
                                                    alloc->Release();
                                                }
                                                enumIDList->Release();
                                            }
                                            folder2->Release();
                                        }
                                    }
                                    IMalloc* alloc;
                                    if (pidl != NULL && SUCCEEDED(CoGetMalloc(1, &alloc)))
                                    {
                                        if (alloc->DidAlloc(pidl) == 1)
                                            alloc->Free(pidl);
                                        alloc->Release();
                                    }
                                    if (setWait)
                                        SetCursor(oldCur);
                                }
                            }
                        }
                    }
                    if (pidlFolder == NULL)
                        pidlFolder = GetItemIdListForFileName(shellFolderObj, dir);

                    // shellFolderObj + pidlFolder  -> dohromady "dir" folder
                }
                else
                    TRACE_E("BindToObject error: 0x" << std::hex << ret << std::dec);
                if (rootFolderID != NULL)
                    CoTaskMemFree(rootFolderID);
            }
            else
                TRACE_E("SHGetSpecialFolderLocation error: 0x" << std::hex << ret << std::dec);
            if (desktop != NULL)
                desktop->Release();
        }
        else
            TRACE_E("SHGetDesktopFolder error: 0x" << std::hex << ret << std::dec);
    }
    else
        TRACE_I("GetShellFolder: unable to get folder for path containing invalid components: \"" << dir << "\"");
    if (shellFolderObj != NULL && pidlFolder != NULL)
        return TRUE;
    else
    {
        if (shellFolderObj != NULL)
            shellFolderObj->Release();
        if (pidlFolder != NULL)
        {
            IMalloc* alloc;
            if (SUCCEEDED(CoGetMalloc(1, &alloc)))
            {
                if (alloc->DidAlloc(pidlFolder) == 1)
                    alloc->Free(pidlFolder);
                alloc->Release();
            }
        }
        return FALSE;
    }
}

//*****************************************************************************
//
// CreateIDataObject
//

IDataObject* CreateIDataObjectAux(HWND hOwnerWindow, const char* rootDir, int files,
                                  CEnumFileNamesFunction nextFile, void* param)
{
    CALL_STACK_MESSAGE3("CreateIDataObjectAux(, %s, %d, ,)", rootDir, files);

    IDataObject* dataObj = NULL;
    IShellFolder* shellFolderObj;
    LPITEMIDLIST pidlFolder;
    if (GetShellFolder(rootDir, shellFolderObj, pidlFolder))
    {
        HRESULT ret;
        LPSHELLFOLDER folder;
        if (SUCCEEDED((ret = shellFolderObj->BindToObject(pidlFolder, NULL,
                                                          IID_IShellFolder, (LPVOID*)&folder))))
        {
            UINT itemsInList;
            ITEMIDLIST** list;

            list = CreateItemIdList(folder, files, nextFile, param, itemsInList, FALSE, FALSE, NULL, TRUE);
            if (list != NULL)
            {
                if (!SUCCEEDED((ret = folder->GetUIObjectOf(hOwnerWindow, itemsInList, (LPCITEMIDLIST*)list,
                                                            IID_IDataObject, NULL,
                                                            (LPVOID*)&dataObj))))
                {
                    TRACE_E("GetUIObjectOf error: 0x" << std::hex << ret << std::dec);
                }
                DestroyItemIdList(list, itemsInList);
            }
            folder->Release();
        }
        else
            TRACE_E("BindToObject error: 0x" << std::hex << ret << std::dec);

        IMalloc* alloc;
        if (pidlFolder != NULL && SUCCEEDED(CoGetMalloc(1, &alloc)))
        {
            if (alloc->DidAlloc(pidlFolder) == 1)
                alloc->Free(pidlFolder);
            alloc->Release();
        }
        shellFolderObj->Release();
    }
    return dataObj;
}

IDataObject* CreateIDataObject(HWND hOwnerWindow, const char* rootDir, int files,
                               CEnumFileNamesFunction nextFile, void* param)
{
    __try
    {
        return CreateIDataObjectAux(hOwnerWindow, rootDir, files, nextFile, param);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        SHLExceptionHasOccured++;
    }
    return NULL; // error
}

//*****************************************************************************
//
// CreateIContextMenu2
//

IContextMenu2* CreateIContextMenu2Aux(HWND hOwnerWindow, const char* rootDir, int files,
                                      CEnumFileNamesFunction nextFile, void* param)
{
    CALL_STACK_MESSAGE3("CreateIContextMenu2Aux(, %s, %d, ,)", rootDir, files);
    IContextMenu2* contextMenu2Obj = NULL;
    IShellFolder* shellFolderObj;
    LPITEMIDLIST pidlFolder;
    if (GetShellFolder(rootDir, shellFolderObj, pidlFolder))
    {
        HRESULT ret;
        LPSHELLFOLDER folder;
        if (SUCCEEDED((ret = shellFolderObj->BindToObject(pidlFolder, NULL,
                                                          IID_IShellFolder, (LPVOID*)&folder))))
        {
            UINT itemsInList;
            ITEMIDLIST** list;

            list = CreateItemIdList(folder, files, nextFile, param, itemsInList,
                                    strcmp(rootDir, "\\\\") == 0,                                                                     // is it "\\\\"?
                                    rootDir[0] == '\\' && rootDir[1] == '\\' && rootDir[2] != 0 && strchr(rootDir + 2, '\\') == NULL, // is it "\\\\server"?
                                    rootDir);
            if (list != NULL)
            {
                IContextMenu* contextMenuObj;
                if (SUCCEEDED((ret = folder->GetUIObjectOf(hOwnerWindow, itemsInList, (LPCITEMIDLIST*)list,
                                                           IID_IContextMenu, NULL,
                                                           (LPVOID*)&contextMenuObj))))
                {
                    if (!SUCCEEDED((ret = contextMenuObj->QueryInterface(IID_IContextMenu2,
                                                                         (void**)&contextMenu2Obj))))
                    {
                        TRACE_E("QueryInterface error: 0x" << std::hex << ret << std::dec);
                    }
                    contextMenuObj->Release();
                }
                else
                    TRACE_E("GetUIObjectOf error: 0x" << std::hex << ret << std::dec);
                DestroyItemIdList(list, itemsInList);
            }
            folder->Release();
        }
        else
            TRACE_E("BindToObject error: 0x" << std::hex << ret << std::dec);

        IMalloc* alloc;
        if (pidlFolder != NULL && SUCCEEDED(CoGetMalloc(1, &alloc)))
        {
            if (alloc->DidAlloc(pidlFolder) == 1)
                alloc->Free(pidlFolder);
            alloc->Release();
        }
        shellFolderObj->Release();
    }
    return contextMenu2Obj;
}

IContextMenu2* CreateIContextMenu2(HWND hOwnerWindow, const char* rootDir, int files,
                                   CEnumFileNamesFunction nextFile, void* param)
{
    __try
    {
        return CreateIContextMenu2Aux(hOwnerWindow, rootDir, files, nextFile, param);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        SHLExceptionHasOccured++;
    }
    return NULL; // error
}

//*****************************************************************************
//
// CreateIContextMenu2
//

IContextMenu2* CreateIContextMenu2Aux(HWND hOwnerWindow, const char* dir)
{
    CALL_STACK_MESSAGE2("CreateIContextMenu2Aux(, %s)", dir);
    IContextMenu2* contextMenu2Obj = NULL;
    IShellFolder* shellFolderObj;
    LPITEMIDLIST pidlFolder;
    if (GetShellFolder(dir, shellFolderObj, pidlFolder))
    {
        HRESULT ret;
        IContextMenu* contextMenuObj;
        if (SUCCEEDED((ret = shellFolderObj->GetUIObjectOf(hOwnerWindow, 1, (LPCITEMIDLIST*)&pidlFolder,
                                                           IID_IContextMenu, NULL,
                                                           (LPVOID*)&contextMenuObj))))
        {
            if (!SUCCEEDED((ret = contextMenuObj->QueryInterface(IID_IContextMenu2,
                                                                 (void**)&contextMenu2Obj))))
            {
                TRACE_E("QueryInterface error: 0x" << std::hex << ret << std::dec);
            }
            contextMenuObj->Release();
        }
        else
            TRACE_E("GetUIObjectOf error: 0x" << std::hex << ret << std::dec);

        IMalloc* alloc;
        if (pidlFolder != NULL && SUCCEEDED(CoGetMalloc(1, &alloc)))
        {
            if (alloc->DidAlloc(pidlFolder) == 1)
                alloc->Free(pidlFolder);
            alloc->Release();
        }
        shellFolderObj->Release();
    }
    return contextMenu2Obj;
}

IContextMenu2* CreateIContextMenu2(HWND hOwnerWindow, const char* dir)
{
    __try
    {
        return CreateIContextMenu2Aux(hOwnerWindow, dir);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        SHLExceptionHasOccured++;
    }
    return NULL; // error
}

//*****************************************************************************
//
// HasDropTarget
//

BOOL HasDropTarget(const char* dir)
{
    CALL_STACK_MESSAGE2("HasDropTarget(%s)", dir);
    /*
  IShellFolder *shellFolderObj;
  LPITEMIDLIST pidlFolder;
  ULONG attrs = 0;
  if (GetShellFolder(dir, shellFolderObj, pidlFolder))
  {
    HRESULT ret;
    attrs = SFGAO_DROPTARGET;  // we're only asking about this attribute
    if (!SUCCEEDED((ret = shellFolderObj->GetAttributesOf(1, (LPCITEMIDLIST *)&pidlFolder, &attrs))))
    {
      TRACE_E("GetAttributesOf error: " << hex << ret);
      attrs = 0;
    }

    IMalloc *alloc;
    if (pidlFolder != NULL && SUCCEEDED(CoGetMalloc(1, &alloc)))
    {
      if (alloc->DidAlloc(pidlFolder) == 1) alloc->Free(pidlFolder);
      alloc->Release();
    }
    shellFolderObj->Release();
  }
  return (attrs & SFGAO_DROPTARGET) != 0;
*/
    IDropTarget* drop = CreateIDropTarget(NULL, dir); // unfortunately there's no other way...
    if (drop != NULL)
    {
        drop->Release();
        return TRUE;
    }
    return FALSE;
}

//*****************************************************************************
//
// CreateIDropTarget
//

IDropTarget* CreateIDropTargetAux(HWND hOwnerWindow, const char* dir)
{
    CALL_STACK_MESSAGE2("CreateIDropTargetAux(, %s)", dir);
    IDropTarget* dropTargetObj = NULL;
    IShellFolder* shellFolderObj;
    LPITEMIDLIST pidlFolder;
    if (GetShellFolder(dir, shellFolderObj, pidlFolder))
    {
        HRESULT ret;
        if (!SUCCEEDED((ret = shellFolderObj->GetUIObjectOf(hOwnerWindow, 1,
                                                            (LPCITEMIDLIST*)&pidlFolder,
                                                            IID_IDropTarget, NULL,
                                                            (LPVOID*)&dropTargetObj))))
        {
            TRACE_I("GetUIObjectOf error: 0x" << std::hex << ret << std::dec);
        }

        IMalloc* alloc;
        if (pidlFolder != NULL && SUCCEEDED(CoGetMalloc(1, &alloc)))
        {
            if (alloc->DidAlloc(pidlFolder) == 1)
                alloc->Free(pidlFolder);
            alloc->Release();
        }
        shellFolderObj->Release();
    }
    return dropTargetObj;
}

IDropTarget* CreateIDropTarget(HWND hOwnerWindow, const char* dir)
{
    __try
    {
        return CreateIDropTargetAux(hOwnerWindow, dir);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        SHLExceptionHasOccured++;
    }
    return NULL; // error
}

//*****************************************************************************
//
// OpenSpecFolder
//

static const KNOWNFOLDERID* GetKnownFolderForLegacyCsidl(int specFolder)
{
    // This command surface accepts a fixed historical CSIDL set; map each command to its explicit Known Folder.
    switch (specFolder)
    {
    case CSIDL_BITBUCKET:
        return &FOLDERID_RecycleBinFolder;
    case CSIDL_CONTROLS:
        return &FOLDERID_ControlPanelFolder;
    case CSIDL_DESKTOP:
    case CSIDL_DESKTOPDIRECTORY:
        return &FOLDERID_Desktop;
    case CSIDL_DRIVES:
        return &FOLDERID_ComputerFolder;
    case CSIDL_FONTS:
        return &FOLDERID_Fonts;
    case CSIDL_NETWORK:
        return &FOLDERID_NetworkFolder;
    case CSIDL_PRINTERS:
        return &FOLDERID_PrintersFolder;
    case CSIDL_PERSONAL:
        return &FOLDERID_Documents;
    case CSIDL_PROGRAMS:
        return &FOLDERID_Programs;
    case CSIDL_RECENT:
        return &FOLDERID_Recent;
    case CSIDL_SENDTO:
        return &FOLDERID_SendTo;
    case CSIDL_STARTMENU:
        return &FOLDERID_StartMenu;
    case CSIDL_STARTUP:
        return &FOLDERID_Startup;
    case CSIDL_TEMPLATES:
        return &FOLDERID_Templates;
    default:
        return NULL;
    }
}

void OpenSpecFolder(HWND hOwnerWindow, int specFolder)
{
    CALL_STACK_MESSAGE2("OpenSpecFolder(, %d)", specFolder);
    const KNOWNFOLDERID* knownFolder = GetKnownFolderForLegacyCsidl(specFolder);
    ITEMIDLIST* pidl;
    if (knownFolder != NULL && SUCCEEDED(SHGetKnownFolderIDList(*knownFolder, KF_FLAG_DEFAULT, NULL, &pidl)) && pidl != NULL)
    {
        CShellExecuteWnd shellExecuteWnd;
        SHELLEXECUTEINFO se;
        memset(&se, 0, sizeof(SHELLEXECUTEINFO));
        se.cbSize = sizeof(SHELLEXECUTEINFO);
        se.fMask = SEE_MASK_IDLIST;
        se.lpVerb = "open";
        se.hwnd = shellExecuteWnd.Create(hOwnerWindow, "SEW: OpenSpecFolder specFolder=%d verb=%s", specFolder, se.lpVerb);
        se.nShow = SW_SHOWNORMAL;
        se.lpIDList = pidl;
        ShellExecuteEx(&se);

        CoTaskMemFree(pidl);
    }
}

//*****************************************************************************
//
// OpenFolder
//

void OpenFolderAndFocusItem(HWND hOwnerWindow, const char* dir, const char* item)
{
    CALL_STACK_MESSAGE2("OpenFolder(, %s)", dir);
    // if path contains components ending with spaces/dots, shell won't return
    // pidl for the requested path, but for path created by trimming these
    // spaces/dots, so we better bail out early...
    char mydir[2 * MAX_PATH];
    strcpy(mydir, dir);
    if (item[0] != 0)
        SalPathAppend(mydir, item, 2 * MAX_PATH);
    if (PathContainsValidComponents((char*)mydir, FALSE))
    {
        BOOL useOldMethod = TRUE; // SHOpenFolderAndSelectItems is supported from XP onwards and we still run on W2K and XP without SPx
        if (item[0] != 0)         // if we don't have to select an item, we won't use SHOpenFolderAndSelectItems, because it would show parent directory, see MSDN
        {
            HMODULE hShell32 = LoadLibrary("shell32.dll");
            if (hShell32 != NULL)
            {
                typedef HRESULT(WINAPI * F_SHOpenFolderAndSelectItems)(PCIDLIST_ABSOLUTE pidlFolder, UINT cidl, PCUITEMID_CHILD_ARRAY apidl, DWORD dwFlags);
                F_SHOpenFolderAndSelectItems mySHOpenFolderAndSelectItems = NULL;
                mySHOpenFolderAndSelectItems = (F_SHOpenFolderAndSelectItems)GetProcAddress(hShell32, "SHOpenFolderAndSelectItems"); // Min: XP
                if (mySHOpenFolderAndSelectItems != NULL)
                {
                    LPITEMIDLIST pidl = NULL;
                    LPSHELLFOLDER desktop;
                    if (SUCCEEDED(SHGetDesktopFolder(&desktop)))
                    {
                        pidl = GetItemIdListForFileName(desktop, mydir);
                        desktop->Release();
                    }
                    else
                        TRACE_E("SHGetDesktopFolder error");

                    mySHOpenFolderAndSelectItems(pidl, 0, NULL, 0);
                    useOldMethod = FALSE;

                    IMalloc* alloc;
                    if (SUCCEEDED(CoGetMalloc(1, &alloc)))
                    {
                        if (pidl != NULL && alloc->DidAlloc(pidl) == 1)
                            alloc->Free(pidl);
                        alloc->Release();
                    }
                }
                FreeLibrary(hShell32);
            }
        }

        if (useOldMethod)
        {
            LPITEMIDLIST pidl = NULL;
            LPSHELLFOLDER desktop;
            if (SUCCEEDED(SHGetDesktopFolder(&desktop)))
            {
                pidl = GetItemIdListForFileName(desktop, dir);
                desktop->Release();
            }
            else
                TRACE_E("SHGetDesktopFolder error");

            if (pidl != NULL)
            {
                CShellExecuteWnd shellExecuteWnd;
                SHELLEXECUTEINFO se;
                memset(&se, 0, sizeof(SHELLEXECUTEINFO));
                se.cbSize = sizeof(SHELLEXECUTEINFO);
                se.fMask = SEE_MASK_IDLIST;
                se.lpVerb = "open";
                se.hwnd = shellExecuteWnd.Create(hOwnerWindow, "SEW: OpenFolderAndFocusItem verb=%s", se.lpVerb);
                se.nShow = SW_SHOWNORMAL;
                se.lpIDList = pidl;
                ShellExecuteEx(&se);

                IMalloc* alloc;
                if (SUCCEEDED(CoGetMalloc(1, &alloc)))
                {
                    if (pidl != NULL && alloc->DidAlloc(pidl) == 1)
                        alloc->Free(pidl);
                    alloc->Release();
                }
            }
        }
    }
    else
        TRACE_I("OpenFolderAndFocusItem: unable to open folder for path containing invalid components: \"" << mydir << "\"");
}

//*****************************************************************************
//
// GetTargetDirectory
//
//  parent  - dialog owner window
//  title   - dialog title
//  comment - text displayed above tree-view
//  path    - buffer for selected path (length at least MAX_PATH)
//
//  returns TRUE if path is a valid new path

static BOOL GetTargetDirectoryAuxImpl(HWND parent, HWND hCenterWindow,
                                      const char* title, const char* comment,
                                      char* path, BOOL onlyNet, const char* initDir)
{
    // IFileDialog owns its placement; retain this argument for the stable public helper signature.
    UNREFERENCED_PARAMETER(hCenterWindow);
    IFileOpenDialog* dialog = NULL;
    HRESULT result = CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&dialog));
    if (FAILED(result))
        return FALSE;

    FILEOPENDIALOGOPTIONS options = 0;
    result = dialog->GetOptions(&options);
    if (SUCCEEDED(result))
        result = dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    CStrP titleW(ConvertAllocUtf8ToWide(title != NULL ? title : comment, -1));
    if (SUCCEEDED(result) && titleW != NULL)
        result = dialog->SetTitle(titleW);

    IShellItem* initialFolder = NULL;
    if (SUCCEEDED(result) && initDir != NULL)
    {
        CStrP initDirW(ConvertAllocUtf8ToWide(initDir, -1));
        if (initDirW != NULL)
            result = SHCreateItemFromParsingName(initDirW, NULL, IID_PPV_ARGS(&initialFolder));
    }
    else if (SUCCEEDED(result) && onlyNet)
    {
        // The named Network folder replaces the legacy CSIDL_NETWORK PIDL root.
        result = SHGetKnownFolderItem(FOLDERID_NetworkFolder, KF_FLAG_DEFAULT, NULL, IID_PPV_ARGS(&initialFolder));
    }
    if (SUCCEEDED(result) && initialFolder != NULL)
        result = dialog->SetFolder(initialFolder);
    if (initialFolder != NULL)
        initialFolder->Release();

    if (SUCCEEDED(result))
        result = dialog->Show(parent);
    IShellItem* selectedFolder = NULL;
    if (SUCCEEDED(result))
        result = dialog->GetResult(&selectedFolder);
    PWSTR selectedPath = NULL;
    if (SUCCEEDED(result))
        result = selectedFolder->GetDisplayName(SIGDN_FILESYSPATH, &selectedPath);
    BOOL ret = SUCCEEDED(result) && ConvertWideToUtf8(selectedPath, -1, path, MAX_PATH) != 0;
    if (selectedPath != NULL)
        CoTaskMemFree(selectedPath);
    if (selectedFolder != NULL)
        selectedFolder->Release();
    dialog->Release();
    return ret;
}

BOOL GetTargetDirectoryAux(HWND parent, HWND hCenterWindow,
                           const char* title, const char* comment,
                           char* path, BOOL onlyNet, const char* initDir)
{
    __try
    {
        // The public helper keeps its historical SEH boundary around the modern dialog implementation.
        return GetTargetDirectoryAuxImpl(parent, hCenterWindow, title, comment, path, onlyNet, initDir);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        GTDExceptionHasOccured++;
        return FALSE; // error
    }
}

void ResolveNetHoodPath(char* path)
{
    if (path[0] == '\\')
        return; // UNC path -> cannot be NetHood

    char name[MAX_PATH];
    GetRootPath(name, path);
    if (GetDriveType(name) != DRIVE_FIXED)
        return; // not a local fixed path -> cannot be NetHood

    BOOL tryTarget = FALSE; // if TRUE, it's worth trying to find file "target.lnk"
    // NetHood sidecar names must be formed from the complete local path identity.
    if (FAILED(StringCchCopyA(name, _countof(name), path)))
        return;
    if (SalPathAppend(name, "desktop.ini", MAX_PATH))
    {
        HANDLE hFile = HANDLES_Q(CreateFileUtf8(name, GENERIC_READ,
                                            FILE_SHARE_WRITE | FILE_SHARE_READ, NULL,
                                            OPEN_EXISTING,
                                            FILE_FLAG_SEQUENTIAL_SCAN,
                                            NULL));
        if (hFile != INVALID_HANDLE_VALUE)
        {
            CFileOffsetResult sizeResult = SalGetFileSizeEx(hFile);
            // The desktop.ini parser is deliberately bounded; a failed or oversized query must not be treated as a tiny file.
            if (sizeResult.Succeeded && sizeResult.Value <= CQuadWord(1000, 0)) // so far all had 92 bytes, so 1000 bytes should be more than enough
            {
                char buf[1000];
                DWORD read;
                if (ReadFile(hFile, buf, 1000, &read, NULL) && read != 0) // load file into memory
                {
                    char* s = buf;
                    char* end = buf + read;
                    while (s < end) // search for CLSID "folder shortcut" in file
                    {
                        if (*s == '{')
                        {
                            s++;
                            char* beg = s;
                            while (s < end && *s != '}')
                                s++;
                            if (s < end)
                            {
                                const char* folderShortcutCLSID = "0AFACED1-E828-11D1-9187-B532F1E9575D";
                                if (StrNICmp(beg, folderShortcutCLSID, (int)(s - beg)) == 0)
                                {
                                    tryTarget = TRUE;
                                    break;
                                }
                            }
                        }
                        else
                            s++;
                    }
                }
            }
            HANDLES(CloseHandle(hFile));
        }
    }

    if (tryTarget)
    {
        // Restore the complete base path before probing the target sidecar.
        if (FAILED(StringCchCopyA(name, _countof(name), path)))
            return;
        if (SalPathAppend(name, "target.lnk", MAX_PATH))
        {
            WIN32_FIND_DATAW dataW;
            CStrP nameW(ConvertAllocUtf8ToWide(name, -1));
            HANDLE find = nameW != NULL ? HANDLES_Q(FindFirstFileW(nameW, &dataW)) : INVALID_HANDLE_VALUE;
            if (find != INVALID_HANDLE_VALUE) // shortcut file exists
            {
                HANDLES(FindClose(find));

                HCURSOR oldCur = SetCursor(LoadCursor(NULL, IDC_WAIT));
                IShellLinkW* link;
                if (CoCreateInstance(CLSID_ShellLink, NULL,
                                     CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                     (LPVOID*)&link) == S_OK)
                {
                    IPersistFile* fileInt;
                    if (link->QueryInterface(IID_IPersistFile, (LPVOID*)&fileInt) == S_OK)
                    {
                        OLECHAR oleName[MAX_PATH];
                        ConvertUtf8ToWide(name, -1, oleName, MAX_PATH);
                        oleName[MAX_PATH - 1] = 0;
                        if (fileInt->Load(oleName, STGM_READ) == S_OK)
                        {
                            // Network shortcut targets are navigated as UTF-8 paths.
                            if (ShellLinkTargetUtf8(link, name, MAX_PATH))
                            {                       // we won't use Resolve, because it's not that critical here and would slow things down considerably
                                strcpy(path, name); // eureka, we finally know where the link points to
                            }
                        }
                        fileInt->Release();
                    }
                    link->Release();
                }
                SetCursor(oldCur);
            }
        }
    }
}

BOOL GetTargetDirectory(HWND parent, HWND hCenterWindow,
                        const char* title, const char* comment,
                        char* path, BOOL onlyNet, const char* initDir)
{
    CALL_STACK_MESSAGE5("GetTargetDirectory(, , %s, %s, , %d, %s)", title, comment, onlyNet, initDir);
    BOOL ret = GetTargetDirectoryAux(parent, hCenterWindow, title, comment, path, onlyNet, initDir);
    if (ret)
        ResolveNetHoodPath(path);
    return ret;
}

//*****************************************************************************
//
// GetNewOrBackgroundMenu
//
// hOwnerWindow - parent of opened windows (both errors and context menu commands)
// dir - directory from which to get menu New
// menu - return value - submenu New + its interfaces
// minCmd, maxCmd - interval of possible command values in 'menu'
// backgoundMenu - TRUE = we want complete view-background menu (right-click behind items in Explorer; not just menu New, but also e.g. Tortoise CVS, etc.)

void GetMenuNewAux(IContextMenu2* contextMenu2, HMENU m, int minCmd, int maxCmd)
{
    CALL_STACK_MESSAGE_NONE

    // temporarily lower thread priority, so that some confused shell extension doesn't eat up CPU
    HANDLE hThread = GetCurrentThread(); // pseudo-handle, no need to release
    int oldThreadPriority = GetThreadPriority(hThread);
    SetThreadPriority(hThread, THREAD_PRIORITY_NORMAL);

    __try
    {
        UINT flags = CMF_NORMAL | CMF_EXPLORE;
        // handle pressed shift - extended context menu, under W2K there's for example Run as...
#define CMF_EXTENDEDVERBS 0x00000100 // rarely used verbs
        BOOL shiftPressed = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (shiftPressed)
            flags |= CMF_EXTENDEDVERBS;

        contextMenu2->QueryContextMenu(m, 0, minCmd, maxCmd, flags);
    }
    __except (CCallStack::HandleException(GetExceptionInformation(), 16))
    {
        QCMExceptionHasOccured++;
    }

    SetThreadPriority(hThread, oldThreadPriority);
}

void GetNewOrBackgroundMenu(HWND hOwnerWindow, const char* dir, CMenuNew* menu,
                            int minCmd, int maxCmd, BOOL backgoundMenu)
{
    CALL_STACK_MESSAGE4("GetNewOrBackgroundMenu(, %s, , %d, %d)", dir, minCmd, maxCmd);
    menu->Init();
    IShellFolder* shellFolderObj;
    LPITEMIDLIST pidlFolder;
    if (GetShellFolder(dir, shellFolderObj, pidlFolder))
    {
        HRESULT ret;
        LPSHELLFOLDER folder;
        if (SUCCEEDED((ret = shellFolderObj->BindToObject(pidlFolder, NULL,
                                                          IID_IShellFolder, (LPVOID*)&folder))))
        {
            IContextMenu* contextMenu;
            if (SUCCEEDED((ret = folder->CreateViewObject(hOwnerWindow, IID_IContextMenu,
                                                          (void**)&contextMenu))))
            {
                IContextMenu2* contextMenu2 = NULL;
                if (SUCCEEDED((ret = contextMenu->QueryInterface(IID_IContextMenu2,
                                                                 (void**)&contextMenu2))))
                {
                    HMENU m = CreatePopupMenu();
                    if (m != NULL)
                    {
                        GetMenuNewAux(contextMenu2, m, minCmd, maxCmd);
                        RemoveUselessSeparatorsFromMenu(m);

                        if (backgoundMenu) // we take the whole background menu
                        {
                            menu->Set(contextMenu2, m);
                        }
                        else // cut out only menu New
                        {
                            MENUITEMINFO mi;
                            int index = 0;
                            int foundIndex = -1;
                            HMENU foundSubMenu = NULL;
                            while (1)
                            {
                                mi.cbSize = sizeof(mi);
                                mi.fMask = MIIM_SUBMENU;
                                if (GetMenuItemInfo(m, index, TRUE, &mi))
                                {
                                    if (mi.hSubMenu != NULL)
                                    { // search for last submenu (user items hopefully only appear before Windows items, we'll see over time)
                                        foundIndex = index;
                                        foundSubMenu = mi.hSubMenu;
                                    }
                                }
                                else
                                    break;
                                index++;
                            }
                            if (foundIndex != -1)
                            {
                                menu->Set(contextMenu2, foundSubMenu);
                                RemoveMenu(m, foundIndex, MF_BYPOSITION);
                            }
                            DestroyMenu(m);
                        }
                    }
                    if (!menu->MenuIsAssigned())
                        contextMenu2->Release();
                }
                contextMenu->Release();
            }
            folder->Release();
        }

        IMalloc* alloc;
        if (pidlFolder != NULL && SUCCEEDED(CoGetMalloc(1, &alloc)))
        {
            if (alloc->DidAlloc(pidlFolder) == 1)
                alloc->Free(pidlFolder);
            alloc->Release();
        }
        shellFolderObj->Release();
    }
}

//*****************************************************************************
//
// CMenuNew
//

void CMenuNew::ReleaseBody()
{
    __try
    {
        // HMENU Menu is destroyed directly from the menu it was attached to
        if (Menu2 != NULL)
            Menu2->Release(); // this call occasionally crashes
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        MenuNewExceptionHasOccured++;
    }
    Init();
}

void CMenuNew::Release()
{
    CALL_STACK_MESSAGE1("CMenuNew::Release()");
    ReleaseBody();
}

//
//*****************************************************************************
// CTextDataObject
//

STDMETHODIMP CTextDataObject::QueryInterface(REFIID iid, void** ppv)
{
    if (iid == IID_IUnknown || iid == IID_IDataObject)
    {
        *ppv = this;
        AddRef();
        return NOERROR;
    }
    else
    {
        *ppv = NULL;
        return E_NOINTERFACE;
    }
}

STDMETHODIMP CTextDataObject::GetData(FORMATETC* formatEtc, STGMEDIUM* medium)
{
    if (formatEtc == NULL || medium == NULL)
        return E_INVALIDARG;
    if ((formatEtc->cfFormat == CF_TEXT || formatEtc->cfFormat == CF_UNICODETEXT) && (formatEtc->tymed & TYMED_HGLOBAL))
    {
        HGLOBAL dataDup = NULL; // we make a copy of Data
        if (Data != NULL)
        {
            BOOL ok = FALSE;
            if (formatEtc->cfFormat == CF_TEXT)
            {
                const char* ptr2 = (const char*)HANDLES(GlobalLock(Data));
                if (ptr2 != NULL)
                {
                    if (!TextIsUtf8)
                    {
                        SIZE_T size = GlobalSize(Data);
                        dataDup = NOHANDLES(GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE, size));
                        if (dataDup != NULL)
                        {
                            void* ptr1 = HANDLES(GlobalLock(dataDup));
                            if (ptr1 != NULL)
                            {
                                memcpy(ptr1, ptr2, size);
                                ok = TRUE;
                                HANDLES(GlobalUnlock(dataDup));
                            }
                        }
                    }
                    else
                    {
                        // CF_TEXT stays ANSI for external drop targets; the stored path is UTF-8.
                        WCHAR* wide = ConvertAllocA2U(ptr2, -1, CP_UTF8);
                        if (wide != NULL)
                        {
                            int ansiLen = WideCharToMultiByte(CP_ACP, 0, wide, -1, NULL, 0, NULL, NULL);
                            if (ansiLen > 0)
                            {
                                dataDup = NOHANDLES(GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE, ansiLen));
                                if (dataDup != NULL)
                                {
                                    char* ptr1 = (char*)HANDLES(GlobalLock(dataDup));
                                    if (ptr1 != NULL)
                                    {
                                        if (WideCharToMultiByte(CP_ACP, 0, wide, -1, ptr1, ansiLen, NULL, NULL) != 0)
                                            ok = TRUE;
                                        HANDLES(GlobalUnlock(dataDup));
                                    }
                                }
                            }
                            free(wide);
                        }
                    }
                    HANDLES(GlobalUnlock(Data));
                }
            }
            else // formatEtc->cfFormat == CF_UNICODETEXT
            {
                const char* ptr2 = (const char*)HANDLES(GlobalLock(Data));
                if (ptr2 != NULL)
                {
                    UINT codePage = TextIsUtf8 ? CP_UTF8 : CP_ACP;
                    int len = MultiByteToWideChar(codePage, 0, ptr2, -1, NULL, 0);
                    if (len > 0)
                    {
                        dataDup = NOHANDLES(GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE, len * sizeof(WCHAR)));
                        if (dataDup != NULL)
                        {
                            WCHAR* ptr1 = (WCHAR*)HANDLES(GlobalLock(dataDup));
                            if (ptr1 != NULL)
                            {
                                if (ConvertA2U(ptr2, -1, ptr1, len, codePage))
                                    ok = TRUE;
                                else
                                    TRACE_E("ConvertA2U() failed to make unicode translation for drag text.");
                                HANDLES(GlobalUnlock(dataDup));
                            }
                        }
                    }
                    else
                        TRACE_E("MultiByteToWideChar() failed to return size of unicode translation for our ANSI text.");
                    HANDLES(GlobalUnlock(Data));
                }
            }
            if (!ok && dataDup != NULL)
            {
                NOHANDLES(GlobalFree(dataDup));
                dataDup = NULL;
            }
        }
        if (dataDup != NULL) // we have the data, store it in the medium and return
        {
            medium->tymed = TYMED_HGLOBAL;
            medium->hGlobal = dataDup;
            medium->pUnkForRelease = NULL;
            return S_OK;
        }
        else
            return E_UNEXPECTED;
    }
    return (formatEtc->tymed & TYMED_HGLOBAL) ? DV_E_FORMATETC : DV_E_TYMED;
}

//
//*****************************************************************************
// GetMyDocumentsOrDesktopPath
//

BOOL GetMyDocumentsOrDesktopPath(char* path, int pathLen)
{
    char buff[2 * MAX_PATH];

    BOOL ret = FALSE;
    // Documents and Desktop are known folders, so avoid creating and converting special-folder PIDLs.
    if (GetKnownFolderPathToAnsi(FOLDERID_Documents, buff, _countof(buff)))
        ret = TRUE;
    if (!ret && GetKnownFolderPathToAnsi(FOLDERID_Desktop, buff, _countof(buff)))
        ret = TRUE;

    if (ret && path != NULL && pathLen > 0)
    {
        if ((int)strlen(buff) >= pathLen)
            TRACE_E("GetMyDocumentsOrDesktopPath() Buffer too small!");

        // This public helper promises a terminated, bounded output even when the caller requests a short field.
        StringCchCopyNA(path, pathLen, buff, pathLen - 1);
    }
    else if (ret)
        ret = FALSE;

    return ret;
}

//
//*****************************************************************************
// GetSHObjectName
//

BOOL GetSHObjectName(ITEMIDLIST* pidl, DWORD flags, char* name, int nameSize, IMalloc* alloc)
{
    BOOL ret = FALSE;
    if (nameSize > 0)
        name[0] = 0;
    if (pidl != NULL && pidl->mkid.cb != 0) // there must be at least one ID in the list, otherwise there's nothing to find out
    {
        // find last ID in the list
        ITEMIDLIST* lastID = pidl;
        while (1)
        {
            ITEMIDLIST* nextID = (ITEMIDLIST*)((BYTE*)lastID + lastID->mkid.cb);
            if (nextID->mkid.cb != 0)
                lastID = nextID;
            else
                break;
        }

        // temporarily shorten the list of IDs and get IShellFolder in which the original 'pidl' resides
        USHORT lastCB = lastID->mkid.cb;
        lastID->mkid.cb = 0;

        // obtain the Desktop folder
        IShellFolder* desktopFolder;
        if (SHGetDesktopFolder(&desktopFolder) == NOERROR && desktopFolder != NULL)
        {
            IShellFolder* folder;
            if (pidl->mkid.cb != 0) // non-empty list of IDs, ask desktop for appropriate folder
            {
                if (desktopFolder->BindToObject(pidl, NULL, IID_IShellFolder, (void**)&folder) != S_OK)
                {
                    folder = NULL;
                    TRACE_E("GetSHObjectName(): unable to get folder for 'pidl' without last ID");
                }
                desktopFolder->Release();
            }
            else // empty list of IDs = folder is directly desktop
                folder = desktopFolder;

            if (folder != NULL)
            {
                // restore list ('pidl') to original size
                lastID->mkid.cb = lastCB;

                STRRET str;
                if (folder->GetDisplayNameOf(lastID, flags, &str) == S_OK)
                {
                    ret = TRUE;
                    switch (str.uType)
                    {
                    case STRRET_CSTR:
                        // Shell display names retain the caller-supplied bounded output width.
                        if (nameSize > 0)
                            StringCchCopyNA(name, nameSize, str.cStr, nameSize - 1);
                        break;
                    case STRRET_OFFSET:
                        // Shell display names retain the caller-supplied bounded output width.
                        if (nameSize > 0)
                            StringCchCopyNA(name, nameSize, (char*)lastID + str.uOffset, nameSize - 1);
                        break;

                    case STRRET_WSTR:
                    {
                        if (WideCharToMultiByte(CP_ACP, 0, str.pOleStr, -1, name, nameSize, NULL, NULL) == 0)
                        {
                            ret = FALSE;
                            if (nameSize > 0)
                                name[0] = 0;
                        }
                        else
                        {
                            if (nameSize > 0)
                                name[nameSize - 1] = 0;
                        }
                        if (alloc->DidAlloc(str.pOleStr) == 1)
                            alloc->Free(str.pOleStr);
                        break;
                    }

                    default:
                    {
                        ret = FALSE;
                        TRACE_E("GetSHObjectName(): unexpected str.uType");
                        break;
                    }
                    }
                }
                else
                    TRACE_E("GetSHObjectName(): GetDisplayNameOf has failed");

                folder->Release();
            }
        }
        else
            TRACE_E("GetSHObjectName(): unable to get Desktop folder");

        // restore list ('pidl') to original size
        lastID->mkid.cb = lastCB;
    }
    else
        TRACE_E("GetSHObjectName(): unable to get name for empty 'pidl'");
    return ret;
}
