// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Main-thread marshalling IFtpOps decorator (see ftpops_marshalled.h). Each call
// runs the wrapped op inside the runner; if the runner cannot reach the owning
// thread it returns a safe "ftpUnavailable" result rather than touching FTP state
// off that thread.
//
//****************************************************************************

#include "bridge/ftpops_marshalled.h"

namespace
{

// The stable code every op reports when the main-thread hop fails (shutdown).
const char* const kFtpUnavailable = "ftpUnavailable";

} // namespace

mcp::BookmarkList CMarshalledFtpOps::ListBookmarks()
{
    mcp::BookmarkList result;
    if (Runner([&] { result = Inner->ListBookmarks(); }))
        return result;
    result = mcp::BookmarkList();
    result.errorCode = kFtpUnavailable; // ok stays false
    return result;
}

mcp::OpenResult CMarshalledFtpOps::Open(mcp::BookmarkHandle handle)
{
    mcp::OpenResult result;
    if (Runner([&] { result = Inner->Open(handle); }))
        return result;
    result = mcp::OpenResult();
    result.errorCode = kFtpUnavailable;
    return result;
}

mcp::ListResult CMarshalledFtpOps::List(mcp::BookmarkHandle handle, const std::string& remotePath)
{
    mcp::ListResult result;
    if (Runner([&] { result = Inner->List(handle, remotePath); }))
        return result;
    result = mcp::ListResult();
    result.errorCode = kFtpUnavailable;
    return result;
}

mcp::OpResult CMarshalledFtpOps::Download(mcp::BookmarkHandle handle, const std::string& remote,
                                          const mcp::PathSpec& local, const mcp::OpFlags& flags,
                                          mcp::IMcpProgress& progress)
{
    mcp::OpResult result;
    // 'progress' is forwarded by reference; the inner op reports progress and polls
    // for cancellation through it exactly as when called directly (T2.2).
    if (Runner([&] { result = Inner->Download(handle, remote, local, flags, progress); }))
        return result;
    result = mcp::OpResult();
    result.errorCode = kFtpUnavailable;
    return result;
}

mcp::OpResult CMarshalledFtpOps::Upload(mcp::BookmarkHandle handle, const mcp::PathSpec& local,
                                        const std::string& remote, const mcp::OpFlags& flags,
                                        mcp::IMcpProgress& progress)
{
    mcp::OpResult result;
    if (Runner([&] { result = Inner->Upload(handle, local, remote, flags, progress); }))
        return result;
    result = mcp::OpResult();
    result.errorCode = kFtpUnavailable;
    return result;
}

mcp::OpResult CMarshalledFtpOps::Delete(mcp::BookmarkHandle handle, const std::string& remote,
                                        const mcp::OpFlags& flags, mcp::IMcpProgress& progress)
{
    mcp::OpResult result;
    if (Runner([&] { result = Inner->Delete(handle, remote, flags, progress); }))
        return result;
    result = mcp::OpResult();
    result.errorCode = kFtpUnavailable;
    return result;
}

mcp::OpResult CMarshalledFtpOps::MakeDir(mcp::BookmarkHandle handle, const std::string& remote)
{
    mcp::OpResult result;
    if (Runner([&] { result = Inner->MakeDir(handle, remote); }))
        return result;
    result = mcp::OpResult();
    result.errorCode = kFtpUnavailable;
    return result;
}
