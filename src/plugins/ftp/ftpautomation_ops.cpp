// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// v3 headless FTP automation operations (mcp-spec.md C.4.3). This translation
// unit drives the FTP operation engine (operats*.cpp) with NO user interface:
// no operation dialog, no wait windows, no message boxes. It reuses the exact
// CFTPOperation / CFTPWorker / CFTPQueue machinery the interactive panel uses,
// but starts a single self-connecting worker directly (the panel hands its
// already-open control connection to worker 0; headless there is none, so the
// worker connects and logs in on its own, the same path every worker beyond the
// first already takes) and waits for completion on the engine's own
// worker-closure pulse (WorkerMayBeClosedEvent) plus the operation's
// finished/failed counters (CFTPOperation::GetOperationState), instead of the
// panel's wait-window/ESC loop.
//
// Credentials never leave the plug-in: OpenSession decrypts the bookmark
// password into the session's own buffer (wiped on close) and SetConnection
// hands it to the operation, which hands it to the worker for login -- all in
// this address space. Nothing in the result codes or any text reflects it.
//
//****************************************************************************

#include "precomp.h" // ftp.h (CFTPServer, Config, *_MAX_SIZE), operats.h, ctrlcon.h,
                     // sockets.h (SocketsThread, DeleteSocket), ssl.h (CCertificate),
                     // conadmit.h (FTPADMISSION_UNLIMITED), SDK (SalamanderGeneral)
#include <strsafe.h> // counted bounded copies (StringCchCopyNA), as the other TUs use
#include <cstdlib>   // malloc/realloc/free for the headless list collector's growable array
#include <string>    // std::string split of a (possibly long \\?\) local transfer path
#include "ftpautomation.h"
#include "ftpautomation_ops.h"

namespace
{

// === Session table ======================================================
//
// A session captures everything an operation needs about one bookmark, so the
// transfer methods (which run on a background thread) never touch Config or the
// password manager. The decrypted password lives ONLY here, is wiped on close,
// and is copied into the engine (CFTPOperation) but never back out across the
// ABI. The table is tiny and fixed: the MCP server opens a session per logical
// FTP interaction, not per request, so a small cap is ample and avoids any
// allocation on the hot path.
struct CFtpAutoSession
{
    bool InUse;
    char Host[HOST_MAX_SIZE];
    unsigned short Port;
    char User[USER_MAX_SIZE];        // "anonymous" for an anonymous bookmark
    char Password[PASSWORD_MAX_SIZE]; // decrypted; wiped on CloseSession; never crosses the ABI
    BOOL UsePassiveMode;
    int EncryptControlConnection;
    int EncryptDataConnection;
    int CompressData;
    BOOL UseListingsCache;
    int MaxConcurrentConnections;             // FTPADMISSION_UNLIMITED or a positive bound
    char ListCommand[FTPCOMMAND_MAX_SIZE];    // empty = engine default (LIST)
    char InitFTPCommands[FTPCOMMAND_MAX_SIZE]; // empty = none
    char ServerType[SERVERTYPE_MAX_SIZE];     // empty = autodetect listing parser
    IFTPAutoProgress* Progress;               // consumer object; not owned; alive until CloseSession
};

const int FTPAUTO_MAX_SESSIONS = 32;
CFtpAutoSession Sessions[FTPAUTO_MAX_SESSIONS]; // zero-initialized static storage (InUse == false)
CRITICAL_SECTION SessionsCS;

// The critical section is a plain POD guarding the table; a file-scope object
// with a constructor initializes it once at DLL load, before any v3 call can
// run, which is simpler and race-free compared with lazy init. It is
// intentionally never deleted: the table outlives every session and the module
// is unloaded only at process teardown.
struct CSessionsCSInitializer
{
    CSessionsCSInitializer() { InitializeCriticalSection(&SessionsCS); }
} SessionsCSInitializer;

// The ftp plug-in builds without strsafe's StringCchCopyA; it uses the counted
// StringCchCopyNA throughout. Wrap it as a plain bounded, NUL-terminated copy so
// the code below reads naturally and can never overflow 'dst'.
inline void CopyStr(char* dst, int dstSize, const char* src)
{
    StringCchCopyNA(dst, dstSize, src, dstSize);
}

// Copy a possibly-NULL plug-in string into a fixed session buffer; an empty
// buffer encodes "use the engine default" for the optional fields.
void CopyOptStr(char* dst, int dstSize, const char* src)
{
    if (src != NULL && src[0] != 0)
        CopyStr(dst, dstSize, src);
    else if (dstSize > 0)
        dst[0] = 0;
}

// Look up an in-use session by id (1-based public id == index+1). Returns NULL
// for any stale/invalid id. Caller must hold SessionsCS.
CFtpAutoSession* FindSessionLocked(int session)
{
    int index = session - 1;
    if (index < 0 || index >= FTPAUTO_MAX_SESSIONS || !Sessions[index].InUse)
        return NULL;
    return &Sessions[index];
}

// === Headless operation driver ==========================================

// Phase of GetOperationState that means "still running".
inline bool OperationStillRunning(COperationState st) { return st == opstInProgress; }

// The UI-less teardown (stop workers, close sockets, remove the operation) lives
// as CFTPOperationsList::StopWorkersHeadlessAndDelete in operats1.cpp: it needs
// the list's own critical section and operation array, which are private to that
// class, so it cannot be a free function here. It mirrors the non-window core of
// StopWorkers().

// Map the finished operation's counters to an FTPAutoResult. 'anyUINeeded'
// distinguishes "the server refused / needs interaction" (which headless cannot
// satisfy) from a plain transfer failure.
int ResultFromCounters(int notDone, int skipped, int failed, int uiNeeded)
{
    if (failed == 0 && uiNeeded == 0)
        return (skipped > 0) ? ftpAutoPartial : ftpAutoOK;
    // A failure or an item that wanted user input: both are terminal headless.
    // A coarse, credential-free classification; the bridge maps it to a message.
    return ftpAutoProtocolError;
}

// Start exactly one self-connecting worker for a fully configured, already-added
// operation and block until the operation finishes, is cancelled, or wedges.
// 'operUID' identifies the operation inside FTPOperationsList. Returns an
// FTPAutoResult.
int RunHeadlessOperation(int operUID, CFTPOperation* oper, int maxConcurrentConnections,
                         IFTPAutoProgress* progress)
{
    oper->SetMaxConcurrentConnections(maxConcurrentConnections);

    // Allocate a single worker and let it connect on its own (no panel
    // connection to hand over). This is the same path workers beyond the first
    // take in CPluginFSInterface::RunOperation (fs5.cpp).
    CFTPWorker* worker = oper->AllocNewWorker();
    if (worker == NULL)
    {
        FTPOperationsList.StopWorkersHeadlessAndDelete(operUID, TRUE);
        return ftpAutoInternalError;
    }
    if (!worker->AcquireConnectionLease())
    {
        oper->GetMetrics()->NoteAdmissionDenial();
        DeleteSocket(worker);
        FTPOperationsList.StopWorkersHeadlessAndDelete(operUID, TRUE);
        return ftpAutoConnectFailed; // the server's connection limit left no slot
    }
    if (!SocketsThread->AddSocket(worker) ||
        !worker->RefreshCopiesOfUIDAndMsg() ||
        !oper->AddWorker(worker))
    {
        worker->ReleaseConnectionLease();
        DeleteSocket(worker);
        FTPOperationsList.StopWorkersHeadlessAndDelete(operUID, TRUE);
        return ftpAutoInternalError;
    }
    worker->PostActivateMsg(); // kicks the worker into connect + work on the sockets thread

    // Wait for completion. Mirror CFTPOperationsList::WaitForFinishOrESC's core
    // (poll a change counter, wake early on the worker-closure pulse), but with
    // no message pump and no ESC: completion is read from the operation's own
    // state, cancellation from the caller's StopRequested(), and a worker that
    // parks on an unresolved error (which the panel would resolve by prompting)
    // is treated as terminal because headless has no one to prompt.
    const DWORD cycleMs = 200;
    int lastClosedState = -1;
    bool cancelled = false;
    bool wedged = false; // a worker needs user input we cannot supply
    while (1)
    {
        HANDLES(EnterCriticalSection(&WorkerMayBeClosedStateCS));
        lastClosedState = WorkerMayBeClosedState;
        HANDLES(LeaveCriticalSection(&WorkerMayBeClosedStateCS));

        COperationState st = oper->GetOperationState(FALSE);
        if (!OperationStillRunning(st))
            break; // finished (success / skips / errors)

        if (progress != NULL && progress->StopRequested())
        {
            cancelled = true;
            break;
        }

        int errIdx;
        if (oper->SearchWorkerWithNewError(&errIdx))
        {
            // The worker hit something the interactive UI would resolve (bad
            // credentials, a server rejection, a connection error awaiting new
            // login parameters). Headless cannot resolve it, so stop now rather
            // than spin forever with the item parked back in the queue.
            wedged = true;
            break;
        }

        // Wake on the next worker-socket closure or after the poll cycle. The
        // event is a pulse, so the counter check above (and re-check next loop)
        // is what actually detects completion; the wait only avoids busy-spin.
        WaitForSingleObject(WorkerMayBeClosedEvent, cycleMs);
    }

    // Snapshot the counters BEFORE teardown (teardown returns items to the
    // queue and would distort them).
    int notDone = 0, skipped = 0, failed = 0, uiNeeded = 0;
    oper->DebugGetCounters(&notDone, &skipped, &failed, &uiNeeded);

    FTPOperationsList.StopWorkersHeadlessAndDelete(operUID, cancelled || wedged ? TRUE : FALSE);

    if (cancelled)
        return ftpAutoCancelled;
    if (wedged)
        return ftpAutoConnectFailed; // coarse: login/connection could not complete unattended
    return ResultFromCounters(notDone, skipped, failed, uiNeeded);
}

// Split a UTF-8 remote path "/dir/sub/name" into the parent directory ("/dir/sub"
// into 'dirBuf') and the leaf ("name" into 'nameBuf'). A path with no '/' puts
// "" in the directory (meaning the login directory). Returns false if the leaf
// is empty (a path that ends in '/').
bool SplitRemotePath(const char* path, char* dirBuf, int dirSize, char* nameBuf, int nameSize)
{
    if (path == NULL)
        return false;
    const char* lastSlash = NULL;
    for (const char* p = path; *p != 0; p++)
        if (*p == '/')
            lastSlash = p;
    if (lastSlash == NULL)
    {
        if (dirSize > 0)
            dirBuf[0] = 0;
        CopyStr(nameBuf, nameSize, path);
        return nameBuf[0] != 0;
    }
    int dirLen = (int)(lastSlash - path);
    if (dirLen == 0) // "/name": the directory is the root "/"
    {
        CopyStr(dirBuf, dirSize, "/");
    }
    else
    {
        if (dirLen >= dirSize)
            dirLen = dirSize - 1;
        memcpy(dirBuf, path, dirLen);
        dirBuf[dirLen] = 0;
    }
    CopyStr(nameBuf, nameSize, lastSlash + 1);
    return nameBuf[0] != 0;
}

// Configure an operation's connection parameters from a session. Returns FALSE
// only on allocation failure inside SetConnection. Proxy support is deferred:
// headless connects directly (proxyServer == NULL); a bookmark that requires a
// proxy will therefore fail to connect rather than silently bypass it.
BOOL ApplyConnection(CFTPOperation* oper, const CFtpAutoSession& s)
{
    return oper->SetConnection(NULL /*proxyServer*/, s.Host, s.Port, s.User, s.Password,
                               "" /*account*/,
                               s.InitFTPCommands[0] != 0 ? s.InitFTPCommands : NULL,
                               s.UsePassiveMode,
                               s.ListCommand[0] != 0 ? s.ListCommand : NULL,
                               INADDR_NONE /*serverIP: the worker resolves it*/,
                               NULL /*serverSystem*/, NULL /*serverFirstReply*/,
                               s.UseListingsCache, INADDR_NONE /*hostIP*/);
}

// === Headless list collector ============================================
//
// A List() reuses the operation engine's directory explore, which parses the
// listing on a worker/socket thread. The ABI promises the consumer's sink is
// called on the List()-calling thread, before List() returns, so entries are
// gathered here under a lock as the engine parses them, then replayed to the
// sink once the operation has finished and every worker is gone. This also keeps
// the (potentially slow, re-entrant) sink off the socket thread.
struct CFtpAutoListEntry
{
    char* Name;               // heap-dup'd UTF-8 name; freed by the collector
    bool IsDir;
    __int64 Size;             // byte count, or -1 when unknown
    __int64 ModifiedUnixTime; // seconds since the Unix epoch (UTC), or 0 when unknown
};

class CFtpAutoListCollector
{
public:
    CFtpAutoListCollector() : Items(NULL), Count(0), Capacity(0), OutOfMemory(false)
    {
        InitializeCriticalSection(&CS);
    }
    ~CFtpAutoListCollector()
    {
        for (int i = 0; i < Count; i++)
            if (Items[i].Name != NULL)
                SalamanderGeneral->Free(Items[i].Name);
        if (Items != NULL)
            free(Items);
        DeleteCriticalSection(&CS);
    }

    // Called on the worker/socket thread via the operation's list callback.
    // A duplication or growth failure is remembered (OutOfMemory) so List() can
    // turn a truncated listing into an error rather than silently dropping
    // entries.
    void Add(const char* nameUtf8, bool isDir, __int64 size, __int64 mtime)
    {
        EnterCriticalSection(&CS);
        if (!OutOfMemory)
        {
            if (Count == Capacity)
            {
                int newCap = Capacity == 0 ? 64 : Capacity * 2;
                CFtpAutoListEntry* grown = (CFtpAutoListEntry*)realloc(Items, (size_t)newCap * sizeof(CFtpAutoListEntry));
                if (grown == NULL)
                    OutOfMemory = true;
                else
                {
                    Items = grown;
                    Capacity = newCap;
                }
            }
            if (!OutOfMemory)
            {
                char* dup = SalamanderGeneral->DupStr(nameUtf8 != NULL ? nameUtf8 : "");
                if (dup == NULL)
                    OutOfMemory = true;
                else
                {
                    Items[Count].Name = dup;
                    Items[Count].IsDir = isDir;
                    Items[Count].Size = size;
                    Items[Count].ModifiedUnixTime = mtime;
                    Count++;
                }
            }
        }
        LeaveCriticalSection(&CS);
    }

    bool Failed() const { return OutOfMemory; }
    int GetCount() const { return Count; }
    const CFtpAutoListEntry& At(int i) const { return Items[i]; }

private:
    CRITICAL_SECTION CS;
    CFtpAutoListEntry* Items;
    int Count;
    int Capacity;
    bool OutOfMemory;
};

// Matches FTPAutoListEntryProc; forwards one parsed entry to the collector.
void FtpAutoListCollectThunk(void* ctx, const char* nameUtf8, BOOL isDir, __int64 size, __int64 mtime)
{
    ((CFtpAutoListCollector*)ctx)->Add(nameUtf8, isDir != FALSE, size, mtime);
}

} // anonymous namespace

// === v3 API (ftpauto::) =================================================

int ftpauto::OpenSession(int handle, IFTPAutoProgress* progress, int* sessionOut)
{
    if (sessionOut == NULL)
        return ftpAutoInvalidArg;
    *sessionOut = 0;

    // Resolve the bookmark (1-based handle, as EnumBookmarks reports).
    int index = handle - 1;
    if (index < 0 || index >= Config.FTPServerList.Count)
        return ftpAutoInvalidArg;
    CFTPServer* server = Config.FTPServerList[index];
    if (server == NULL || server->Address == NULL || server->Address[0] == 0)
        return ftpAutoInvalidArg;

    // Build the session's credentials non-interactively. Never prompt: if a
    // stored password cannot be decrypted without the user, report it so the
    // caller (and ultimately the MCP client) learns the open needs interaction.
    char user[USER_MAX_SIZE];
    char password[PASSWORD_MAX_SIZE];
    password[0] = 0;
    if (server->AnonymousConnection)
    {
        CopyStr(user, USER_MAX_SIZE, FTP_ANONYMOUS);
        Config.GetAnonymousPasswd(password, PASSWORD_MAX_SIZE);
    }
    else
    {
        if (server->UserName == NULL || server->UserName[0] == 0)
            return ftpAutoInteractiveRequired; // no stored user -> the login needs the user
        CopyStr(user, USER_MAX_SIZE, server->UserName);

        if (server->EncryptedPassword == NULL || server->EncryptedPasswordSize == 0)
        {
            // No stored password: a non-anonymous login cannot proceed headless.
            return ftpAutoInteractiveRequired;
        }
        CSalamanderPasswordManagerAbstract* pm = SalamanderGeneral->GetSalamanderPasswordManager();
        // Decryptable without a prompt only if no master password gates it (the
        // same test the Connect dialog uses before decrypting silently).
        if (server->SavePassword && pm->IsUsingMasterPassword() && !pm->IsMasterPasswordSet())
            return ftpAutoInteractiveRequired; // master password locked
        char* plain = NULL;
        if (!pm->DecryptPassword(server->EncryptedPassword, server->EncryptedPasswordSize, &plain) ||
            plain == NULL)
            return ftpAutoInteractiveRequired; // cannot decrypt unattended
        CopyStr(password, PASSWORD_MAX_SIZE, plain);
        memset(plain, 0, strlen(plain)); // wipe the manager's copy of the secret
        SalamanderGeneral->Free(plain);
    }

    // Resolve effective connection parameters mirroring the panel's defaults.
    int usePassive = server->UsePassiveMode == 2 ? Config.PassiveMode : server->UsePassiveMode;
    int useCache = server->UseListingsCache == 2 ? (Config.UseListingsCache ? 1 : 0)
                                                 : server->UseListingsCache;
    int maxCon = FTPADMISSION_UNLIMITED;
    if (server->UseMaxConcurrentConnections == 1)
        maxCon = server->MaxConcurrentConnections;
    else if (server->UseMaxConcurrentConnections == 2 && Config.UseMaxConcurrentConnections)
        maxCon = Config.MaxConcurrentConnections;

    // Claim a free session slot and populate it under the lock.
    HANDLES(EnterCriticalSection(&SessionsCS));
    int slot = -1;
    for (int i = 0; i < FTPAUTO_MAX_SESSIONS; i++)
        if (!Sessions[i].InUse)
        {
            slot = i;
            break;
        }
    if (slot < 0)
    {
        HANDLES(LeaveCriticalSection(&SessionsCS));
        // Wipe the local plaintext before returning.
        memset(password, 0, sizeof(password));
        return ftpAutoInternalError; // no free session slot
    }
    CFtpAutoSession& sess = Sessions[slot];
    memset(&sess, 0, sizeof(sess));
    sess.InUse = true;
    CopyStr(sess.Host, HOST_MAX_SIZE, server->Address);
    sess.Port = (unsigned short)server->Port;
    CopyStr(sess.User, USER_MAX_SIZE, user);
    CopyStr(sess.Password, PASSWORD_MAX_SIZE, password);
    sess.UsePassiveMode = usePassive ? TRUE : FALSE;
    sess.EncryptControlConnection = server->EncryptControlConnection;
    sess.EncryptDataConnection = server->EncryptDataConnection;
    // Compression (MODE Z) is deliberately OFF for headless sessions. It is an
    // optional throughput optimization that must be negotiated per server: the
    // interactive panel negotiates it on its control connection BEFORE any
    // operation worker runs, so a server that rejects "MODE Z" has already made
    // the panel clear the flag (ctrlcon1.cpp) and the operation's workers inherit
    // MODE S. A headless worker is the first and only connection and performs no
    // such pre-negotiation; sending "MODE Z" to a server that answers 5xx stalls
    // its login (the worker, unlike the control connection, has no MODE-Z-reject
    // fallback). Plain MODE S lists and transfers every byte identically, so
    // forcing compression off maximizes compatibility at no correctness cost.
    // (A non-zero CompressData means "use MODE Z"; see datacon.h.)
    sess.CompressData = 0;
    sess.UseListingsCache = useCache ? TRUE : FALSE;
    sess.MaxConcurrentConnections = maxCon;
    CopyOptStr(sess.ListCommand, FTPCOMMAND_MAX_SIZE, server->ListCommand);
    CopyOptStr(sess.InitFTPCommands, FTPCOMMAND_MAX_SIZE, server->InitFTPCommands);
    CopyOptStr(sess.ServerType, SERVERTYPE_MAX_SIZE, server->ServerType);
    sess.Progress = progress;
    HANDLES(LeaveCriticalSection(&SessionsCS));

    memset(password, 0, sizeof(password)); // wipe the local plaintext copy
    *sessionOut = slot + 1;                 // 1-based public id
    return ftpAutoOK;
}

int ftpauto::CloseSession(int session)
{
    HANDLES(EnterCriticalSection(&SessionsCS));
    CFtpAutoSession* s = FindSessionLocked(session);
    if (s == NULL)
    {
        HANDLES(LeaveCriticalSection(&SessionsCS));
        return ftpAutoInvalidArg;
    }
    memset(s, 0, sizeof(*s)); // wipe the decrypted password and mark the slot free
    HANDLES(LeaveCriticalSection(&SessionsCS));
    return ftpAutoOK;
}

int ftpauto::Delete(int session, const char* remotePathUtf8, int flags, IFTPAutoProgress* progress)
{
    if (remotePathUtf8 == NULL || remotePathUtf8[0] == 0)
        return ftpAutoInvalidArg;

    // Copy the session data we need under the lock; the engine run below must
    // not hold SessionsCS (it can take seconds).
    CFtpAutoSession sess;
    IFTPAutoProgress* sessProgress;
    HANDLES(EnterCriticalSection(&SessionsCS));
    CFtpAutoSession* found = FindSessionLocked(session);
    if (found == NULL)
    {
        HANDLES(LeaveCriticalSection(&SessionsCS));
        return ftpAutoInvalidArg;
    }
    sess = *found; // copies the decrypted password into our stack frame only
    sessProgress = found->Progress;
    HANDLES(LeaveCriticalSection(&SessionsCS));
    if (progress == NULL)
        progress = sessProgress;

    char dir[FTP_MAX_PATH];
    char name[FTP_MAX_PATH];
    if (!SplitRemotePath(remotePathUtf8, dir, FTP_MAX_PATH, name, FTP_MAX_PATH))
    {
        memset(&sess, 0, sizeof(sess));
        return ftpAutoInvalidArg;
    }

    int result = ftpAutoInternalError;
    CFTPOperation* oper = new CFTPOperation;
    if (oper != NULL)
    {
        oper->SetEncryptControlConnection(sess.EncryptControlConnection);
        oper->SetEncryptDataConnection(sess.EncryptDataConnection);
        oper->SetCompressData(sess.CompressData);
        if (ApplyConnection(oper, sess))
        {
            char subject[FTP_MAX_PATH + 32];
            _snprintf_s(subject, _countof(subject), _TRUNCATE, "file \"%s\"", name);
            oper->SetBasicData(subject, sess.ServerType[0] != 0 ? sess.ServerType : NULL);
            // A single regular-file delete: no confirmations can apply, but pass
            // the "do it, never prompt" policy so the headless worker never parks
            // waiting for a confirmation (the MCP guard already gated the intent).
            oper->SetOperationDelete(dir, '/', FALSE /*srcPathCanChange*/, FALSE,
                                     NONEMPTYDIRDEL_DELETEIT, HIDDENFILEDEL_DELETEIT,
                                     HIDDENDIRDEL_DELETEIT);
            int operUID = -1;
            if (FTPOperationsList.AddOperation(oper, &operUID))
            {
                BOOL ok = FALSE;
                CFTPQueue* queue = new CFTPQueue;
                if (queue != NULL)
                {
                    CFTPQueueItemDel* item = new CFTPQueueItemDel;
                    if (item != NULL)
                    {
                        item->SetItem(-1, fqitDeleteFile, sqisWaiting, ITEMPR_OK, dir, name);
                        if (item->SetItemDel(0 /*not hidden*/) && queue->AddItem(item))
                            ok = TRUE;
                        else
                            delete item;
                    }
                    if (ok)
                    {
                        oper->SetChildItems(queue->GetCount(), 0, 0, 0);
                        oper->SetQueue(queue);
                        queue = NULL;
                    }
                    else
                        delete queue;
                }
                if (ok)
                    result = RunHeadlessOperation(operUID, oper, sess.MaxConcurrentConnections, progress);
                else
                {
                    FTPOperationsList.DeleteOperation(operUID, TRUE);
                    result = ftpAutoInternalError;
                }
                oper = NULL; // owned by FTPOperationsList now (deleted by the driver / DeleteOperation)
            }
        }
        if (oper != NULL)
            delete oper; // never added to the list
    }

    memset(&sess, 0, sizeof(sess)); // wipe our copy of the decrypted password
    return result;
}

int ftpauto::List(int session, const char* remotePathUtf8, IFTPListSink* sink)
{
    if (remotePathUtf8 == NULL || remotePathUtf8[0] == 0 || sink == NULL)
        return ftpAutoInvalidArg;

    // Copy the session data under the lock; the engine run below must not hold
    // SessionsCS (it can take seconds).
    CFtpAutoSession sess;
    IFTPAutoProgress* sessProgress;
    HANDLES(EnterCriticalSection(&SessionsCS));
    CFtpAutoSession* found = FindSessionLocked(session);
    if (found == NULL)
    {
        HANDLES(LeaveCriticalSection(&SessionsCS));
        return ftpAutoInvalidArg;
    }
    sess = *found; // copies the decrypted password into our stack frame only
    sessProgress = found->Progress;
    HANDLES(LeaveCriticalSection(&SessionsCS));

    int result = ftpAutoInternalError;
    CFtpAutoListCollector collector;
    CFTPOperation* oper = new CFTPOperation;
    if (oper != NULL)
    {
        oper->SetEncryptControlConnection(sess.EncryptControlConnection);
        oper->SetEncryptDataConnection(sess.EncryptDataConnection);
        oper->SetCompressData(sess.CompressData);
        if (ApplyConnection(oper, sess))
        {
            char subject[FTP_MAX_PATH + 32];
            _snprintf_s(subject, _countof(subject), _TRUNCATE, "list \"%s\"", remotePathUtf8);
            oper->SetBasicData(subject, sess.ServerType[0] != 0 ? sess.ServerType : NULL);
            // Configure a download operation only to reuse its directory
            // explore/listing path. The list callback (set below) makes the parse
            // report each child and enqueue nothing, so no file is ever created:
            // the target path and transfer mode are inert. NULL ASCII masks skips
            // the mask object entirely (transfer mode never matters here).
            if (oper->SetOperationCopyMoveDownload(TRUE /*isCopy*/, remotePathUtf8, '/',
                                                   FALSE /*srcPathCanChange*/, FALSE,
                                                   "." /*targetPath: inert*/, '\\', FALSE, FALSE,
                                                   NULL /*asciiFileMasks*/, FALSE /*autodetectTrMode*/,
                                                   FALSE /*useAsciiTransferMode*/, 0, 0, 0, 0, 0, 0, 0))
            {
                // Force LIST, never MLSD: the headless-list intercept lives only
                // in the LIST parse path, and LIST plus the server-type parsers
                // list every server this plug-in supports.
                oper->DisableMLSDForOperation();
                oper->SetListEntryProc(FtpAutoListCollectThunk, &collector);

                int operUID = -1;
                if (FTPOperationsList.AddOperation(oper, &operUID))
                {
                    BOOL ok = FALSE;
                    CFTPQueue* queue = new CFTPQueue;
                    if (queue != NULL)
                    {
                        CFTPQueueItemCopyMoveExplore* item = new CFTPQueueItemCopyMoveExplore;
                        if (item != NULL)
                        {
                            // Explore (list) exactly remotePathUtf8: Path is the
                            // directory, Name is empty, so the worker CWDs to it
                            // and lists it (FTPPathAppend(dir, "") yields dir) and,
                            // because the callback enqueues nothing, never descends
                            // into subdirectories. The target fields are inert.
                            //
                            // TGTDIRSTATE_READY, not _UNKNOWN: a download-explore in
                            // the _UNKNOWN state first runs an fdwtCreateDir disk job
                            // to materialize the local target directory BEFORE it
                            // connects (HandleEventInPreparingState). Headless listing
                            // writes nothing to disk, and the inert "." / "list"
                            // target would make that create fail, failing the item
                            // before any FTP connection is even attempted. Declaring
                            // the target ready skips the disk step entirely; because
                            // the list callback enqueues no children, the target is
                            // never touched afterwards either.
                            item->SetItemCopyMoveExplore("." /*tgtPath*/, "list" /*tgtName*/, TGTDIRSTATE_READY);
                            item->SetItem(-1, fqitCopyExploreDir, sqisWaiting, ITEMPR_OK, remotePathUtf8, "");
                            if (queue->AddItem(item))
                                ok = TRUE;
                            else
                                delete item;
                        }
                        if (ok)
                        {
                            oper->SetChildItems(queue->GetCount(), 0, 0, 0);
                            oper->SetQueue(queue);
                            queue = NULL;
                        }
                        else
                            delete queue;
                    }
                    if (ok)
                        result = RunHeadlessOperation(operUID, oper, sess.MaxConcurrentConnections, sessProgress);
                    else
                    {
                        FTPOperationsList.DeleteOperation(operUID, TRUE);
                        result = ftpAutoInternalError;
                    }
                    oper = NULL; // owned by FTPOperationsList now
                }
            }
        }
        if (oper != NULL)
            delete oper; // never added to the list
    }

    // The operation has finished and every worker is gone, so the collector is
    // now stable. Replay the entries to the sink on THIS (the List-calling)
    // thread, before returning, as IFTPListSink requires. Only a successful
    // listing reports entries; a partial/failed one reports none.
    if (result == ftpAutoOK)
    {
        if (collector.Failed())
            result = ftpAutoInternalError; // ran out of memory gathering entries
        else
        {
            for (int i = 0; i < collector.GetCount(); i++)
            {
                const CFtpAutoListEntry& e = collector.At(i);
                sink->AddEntry(e.Name, e.IsDir, e.Size, e.ModifiedUnixTime);
            }
        }
    }

    memset(&sess, 0, sizeof(sess)); // wipe our copy of the decrypted password
    return result;
}

int ftpauto::Download(int session, const char* remotePathUtf8, const char* localPathUtf8,
                      int flags, IFTPAutoProgress* progress)
{
    if (remotePathUtf8 == NULL || remotePathUtf8[0] == 0 ||
        localPathUtf8 == NULL || localPathUtf8[0] == 0)
        return ftpAutoInvalidArg;

    // Copy the session under the lock; the engine run below can take seconds and
    // must not hold SessionsCS.
    CFtpAutoSession sess;
    IFTPAutoProgress* sessProgress;
    HANDLES(EnterCriticalSection(&SessionsCS));
    CFtpAutoSession* found = FindSessionLocked(session);
    if (found == NULL)
    {
        HANDLES(LeaveCriticalSection(&SessionsCS));
        return ftpAutoInvalidArg;
    }
    sess = *found; // copies the decrypted password into our stack frame only
    sessProgress = found->Progress;
    HANDLES(LeaveCriticalSection(&SessionsCS));
    if (progress == NULL)
        progress = sessProgress;

    // Remote source: parent directory + file name (FTP '/' paths).
    char remoteDir[FTP_MAX_PATH];
    char remoteName[FTP_MAX_PATH];
    if (!SplitRemotePath(remotePathUtf8, remoteDir, FTP_MAX_PATH, remoteName, FTP_MAX_PATH))
    {
        memset(&sess, 0, sizeof(sess));
        return ftpAutoInvalidArg;
    }
    // Local target: directory + file name. The consumer supplies a Windows path
    // (the engine's \\?\-normalized long path); split on the last separator. A
    // std::string split avoids a fixed-buffer truncation on a long path -- the
    // download worker itself is \\?\-aware (operats5.cpp).
    std::string localFull = localPathUtf8;
    size_t sep = localFull.find_last_of("\\/");
    if (sep == std::string::npos || sep + 1 >= localFull.size())
    {
        memset(&sess, 0, sizeof(sess));
        return ftpAutoInvalidArg; // need a "dir\name" target, not a bare name or a trailing separator
    }
    std::string localDir = localFull.substr(0, sep);
    std::string localName = localFull.substr(sep + 1);

    // Headless conflict policy: with FTP_AUTO_FLAG_OVERWRITE an existing target is
    // overwritten, otherwise it is skipped (never prompt -- the MCP overwrite guard
    // already gated the intent). The worker is the only connection, so there is no
    // interactive fallback; every "ask the user" policy is replaced by a decisive,
    // non-prompting one. We always transfer in binary (no ASCII autodetect).
    const bool overwrite = (flags & FTP_AUTO_FLAG_OVERWRITE) != 0;
    const int faExists = overwrite ? FILEALREADYEXISTS_OVERWRITE : FILEALREADYEXISTS_SKIP;
    const int retryCreat = overwrite ? RETRYONCREATFILE_OVERWRITE : RETRYONCREATFILE_SKIP;
    const int retryResum = overwrite ? RETRYONRESUMFILE_OVERWRITE : RETRYONRESUMFILE_SKIP;

    int result = ftpAutoInternalError;
    CFTPOperation* oper = new CFTPOperation;
    if (oper != NULL)
    {
        oper->SetEncryptControlConnection(sess.EncryptControlConnection);
        oper->SetEncryptDataConnection(sess.EncryptDataConnection);
        oper->SetCompressData(sess.CompressData);
        if (ApplyConnection(oper, sess))
        {
            char subject[FTP_MAX_PATH + 32];
            _snprintf_s(subject, _countof(subject), _TRUNCATE, "download \"%s\"", remoteName);
            oper->SetBasicData(subject, sess.ServerType[0] != 0 ? sess.ServerType : NULL);
            if (oper->SetOperationCopyMoveDownload(TRUE /*isCopy*/, remoteDir, '/',
                                                   FALSE /*srcPathCanChange*/, FALSE,
                                                   localDir.c_str(), '\\', FALSE, FALSE,
                                                   NULL /*asciiFileMasks*/, FALSE /*autodetectTrMode*/,
                                                   FALSE /*useAsciiTransferMode*/,
                                                   CANNOTCREATENAME_SKIP, CANNOTCREATENAME_SKIP,
                                                   faExists, DIRALREADYEXISTS_JOIN,
                                                   retryCreat, retryResum, ASCIITRFORBINFILE_IGNORE))
            {
                int operUID = -1;
                if (FTPOperationsList.AddOperation(oper, &operUID))
                {
                    BOOL ok = FALSE;
                    CFTPQueue* queue = new CFTPQueue;
                    if (queue != NULL)
                    {
                        CFTPQueueItemCopyOrMove* item = new CFTPQueueItemCopyOrMove;
                        if (item != NULL)
                        {
                            item->SetItem(-1, fqitCopyFileOrFileLink, sqisWaiting, ITEMPR_OK, remoteDir, remoteName);
                            // Size unknown (-1,-1): the worker learns it from the
                            // server (SIZE/RETR). Binary transfer, target state
                            // unknown so existence is checked and the faExists
                            // policy above applies. No date/time to stamp.
                            CFTPDate emptyDate;
                            CFTPTime emptyTime;
                            memset(&emptyDate, 0, sizeof(emptyDate));
                            memset(&emptyTime, 0, sizeof(emptyTime));
                            item->SetItemCopyOrMove(localDir.c_str(), localName.c_str(),
                                                    CQuadWord(-1, -1) /*size unknown*/,
                                                    0 /*asciiTransferMode: binary*/, 1 /*sizeInBytes*/,
                                                    TGTFILESTATE_UNKNOWN, FALSE /*dateAndTimeValid*/,
                                                    emptyDate, emptyTime);
                            if (queue->AddItem(item))
                                ok = TRUE;
                            else
                                delete item;
                        }
                        if (ok)
                        {
                            oper->SetChildItems(queue->GetCount(), 0, 0, 0);
                            oper->SetQueue(queue);
                            queue = NULL;
                        }
                        else
                            delete queue;
                    }
                    if (ok)
                        result = RunHeadlessOperation(operUID, oper, sess.MaxConcurrentConnections, progress);
                    else
                    {
                        FTPOperationsList.DeleteOperation(operUID, TRUE);
                        result = ftpAutoInternalError;
                    }
                    oper = NULL; // owned by FTPOperationsList now
                }
            }
        }
        if (oper != NULL)
            delete oper; // never added to the list
    }

    memset(&sess, 0, sizeof(sess)); // wipe our copy of the decrypted password
    return result;
}

int ftpauto::Upload(int session, const char* localPathUtf8, const char* remotePathUtf8,
                    int flags, IFTPAutoProgress* progress)
{
    if (localPathUtf8 == NULL || localPathUtf8[0] == 0 ||
        remotePathUtf8 == NULL || remotePathUtf8[0] == 0)
        return ftpAutoInvalidArg;

    // Copy the session under the lock; the engine run below can take seconds and
    // must not hold SessionsCS (identical discipline to Download).
    CFtpAutoSession sess;
    IFTPAutoProgress* sessProgress;
    HANDLES(EnterCriticalSection(&SessionsCS));
    CFtpAutoSession* found = FindSessionLocked(session);
    if (found == NULL)
    {
        HANDLES(LeaveCriticalSection(&SessionsCS));
        return ftpAutoInvalidArg;
    }
    sess = *found; // copies the decrypted password into our stack frame only
    sessProgress = found->Progress;
    HANDLES(LeaveCriticalSection(&SessionsCS));
    if (progress == NULL)
        progress = sessProgress;

    // Remote target: parent directory + file name (FTP '/' paths).
    char remoteDir[FTP_MAX_PATH];
    char remoteName[FTP_MAX_PATH];
    if (!SplitRemotePath(remotePathUtf8, remoteDir, FTP_MAX_PATH, remoteName, FTP_MAX_PATH))
    {
        memset(&sess, 0, sizeof(sess));
        return ftpAutoInvalidArg;
    }
    // Local source: directory + file name. Split a (possibly long \\?\) Windows
    // path on the last separator; the upload worker is \\?\-aware (operats5.cpp).
    std::string localFull = localPathUtf8;
    size_t sep = localFull.find_last_of("\\/");
    if (sep == std::string::npos || sep + 1 >= localFull.size())
    {
        memset(&sess, 0, sizeof(sess));
        return ftpAutoInvalidArg; // need a "dir\name" source, not a bare name or a trailing separator
    }
    std::string localDir = localFull.substr(0, sep);
    std::string localName = localFull.substr(sep + 1);

    // Size the local file up front so the engine's total/progress is accurate
    // (the worker opens the file regardless). A stat failure is non-fatal: the
    // transfer can still proceed with an unknown size.
    CQuadWord localSize(0, 0);
    DWORD sizeErr = NO_ERROR;
    SalamanderGeneral->SalGetFileSize2(localPathUtf8, localSize, &sizeErr);

    // Headless conflict policy mirrors Download and uses the SAME constant family
    // the interactive upload feeds from Config.Upload* (ftp.cpp): with
    // FTP_AUTO_FLAG_OVERWRITE an existing target is overwritten, otherwise skipped
    // -- never prompt. Binary transfer only.
    const bool overwrite = (flags & FTP_AUTO_FLAG_OVERWRITE) != 0;
    const int faExists = overwrite ? FILEALREADYEXISTS_OVERWRITE : FILEALREADYEXISTS_SKIP;
    const int retryCreat = overwrite ? RETRYONCREATFILE_OVERWRITE : RETRYONCREATFILE_SKIP;
    const int retryResum = overwrite ? RETRYONRESUMFILE_OVERWRITE : RETRYONRESUMFILE_SKIP;

    int result = ftpAutoInternalError;
    CFTPOperation* oper = new CFTPOperation;
    if (oper != NULL)
    {
        oper->SetEncryptControlConnection(sess.EncryptControlConnection);
        oper->SetEncryptDataConnection(sess.EncryptDataConnection);
        oper->SetCompressData(sess.CompressData);
        if (ApplyConnection(oper, sess))
        {
            char subject[FTP_MAX_PATH + 32];
            _snprintf_s(subject, _countof(subject), _TRUNCATE, "upload \"%s\"", remoteName);
            oper->SetBasicData(subject, sess.ServerType[0] != 0 ? sess.ServerType : NULL);
            if (oper->SetOperationCopyMoveUpload(TRUE /*isCopy*/, localDir.c_str(), '\\',
                                                 FALSE /*srcPathCanChange*/, FALSE,
                                                 remoteDir, '/', FALSE, FALSE,
                                                 NULL /*asciiFileMasks*/, FALSE /*autodetectTrMode*/,
                                                 FALSE /*useAsciiTransferMode*/,
                                                 CANNOTCREATENAME_SKIP, CANNOTCREATENAME_SKIP,
                                                 faExists, DIRALREADYEXISTS_JOIN,
                                                 retryCreat, retryResum, ASCIITRFORBINFILE_IGNORE))
            {
                int operUID = -1;
                if (FTPOperationsList.AddOperation(oper, &operUID))
                {
                    BOOL ok = FALSE;
                    CFTPQueue* queue = new CFTPQueue;
                    if (queue != NULL)
                    {
                        CFTPQueueItemCopyOrMoveUpload* item = new CFTPQueueItemCopyOrMoveUpload;
                        if (item != NULL)
                        {
                            item->SetItem(-1, fqitUploadCopyFile, sqisWaiting, ITEMPR_OK, localDir.c_str(), localName.c_str());
                            // Target state unknown so the faExists policy above
                            // governs an existing remote file; binary transfer.
                            item->SetItemCopyOrMoveUpload(remoteDir, remoteName, localSize,
                                                          0 /*asciiTransferMode: binary*/,
                                                          UPLOADTGTFILESTATE_UNKNOWN);
                            if (queue->AddItem(item))
                                ok = TRUE;
                            else
                                delete item;
                        }
                        if (ok)
                        {
                            oper->SetChildItems(queue->GetCount(), 0, 0, 0);
                            oper->AddToTotalSize(localSize, TRUE);
                            oper->SetQueue(queue);
                            queue = NULL;
                        }
                        else
                            delete queue;
                    }
                    if (ok)
                        result = RunHeadlessOperation(operUID, oper, sess.MaxConcurrentConnections, progress);
                    else
                    {
                        FTPOperationsList.DeleteOperation(operUID, TRUE);
                        result = ftpAutoInternalError;
                    }
                    oper = NULL; // owned by FTPOperationsList now
                }
            }
        }
        if (oper != NULL)
            delete oper; // never added to the list
    }

    memset(&sess, 0, sizeof(sess)); // wipe our copy of the decrypted password
    return result;
}

int ftpauto::MakeDir(int session, const char* remotePathUtf8)
{
    if (remotePathUtf8 == NULL || remotePathUtf8[0] == 0)
        return ftpAutoInvalidArg;

    // Copy the session under the lock; the engine run below can take seconds and
    // must not hold SessionsCS (identical discipline to the transfer methods).
    CFtpAutoSession sess;
    IFTPAutoProgress* sessProgress;
    HANDLES(EnterCriticalSection(&SessionsCS));
    CFtpAutoSession* found = FindSessionLocked(session);
    if (found == NULL)
    {
        HANDLES(LeaveCriticalSection(&SessionsCS));
        return ftpAutoInvalidArg;
    }
    sess = *found; // copies the decrypted password into our stack frame only
    sessProgress = found->Progress;
    HANDLES(LeaveCriticalSection(&SessionsCS));

    // Remote target: parent directory + leaf (FTP '/' paths). The parent must
    // already exist; the worker CWDs to it and issues MKD <leaf>. (Creating
    // intermediate parents is a later refinement; a single level satisfies the
    // acceptance case and the engine reports {created}.)
    char remoteDir[FTP_MAX_PATH];
    char remoteName[FTP_MAX_PATH];
    if (!SplitRemotePath(remotePathUtf8, remoteDir, FTP_MAX_PATH, remoteName, FTP_MAX_PATH))
    {
        memset(&sess, 0, sizeof(sess));
        return ftpAutoInvalidArg;
    }

    // The operation engine has no standalone "create directory" queue item: the
    // only headless MKD path is an upload-explore of a LOCAL directory, whose
    // worker (operatsa.cpp fwssWorkUploadCreateDir) CWDs to the target parent and
    // sends MKD for the target leaf before descending. So point an upload-explore
    // at a throwaway EMPTY local directory: the remote directory is created and,
    // the source being empty, nothing is transferred into it. The CFTPOperation's
    // own disk listing enumerates the (empty) source, so no child item is needed.
    // Resolve the process temp directory as UTF-8 -- the engine treats local
    // transfer paths as UTF-8 (like the Download/Upload drivers above), and a
    // non-ASCII %TEMP% must round-trip. GetTempPathW with a dynamically sized
    // std::wstring avoids a fixed MAX_PATH buffer (prohibited repo-wide; the local
    // transfer boundary stays variable-length, as the other drivers do).
    std::wstring tempW;
    DWORD tpNeed = GetTempPathW(0, NULL); // required length incl. terminator
    if (tpNeed != 0)
    {
        tempW.resize(tpNeed);
        DWORD tpGot = GetTempPathW(tpNeed, &tempW[0]);
        if (tpGot == 0 || tpGot >= tpNeed)
            tempW.clear();
        else
            tempW.resize(tpGot);
    }
    while (!tempW.empty() && (tempW.back() == L'\\' || tempW.back() == L'/'))
        tempW.pop_back(); // SetOperationCopyMoveUpload appends '\' + leaf itself
    std::string tempParent;
    if (!tempW.empty())
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, tempW.c_str(), (int)tempW.size(), NULL, 0, NULL, NULL);
        if (n > 0)
        {
            tempParent.resize((size_t)n);
            WideCharToMultiByte(CP_UTF8, 0, tempW.c_str(), (int)tempW.size(), &tempParent[0], n, NULL, NULL);
        }
    }
    if (tempParent.empty())
    {
        memset(&sess, 0, sizeof(sess));
        return ftpAutoLocalIOError; // no usable temp directory to stage in
    }

    // A unique empty staging directory. UTF-8 in, created through the plug-in's
    // UTF-8 CreateDirectory wrapper so a non-ASCII %TEMP% works and the engine's
    // own UTF-8 enumeration finds it.
    std::string leaf, fullTemp;
    bool made = false;
    for (int attempt = 0; attempt < 64 && !made; attempt++)
    {
        leaf = "mcpmkd_" + std::to_string((unsigned long long)GetCurrentProcessId()) + "_" +
               std::to_string((unsigned long long)GetTickCount64()) + "_" + std::to_string(attempt);
        fullTemp = tempParent + "\\" + leaf;
        if (CreateDirectoryUtf8Local(fullTemp.c_str(), NULL))
            made = true;
        else if (GetLastError() != ERROR_ALREADY_EXISTS)
            break; // a real failure (not a name clash) -> stop retrying
    }
    if (!made)
    {
        memset(&sess, 0, sizeof(sess));
        return ftpAutoLocalIOError; // could not stage an empty source directory
    }

    int result = ftpAutoInternalError;
    CFTPOperation* oper = new CFTPOperation;
    if (oper != NULL)
    {
        oper->SetEncryptControlConnection(sess.EncryptControlConnection);
        oper->SetEncryptDataConnection(sess.EncryptDataConnection);
        oper->SetCompressData(sess.CompressData);
        if (ApplyConnection(oper, sess))
        {
            char subject[FTP_MAX_PATH + 32];
            _snprintf_s(subject, _countof(subject), _TRUNCATE, "mkdir \"%s\"", remoteName);
            oper->SetBasicData(subject, sess.ServerType[0] != 0 ? sess.ServerType : NULL);
            // DIRALREADYEXISTS_JOIN makes an existing target a (idempotent) success
            // rather than an error; the non-prompting SKIP policies keep the worker
            // from ever parking for input. No files are ever enqueued, so the file
            // conflict/retry constants are inert.
            if (oper->SetOperationCopyMoveUpload(TRUE /*isCopy*/, tempParent.c_str(), '\\',
                                                 FALSE /*srcPathCanChange*/, FALSE,
                                                 remoteDir, '/', FALSE, FALSE,
                                                 NULL /*asciiFileMasks*/, FALSE /*autodetectTrMode*/,
                                                 FALSE /*useAsciiTransferMode*/,
                                                 CANNOTCREATENAME_SKIP, CANNOTCREATENAME_SKIP,
                                                 FILEALREADYEXISTS_SKIP, DIRALREADYEXISTS_JOIN,
                                                 RETRYONCREATFILE_SKIP, RETRYONRESUMFILE_SKIP,
                                                 ASCIITRFORBINFILE_IGNORE))
            {
                int operUID = -1;
                if (FTPOperationsList.AddOperation(oper, &operUID))
                {
                    BOOL ok = FALSE;
                    CFTPQueue* queue = new CFTPQueue;
                    if (queue != NULL)
                    {
                        CFTPQueueItemCopyMoveUploadExplore* item = new CFTPQueueItemCopyMoveUploadExplore;
                        if (item != NULL)
                        {
                            // Source (SetItem path/name) = the empty local dir to
                            // explore; target (SetItemCopyMoveUploadExplore) = the
                            // remote parent + leaf to create.
                            item->SetItem(-1, fqitUploadCopyExploreDir, sqisWaiting, ITEMPR_OK, tempParent.c_str(), leaf.c_str());
                            item->SetItemCopyMoveUploadExplore(remoteDir, remoteName, UPLOADTGTDIRSTATE_UNKNOWN);
                            if (queue->AddItem(item))
                                ok = TRUE;
                            else
                                delete item;
                        }
                        if (ok)
                        {
                            oper->SetChildItems(queue->GetCount(), 0, 0, 0);
                            oper->SetQueue(queue);
                            queue = NULL;
                        }
                        else
                            delete queue;
                    }
                    if (ok)
                        result = RunHeadlessOperation(operUID, oper, sess.MaxConcurrentConnections, sessProgress);
                    else
                    {
                        FTPOperationsList.DeleteOperation(operUID, TRUE);
                        result = ftpAutoInternalError;
                    }
                    oper = NULL; // owned by FTPOperationsList now
                }
            }
        }
        if (oper != NULL)
            delete oper; // never added to the list
    }

    RemoveDirectoryUtf8Local(fullTemp.c_str()); // best-effort cleanup of the empty stage dir
    memset(&sess, 0, sizeof(sess));             // wipe our copy of the decrypted password
    return result;
}
