// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Pure mapping from a bookmark's primitive fields to the ABI-frozen
// FTPBookmarkInfo record exported by ftp.spl (mcp-spec.md C.4.2).
//
// It is intentionally SDK-free and header-only (inline): it depends only on
// ftpautomation.h for the struct, takes plain scalars and NUL-terminated
// strings rather than a CFTPServer, and touches none of the plug-in's globals.
// So the IDENTICAL logic compiles into ftp.spl (from ftpautomation.cpp) and into
// the native test (tools/ftp_automation_resolution_probe.cpp), which exercises
// the privacy invariant directly without a running plug-in.
//
// PRIVACY INVARIANT (C.4.2): there is deliberately no password parameter here.
// The mapper can describe only whether a stored password EXISTS (to derive the
// savePassword hint) -- it can never receive, copy, or expose the encrypted or
// decrypted password bytes, by construction of this signature.
//
//****************************************************************************

#pragma once

#include "ftpautomation.h" // FTPBookmarkInfo

namespace ftpbookmarkmap
{

// Bounded, always-NUL-terminated copy. A hand-written loop on purpose: it avoids
// strcpy/strncpy/lstrcpy* entirely (the native-safety ratchet forbids the unsafe
// variants) and guarantees termination within 'dstSize'. Byte-by-byte copy of
// char values is independent of char signedness, so it behaves identically in
// ftp.spl's /J (unsigned char) build and in a default-signedness test build.
inline void CopyBoundedAnsi(char* dst, int dstSize, const char* src)
{
    if (dst == nullptr || dstSize <= 0)
        return;
    int i = 0;
    if (src != nullptr)
        for (; src[i] != '\0' && i < dstSize - 1; ++i)
            dst[i] = src[i];
    dst[i] = '\0';
}

// Fill 'out' from a bookmark's descriptive fields. 'encryptedPasswordSize' is the
// SIZE of any stored password, never its bytes -- it is used only to decide the
// savePassword hint. See the PRIVACY INVARIANT above.
inline void FillFTPBookmarkInfo(FTPBookmarkInfo& out,
                                int handle,
                                const char* itemName,
                                const char* address,
                                int port,
                                int anonymousConnection,
                                const char* userName,
                                int encryptControlConnection,
                                int savePasswordFlag,
                                int encryptedPasswordSize)
{
    // Zero every byte first so no uninitialized padding or stale field crosses
    // the ABI boundary; then fill only the non-secret descriptive fields.
    for (int i = 0; i < static_cast<int>(sizeof(out)); ++i)
        reinterpret_cast<unsigned char*>(&out)[i] = 0;

    out.handle = handle;
    CopyBoundedAnsi(out.name, static_cast<int>(sizeof(out.name)), itemName);
    CopyBoundedAnsi(out.host, static_cast<int>(sizeof(out.host)), address);
    out.port = port;
    if (anonymousConnection)
        CopyBoundedAnsi(out.user, static_cast<int>(sizeof(out.user)), "anonymous");
    else
        CopyBoundedAnsi(out.user, static_cast<int>(sizeof(out.user)), userName);
    out.protocol = encryptControlConnection ? 1 : 0;
    // A headless (non-interactive) open is possible when the bookmark needs no
    // password (anonymous) or carries a saved one. Test only the PRESENCE of a
    // stored password (the save flag set AND a non-empty blob), never its value.
    out.savePassword =
        anonymousConnection ? 1
                            : ((savePasswordFlag != 0 && encryptedPasswordSize > 0) ? 1 : 0);
}

} // namespace ftpbookmarkmap
