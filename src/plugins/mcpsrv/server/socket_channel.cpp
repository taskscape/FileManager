// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Loopback-socket IByteChannel (see socket_channel.h). Thin recv/send adapter;
// all HTTP framing, auth, and dispatch live in http_server.cpp above it.
//
//****************************************************************************

#include "server/socket_channel.h"

// ws2_32.lib is already a project link input (listener.cpp documents it); the
// pragma keeps the dependency visible at the use site and lets the standalone
// probe link without a separate /link argument.
#pragma comment(lib, "ws2_32.lib")

namespace mcp
{

int CSocketByteChannel::Read(char* buf, int len)
{
    if (buf == nullptr || len <= 0)
        return 0;
    // One recv per call; HandleConnection loops until it has the whole request.
    // SOCKET_ERROR (including WSAETIMEDOUT from the listener's SO_RCVTIMEO) maps
    // to <0 so a stalled or broken peer ends the read rather than spinning.
    int r = recv(Sock, buf, len, 0);
    if (r == SOCKET_ERROR)
        return -1;
    return r; // >0 data, 0 orderly close
}

bool CSocketByteChannel::WriteAll(const char* buf, int len)
{
    if (len < 0)
        return false;
    int sent = 0;
    while (sent < len)
    {
        // send may write fewer bytes than asked; loop until all are gone or the
        // peer closes. 0 is not expected from a blocking stream socket, but treat
        // it as failure rather than looping forever.
        int w = send(Sock, buf + sent, len - sent, 0);
        if (w == SOCKET_ERROR || w <= 0)
            return false;
        sent += w;
    }
    return true;
}

} // namespace mcp
