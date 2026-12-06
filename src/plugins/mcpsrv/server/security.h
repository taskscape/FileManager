// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Security primitives for the MCP Server loopback listener (mcp-spec.md C.6):
// session-token minting via Windows CNG and the loopback-only peer check that
// backs the "127.0.0.1 only" transport guarantee (C.6.1/C.6.2). Kept separate
// from the listener so later phases can add the root allowlist and guards here
// without touching the socket code (source layout in mcp-spec.md C.2.2).
//
//****************************************************************************

#pragma once

// winsock2.h is included before any windows.h-provided winsock.h because
// precomp.h defines WIN32_LEAN_AND_MEAN; sockaddr types are needed here.
#include <winsock2.h>
#include <ws2tcpip.h>

// Length of the hex-encoded session token, excluding the terminating NUL.
// 32 random bytes -> 64 hex characters (mcp-spec.md C.6.2: the token must be
// cryptographically random and long enough that it cannot be guessed).
#define MCP_TOKEN_HEX_LEN 64

// Mints a cryptographically random session token into 'hexOut' as a NUL-terminated
// lower-case hex string. 'hexOutSize' must be at least MCP_TOKEN_HEX_LEN + 1.
// Returns TRUE on success; on failure 'hexOut' is set to an empty string so a
// caller can never accidentally start the server with a predictable token.
BOOL McpMintSessionToken(char* hexOut, int hexOutSize);

// Returns TRUE only when 'addr' is an IPv4 (127.0.0.0/8) or IPv6 (::1) loopback
// address. Any other peer must be refused immediately (mcp-spec.md C.6.1).
BOOL McpIsLoopbackSockAddr(const sockaddr* addr, int addrLen);
