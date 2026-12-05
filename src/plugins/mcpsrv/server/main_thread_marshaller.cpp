// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// CMainThreadMarshaller (see main_thread_marshaller.h): the host half of the
// IFtpOps main-thread hop. A message-only window on the owning thread receives a
// private window message carrying a pointer to the std::function to run; Run posts
// it with SendMessageTimeout, so the call is bounded and never deadlocks against a
// main thread that has stopped pumping during shutdown (T4.2 / mcp-spec.md C.4).
//
//****************************************************************************

#include "precomp.h"

#include "server/main_thread_marshaller.h"

namespace
{

// The window class is scoped to the plug-in module and reused across Start/Stop
// cycles; only the instance that registered it unregisters it (see the dtor).
const wchar_t* const MCP_MARSHALLER_CLASS = L"SalMcpMainThreadMarshaller";

// Private marshal message: lParam is a 'const std::function<void()>*' to invoke on
// the owning thread. Kept inside the WM_APP range so it cannot collide with any
// system message delivered to the message-only window.
const UINT MCP_WM_RUN = WM_APP + 0x4D; // 'M' for marshal

} // namespace

LRESULT CALLBACK CMainThreadMarshaller::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == MCP_WM_RUN)
    {
        // The task is owned by the (blocked) caller for the whole SendMessageTimeout
        // call, so this reference stays valid while we run it on the owning thread.
        const std::function<void()>* task = reinterpret_cast<const std::function<void()>*>(lParam);
        if (task != NULL && *task)
            (*task)();
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

CMainThreadMarshaller::CMainThreadMarshaller(HINSTANCE module)
    : Module(module), ClassAtom(0), Window(NULL)
{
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
    if (Window != NULL)
        DestroyWindow(Window);
    // Only the instance that actually registered the class removes it, so a
    // concurrent-but-expected "already exists" path never unregisters a class still
    // in use elsewhere.
    if (ClassAtom != 0)
        UnregisterClassW(MCP_MARSHALLER_CLASS, Module);
}

bool CMainThreadMarshaller::Run(const std::function<void()>& fn, unsigned int timeoutMs)
{
    if (Window == NULL)
        return false;

    DWORD_PTR result = 0;
    // SMTO_ABORTIFHUNG: if the owning thread is not pumping (shutdown join), return
    // within 'timeoutMs' rather than blocking forever -- this is what makes the hop
    // deadlock-safe against the listener's cooperative worker join.
    LRESULT delivered = SendMessageTimeoutW(Window, MCP_WM_RUN, 0,
                                            reinterpret_cast<LPARAM>(&fn),
                                            SMTO_ABORTIFHUNG, timeoutMs, &result);
    return delivered != 0;
}
