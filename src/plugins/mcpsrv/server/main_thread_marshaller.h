// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Runs work on the thread that created it (the plug-in's main / UI thread) via a
// message-only window, so an MCP operation worker can hop a call onto the FTP
// plug-in's config-owning thread (mcp-spec.md C.4 threading, T4.2). It is the host
// half of the marshalling split: the FTP bridge (CFtpOpsBridge) calls Run only for
// the config-affine, non-blocking steps (OpenSession / CloseSession / bookmark
// enumeration, ftpautomation.h THREADING); the blocking transfer itself runs on
// the caller's worker thread and never comes here.
//
// Lifetime safety (PR #67 C4). Run POSTS an owned, reference-counted job and waits
// on its completion event, rather than passing a stack reference into a blocking
// SendMessageTimeout. The earlier SendMessageTimeout form could return on timeout
// while the window procedure was still (or about to start) running, after which the
// caller's stack-captured task was destroyed -- a use-after-free. Now the job and
// everything it needs are co-owned by the job and the posted message, so a late
// window-procedure run can never touch freed memory; a timed-out caller simply
// stops waiting. Callers must therefore make the job self-contained: capture only
// by value / shared ownership, never a reference to the caller's stack (see
// ftpops_bridge.cpp), because the job may still execute after Run has returned.
//
// Deadlock safety: the wait is bounded (timeoutMs) and also wakes on SignalShutdown,
// so a worker never blocks forever against a main thread that has stopped pumping
// during teardown (it is inside the listener's cooperative worker join). On either
// wake Run returns false and the caller yields "ftpUnavailable".
//
// Host-only (never compiled into a probe): it uses the plug-in PCH like the rest of
// the host layer. Construct and destroy on the owning (main) thread; Run and
// SignalShutdown may be called from any thread.
//
//****************************************************************************

#pragma once

#include <windows.h>

#include <functional>

class CMainThreadMarshaller
{
public:
    // 'module' owns the window class (the plug-in HINSTANCE), so the class is
    // scoped to this DLL and unregistered cleanly on teardown.
    explicit CMainThreadMarshaller(HINSTANCE module);
    ~CMainThreadMarshaller();

    CMainThreadMarshaller(const CMainThreadMarshaller&) = delete;
    CMainThreadMarshaller& operator=(const CMainThreadMarshaller&) = delete;

    // True once the message window exists; false means construction failed and Run
    // will always return false (the caller then treats FTP as unavailable).
    bool IsValid() const { return Window != NULL && ShutdownEvent != NULL; }

    // Runs 'job' on the owning thread and blocks the caller until it completes,
    // 'timeoutMs' elapses, or SignalShutdown fires; returns true iff the job ran to
    // completion on the owning thread. Thread-safe; deadlock-safe (see the header).
    // The job is MOVED into an owned, reference-counted control block, so it may
    // outlive this call -- capture only by value/shared ownership, never a reference
    // to the caller's stack (PR #67 C4).
    bool Run(std::function<void()> job, unsigned int timeoutMs);

    // Wake every current and future Run immediately with false, so pending hops do
    // not wait out their timeout while the owning thread tears the server down
    // (called by the listener's Stop before it joins the operation workers). Once
    // signalled the marshaller stays "shutting down" for the rest of its life.
    void SignalShutdown();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // Drains any still-queued jobs on the owning thread without running them, so a
    // posted-but-never-dispatched job cannot leak its control block when the window
    // is destroyed during teardown.
    void DrainPendingJobs();

    HINSTANCE Module;
    ATOM ClassAtom;      // non-zero iff THIS instance registered the window class
    HWND Window;         // message-only window on the owning thread (NULL when invalid)
    HANDLE ShutdownEvent; // manual-reset; set by SignalShutdown to unblock every Run
};
