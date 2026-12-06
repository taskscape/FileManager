// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Loopback-socket backing for the HTTP endpoint's IByteChannel seam
// (mcp-spec.md C.6.1 transport). CMcpHttpServer::HandleConnection reads and
// writes through IByteChannel only; this adapter maps those two calls onto a
// single connected (already accepted) Winsock SOCKET, so the exact same server
// logic runs over a real loopback connection here and over an in-memory buffer
// in the T4 probe. The socket's blocking/timeout behaviour is the caller's to
// set: the listener arms SO_RCVTIMEO before handing the socket in, so a client
// that connects and then stalls cannot pin the accept worker forever.
//
// SDK-free on purpose (only <winsock2.h> plus the host-independent engine
// headers via http_server.h) and built with PrecompiledHeader=NotUsing, like
// the engine, the FTP bridge, and the HTTP server itself, so the same source
// also compiles into tools/mcp_http_socket_probe.cpp. Do not add precomp.h or
// plug-in SDK includes here.
//
//****************************************************************************

#pragma once

// winsock2.h before any windows.h so the modern Winsock headers win; this unit
// never includes windows.h, and http_server.h below is pure standard library.
#include <winsock2.h>

#include "server/http_server.h" // mcp::IByteChannel

namespace mcp
{

// IByteChannel over one connected loopback socket. Non-owning: the caller
// (listener or probe) owns the SOCKET and closes it after HandleConnection
// returns, so the Connection: close teardown and any lingering flush stay with
// the owner, not the channel.
class CSocketByteChannel : public IByteChannel
{
public:
    explicit CSocketByteChannel(SOCKET sock) : Sock(sock) {}

    // recv one chunk: >0 bytes, 0 on an orderly peer close, <0 on error or a
    // SO_RCVTIMEO timeout (HandleConnection treats <0 as a dead connection and
    // stops, which is the correct response to a stalled client).
    int Read(char* buf, int len) override;

    // send exactly 'len' bytes, looping over short writes; false if the peer
    // went away mid-write.
    bool WriteAll(const char* buf, int len) override;

private:
    SOCKET Sock; // non-owning connected socket
};

} // namespace mcp
