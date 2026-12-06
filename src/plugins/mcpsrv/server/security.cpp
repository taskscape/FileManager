// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Session-token minting (Windows CNG) and loopback peer validation for the
// MCP Server (mcp-spec.md C.6.1/C.6.2). Host-facing file: uses the plug-in PCH.
//
//****************************************************************************

#include "precomp.h"

#include "security.h"

#include <bcrypt.h>

// CNG import library (also listed in mcpsrv.props); the pragma documents the
// dependency at its use site.
#pragma comment(lib, "bcrypt.lib")

// NTSTATUS success test without pulling in <ntstatus.h> (which conflicts with
// winnt.h STATUS_* macros when both are visible); matches how the FTP plug-in
// treats BCrypt results.
#ifndef BCRYPT_SUCCESS
#define BCRYPT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

BOOL McpMintSessionToken(char* hexOut, int hexOutSize)
{
    CALL_STACK_MESSAGE1("McpMintSessionToken()");
    // Fail closed: an empty token is never a valid credential, so any error path
    // below leaves the server unable to start rather than listening with a weak
    // or uninitialized token (mcp-spec.md C.6.2).
    if (hexOut == NULL || hexOutSize < MCP_TOKEN_HEX_LEN + 1)
        return FALSE;
    hexOut[0] = 0;

    // 32 bytes of CNG randomness -> 64 hex chars. BCRYPT_USE_SYSTEM_PREFERRED_RNG
    // draws from the system RNG without managing an algorithm provider handle.
    const int RAND_BYTES = MCP_TOKEN_HEX_LEN / 2;
    unsigned char raw[RAND_BYTES];
    NTSTATUS st = BCryptGenRandom(NULL, raw, RAND_BYTES, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!BCRYPT_SUCCESS(st))
        return FALSE;

    static const char HEX[] = "0123456789abcdef";
    for (int i = 0; i < RAND_BYTES; i++)
    {
        hexOut[i * 2] = HEX[(raw[i] >> 4) & 0x0F];
        hexOut[i * 2 + 1] = HEX[raw[i] & 0x0F];
    }
    hexOut[MCP_TOKEN_HEX_LEN] = 0;

    // Do not leave the raw secret on the stack after encoding (defense in depth;
    // SecureZeroMemory is not elided by the optimizer).
    SecureZeroMemory(raw, sizeof(raw));
    return TRUE;
}

BOOL McpIsLoopbackSockAddr(const sockaddr* addr, int addrLen)
{
    if (addr == NULL)
        return FALSE;

    if (addr->sa_family == AF_INET && addrLen >= (int)sizeof(sockaddr_in))
    {
        const sockaddr_in* v4 = (const sockaddr_in*)addr;
        // 127.0.0.0/8 is the entire IPv4 loopback range; the high octet is 127.
        return ((ntohl(v4->sin_addr.s_addr) >> 24) & 0xFF) == 127 ? TRUE : FALSE;
    }
    if (addr->sa_family == AF_INET6 && addrLen >= (int)sizeof(sockaddr_in6))
    {
        const sockaddr_in6* v6 = (const sockaddr_in6*)addr;
        return IN6_IS_ADDR_LOOPBACK(&v6->sin6_addr) ? TRUE : FALSE;
    }
    return FALSE;
}
