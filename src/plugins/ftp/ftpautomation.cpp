// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Implementation of the private FTP automation interface exported by ftp.spl
// (mcp-spec.md C.4). v1 reports the version; v2 (T3.1) adds bookmark enumeration
// over Config.FTPServerList (C.4.2). Headless operations (C.4.3, over
// operats*.cpp) are APPENDED here by a later phase (T3.x) as a further version,
// without altering any existing method -- see the ABI-freeze note at the export.
//
//****************************************************************************

#include "precomp.h"       // pulls ftp.h -> CFTPServer, CConfiguration Config
#include "ftpautomation.h"
#include "ftpautomation_ops.h" // v3 headless operation driver (mcp-spec.md C.4.3)
#include "ftpbookmark_map.h" // pure, SDK-free field mapping (privacy invariant, C.4.2)

// Concrete interface instance. It owns no FTP state and touches none of the
// plug-in's globals (SalamanderGeneral etc.), so it is valid the moment ftp.spl
// is in the address space, before (or without) SalamanderPluginEntry running.
// That is what lets a consumer negotiate the version straight after load,
// independent of plug-in load order (mcp-spec.md C.4.1).
class CFTPAutomation : public IFTPAutomation
{
public:
    // Report what THIS build implements. Later phases bump the returned value in
    // lockstep with FTP_AUTOMATION_VERSION_CURRENT when they append methods.
    int WINAPI GetInterfaceVersion() override { return FTP_AUTOMATION_VERSION_CURRENT; }

    // v2 (mcp-spec.md C.4.2) -- enumerate the plug-in's FTP bookmarks. Reads
    // Config.FTPServerList, so unlike GetInterfaceVersion it needs the plug-in
    // loaded and MUST run on the config-owning (main) thread; the consumer
    // marshals (T4.2). Returns the TOTAL count (even when the caller's buffer was
    // too small, so truncation is detectable); buf==NULL is a count-only query.
    int WINAPI EnumBookmarks(FTPBookmarkInfo* buf, int bufCount) override
    {
        const int total = Config.FTPServerList.Count;
        if (buf != NULL)
        {
            int n = (bufCount < total) ? bufCount : total;
            if (n < 0)
                n = 0;
            for (int i = 0; i < n; ++i)
                FillFromServer(i + 1, Config.FTPServerList[i], buf[i]);
        }
        return total;
    }

    // v2 (mcp-spec.md C.4.2) -- resolve one bookmark by handle. Handles are
    // 1-based positions in the current list, stable for as long as the list is
    // not reordered or have entries removed; the consumer treats
    // enumerate->resolve as a short transaction on the config-owning thread. An
    // out-of-range handle is a clean "not found", never a wrong hit.
    bool WINAPI ResolveBookmark(int handle, FTPBookmarkInfo* out) override
    {
        if (out == NULL)
            return false;
        const int index = handle - 1;
        if (index < 0 || index >= Config.FTPServerList.Count)
            return false;
        FillFromServer(handle, Config.FTPServerList[index], *out);
        return true;
    }

    // --- v3 (mcp-spec.md C.4.3) headless operations ---
    //
    // The vtable slots are frozen so the ABI is stable; each simply forwards to
    // the engine-driving implementation in ftpautomation_ops.cpp, keeping that
    // (which pulls in the whole operation engine) out of this small ABI-export
    // TU. Slots whose engine wiring has not landed yet forward to a function that
    // returns ftpAutoNotImplemented. FTP_AUTOMATION_VERSION_CURRENT is bumped to 3
    // only in the commit that makes every slot functional.
    int WINAPI OpenSession(int handle, IFTPAutoProgress* progress, int* sessionOut) override
    {
        return ftpauto::OpenSession(handle, progress, sessionOut);
    }
    int WINAPI List(int session, const char* remotePathUtf8, IFTPListSink* sink) override
    {
        return ftpauto::List(session, remotePathUtf8, sink);
    }
    int WINAPI Download(int session, const char* remotePathUtf8, const char* localPathUtf8,
                        int flags, IFTPAutoProgress* progress) override
    {
        return ftpauto::Download(session, remotePathUtf8, localPathUtf8, flags, progress);
    }
    int WINAPI Upload(int session, const char* localPathUtf8, const char* remotePathUtf8,
                      int flags, IFTPAutoProgress* progress) override
    {
        return ftpauto::Upload(session, localPathUtf8, remotePathUtf8, flags, progress);
    }
    int WINAPI Delete(int session, const char* remotePathUtf8, int flags,
                      IFTPAutoProgress* progress) override
    {
        return ftpauto::Delete(session, remotePathUtf8, flags, progress);
    }
    int WINAPI MakeDir(int session, const char* remotePathUtf8) override
    {
        return ftpauto::MakeDir(session, remotePathUtf8);
    }
    int WINAPI CloseSession(int session) override
    {
        return ftpauto::CloseSession(session);
    }

private:
    // Project one bookmark onto the ABI record via the pure mapper. Note which
    // CFTPServer fields are forwarded: EncryptedPasswordSize (the SIZE) crosses,
    // EncryptedPassword (the BYTES) never does -- the mapper has no parameter for
    // it, so the stored credential cannot leave the plug-in (C.4.2).
    static void FillFromServer(int handle, const CFTPServer* server, FTPBookmarkInfo& out)
    {
        if (server == NULL)
        {
            // Defensive: a NULL slot yields a well-formed empty record rather
            // than a dereference (TIndirectArray slots are non-NULL in practice).
            ftpbookmarkmap::FillFTPBookmarkInfo(out, handle, NULL, NULL, 0, 0, NULL, 0, 0, 0);
            return;
        }
        ftpbookmarkmap::FillFTPBookmarkInfo(out, handle,
                                            server->ItemName, server->Address, server->Port,
                                            server->AnonymousConnection, server->UserName,
                                            server->EncryptControlConnection, server->SavePassword,
                                            server->EncryptedPasswordSize);
    }
};

// Single process-wide instance with static storage duration: no allocation, no
// teardown ordering concerns, and a stable pointer for the life of the module.
static CFTPAutomation FTPAutomationInstance;

// ABI-FREEZE INVARIANT (mcp-spec.md C.4.1): this export and IFTPAutomation form
// a private, versioned contract between two separately built DLLs. IFTPAutomation
// only ever grows by appended methods with frozen signatures, so returning the
// same instance for any supported version is safe -- a consumer built for
// version R only calls the first R methods, which always exist. We satisfy any
// request in [1 .. FTP_AUTOMATION_VERSION_CURRENT] and return nullptr otherwise
// (e.g. a consumer built NEWER than this ftp.spl), which is the consumer's
// signal to degrade cleanly to "FTP unavailable".
IFTPAutomation* WINAPI GetFTPAutomationInterface(int requestedVersion)
{
    if (requestedVersion < FTP_AUTOMATION_VERSION_1 ||
        requestedVersion > FTP_AUTOMATION_VERSION_CURRENT)
        return NULL;
    return &FTPAutomationInstance;
}
