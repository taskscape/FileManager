// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// CMainThreadMarshaller (see main_thread_marshaller.h): the host half of the FTP
// main-thread hop. A message-only window on the owning thread receives a private
// window message carrying an owned, reference-counted job; Run posts it and waits
// on the job's completion event (bounded, and also woken by SignalShutdown), so the
// hop never deadlocks against a main thread that has stopped pumping during
// teardown and never leaves a stack reference exposed to a late window-procedure
// run (PR #67 C4 / T4.2 / mcp-spec.md C.4).
//
//****************************************************************************

#include "precomp.h"

#include "server/main_thread_marshaller.h"

#include <memory>

namespace
{

// The window class is scoped to the plug-in module and reused across Start/Stop
// cycles; only the instance that registered it unregisters it (see the dtor).
const wchar_t* const MCP_MARSHALLER_CLASS = L"SalMcpMainThreadMarshaller";

// Private marshal message: lParam is a 'std::shared_ptr<MarshalJob>*' the window
// procedure takes ownership of and deletes. Kept inside the WM_APP range so it
// cannot collide with any system message delivered to the message-only window.
const UINT MCP_WM_RUN = WM_APP + 0x4D; // 'M' for marshal

// One unit of marshalled work plus the event the caller waits on. The job is
// co-owned by the waiting Run (while it waits) and by the posted message (until the
// window procedure runs it), so whichever side finishes last frees it: a late run
// after a timed-out Run is still memory-safe (PR #67 C4). The event is owned here
// and closed when the last reference drops.
struct MarshalJob
{
    explicit MarshalJob(std::function<void()> f)
        : fn(std::move(f)), done(CreateEventW(NULL, TRUE /*manual-reset*/, FALSE, NULL))
    {
    }
    ~MarshalJob()
    {
        if (done != NULL)
            CloseHandle(done);
    }
    MarshalJob(const MarshalJob&) = delete;
    MarshalJob& operator=(const MarshalJob&) = delete;

    std::function<void()> fn;
    HANDLE done;
};

} // namespace

LRESULT CALLBACK CMainThreadMarshaller::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == MCP_WM_RUN)
    {
        // Take sole ownership of the reference the sender handed us, then run on the
        // owning thread. The shared_ptr keeps the job (and its captures, which are
        // self-contained by contract) alive even if the sender already timed out and
        // released its own reference, so this never touches freed memory (PR #67 C4).
        std::shared_ptr<MarshalJob>* holder = reinterpret_cast<std::shared_ptr<MarshalJob>*>(lParam);
        std::shared_ptr<MarshalJob> job = *holder;
        delete holder;
        if (job)
        {
            if (job->fn)
                job->fn();
            if (job->done != NULL)
                SetEvent(job->done);
        }
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

CMainThreadMarshaller::CMainThreadMarshaller(HINSTANCE module)
    : Module(module), ClassAtom(0), Window(NULL), ShutdownEvent(NULL)
{
    // Manual-reset shutdown event, created first so Run can always wait on it; a
    // failure here leaves IsValid() false and Run a no-op.
    ShutdownEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &CMainThreadMarshaller::WndProc;
    wc.hInstance = Module;
    wc.lpszClassName = MCP_MARSHALLER_CLASS;

    ClassAtom = RegisterClassExW(&wc);
    // ERROR_CLASS_ALREADY_EXISTS means a prior instance's class is still registered
    // (ClassAtom stays 0 so we will not unregister someone else's class); any other
    // failure leaves the object invalid and Run a no-op.
    if (ClassAtom == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return;

    // Message-only window (HWND_MESSAGE): no UI, no taskbar entry; it is serviced by
    // the owning thread's existing message pump, which is exactly where FTP state
    // may be touched.
    Window = CreateWindowExW(0, MCP_MARSHALLER_CLASS, L"", 0, 0, 0, 0, 0,
                             HWND_MESSAGE, NULL, Module, NULL);
}

CMainThreadMarshaller::~CMainThreadMarshaller()
{
    // Unblock any caller that is still waiting before we tear the window down, then
    // reclaim any job that was posted but never dispatched (so its control block is
    // not leaked when the window goes away). Both run on the owning thread, after the
    // listener has joined the operation workers, so nothing races this teardown.
    if (ShutdownEvent != NULL)
        SetEvent(ShutdownEvent);
    if (Window != NULL)
    {
        DrainPendingJobs();
        DestroyWindow(Window);
        Window = NULL;
    }
    // Only the instance that actually registered the class removes it, so a
    // concurrent-but-expected "already exists" path never unregisters a class still
    // in use elsewhere.
    if (ClassAtom != 0)
        UnregisterClassW(MCP_MARSHALLER_CLASS, Module);
    if (ShutdownEvent != NULL)
    {
        CloseHandle(ShutdownEvent);
        ShutdownEvent = NULL;
    }
}

void CMainThreadMarshaller::DrainPendingJobs()
{
    // Remove and discard any MCP_WM_RUN still queued for our window: set each job's
    // completion event (so a waiter, if any remained, would not hang) and free the
    // holder without running the work -- we are shutting down and the FTP state the
    // job would touch is about to be released.
    MSG msg;
    while (PeekMessageW(&msg, Window, MCP_WM_RUN, MCP_WM_RUN, PM_REMOVE))
    {
        std::shared_ptr<MarshalJob>* holder =
            reinterpret_cast<std::shared_ptr<MarshalJob>*>(msg.lParam);
        if (holder != NULL)
        {
            if (*holder && (*holder)->done != NULL)
                SetEvent((*holder)->done);
            delete holder;
        }
    }
}

void CMainThreadMarshaller::SignalShutdown()
{
    if (ShutdownEvent != NULL)
        SetEvent(ShutdownEvent);
}

bool CMainThreadMarshaller::Run(std::function<void()> job, unsigned int timeoutMs)
{
    if (Window == NULL || ShutdownEvent == NULL)
        return false;

    auto work = std::make_shared<MarshalJob>(std::move(job));
    if (work->done == NULL)
        return false; // no completion event: cannot wait safely, so decline the hop

    // Post an extra reference to the window procedure; it deletes this holder after
    // running (or the dtor drain reclaims it). Posting (not sending) means we never
    // block the owning thread, and the job outlives a timed-out wait (PR #67 C4).
    std::shared_ptr<MarshalJob>* holder = new std::shared_ptr<MarshalJob>(work);
    if (!PostMessageW(Window, MCP_WM_RUN, 0, reinterpret_cast<LPARAM>(holder)))
    {
        delete holder; // never queued, so the window procedure will not free it
        return false;
    }

    // Wait for completion OR shutdown, bounded by timeoutMs. Completion means the
    // job ran on the owning thread; a shutdown or timeout means it did not (yet) --
    // the caller yields ftpUnavailable and the still-live job is harmless if it runs
    // later. ShutdownEvent is checked by waiting on it alongside the completion event.
    HANDLE waits[2] = { work->done, ShutdownEvent };
    DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeoutMs);
    return w == WAIT_OBJECT_0;
}
