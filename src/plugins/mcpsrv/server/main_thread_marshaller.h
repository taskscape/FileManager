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
// plug-in's config- and socket-pump-owning thread (mcp-spec.md C.4 threading,
// T4.2). It is the host half of the marshalling split: CMarshalledFtpOps (the
// SDK-free, unit-tested decorator) calls Run; Run performs the actual main-thread
// hop here.
//
// Deadlock safety: Run uses SendMessageTimeout, not SendMessage. During shutdown
// the main thread stops pumping (it is inside the listener's cooperative worker
// join), so a plain SendMessage from the worker would block forever while the
// join blocks the main thread -- a classic cross-thread deadlock. The bounded
// SendMessageTimeout returns false within the timeout instead, the worker then
// yields ftpUnavailable, finishes, and the join completes.
//
// Host-only (never compiled into a probe): it uses the plug-in PCH like the rest
// of the host layer. Construct and destroy on the owning (main) thread; Run may
// be called from any thread.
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
    bool IsValid() const { return Window != NULL; }

    // Runs 'fn' on the owning thread and blocks the caller until it completes or
    // 'timeoutMs' elapses; returns true iff fn ran. Thread-safe; deadlock-safe (see
    // the file header). 'fn' is referenced for the duration of the (blocking) call,
    // so it may capture by reference and receive results through those captures.
    bool Run(const std::function<void()>& fn, unsigned int timeoutMs);

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    HINSTANCE Module;
    ATOM ClassAtom; // non-zero iff THIS instance registered the window class
    HWND Window;    // message-only window on the owning thread (NULL when invalid)
};
