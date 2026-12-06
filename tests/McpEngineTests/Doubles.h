// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// In-memory doubles for the MCP engine's host seams (mcp-spec.md C.2.3), shared
// by every test file. They let a test drive a full initialize -> tools/call
// exchange with no live sockets, host, or FTP plug-in -- the same shape the
// engine probe (tools/mcp_engine_probe.cpp) uses. The FTP bookmark record has no
// password field by construction (D-05), so the privacy invariant is structural.

#include <functional>
#include <string>
#include <vector>

#include "jsonrpc.h"
#include "mcp_engine.h"
#include "mcp_session.h"
#include "path_kind.h" // ParseRootAllowlist for the EngineHarness policy

namespace tests
{

// Captures every frame the engine emits so a test can inspect the reply(s).
class TransportDouble : public mcp::IMcpTransport
{
public:
    void Send(const std::string& jsonFrame) override { frames.push_back(jsonFrame); }
    bool StopRequested() override { return false; }

    std::vector<std::string> frames;
};

// A transport whose StopRequested is always true, modelling a server Stop or a
// closed connection: an in-flight operation must abort cooperatively.
class StoppingTransport : public TransportDouble
{
public:
    bool StopRequested() override { return true; }
};

// Records a secret-free entry per tool call (the audit seam never sees a secret).
class AuditDouble : public mcp::IMcpAudit
{
public:
    void Record(const mcp::AuditEntry& entry) override { records.push_back(entry); }
    std::vector<mcp::AuditEntry> records;
};

// A canned disk/UNC backend. Reads return fixed data; the mutating ops succeed
// and record the overwrite flag the engine passed, so a confinement-passing op
// reaches the backend with a definite ("" success) tool result.
class FileOpsDouble : public mcp::IFileOps
{
public:
    mcp::ListResult List(const mcp::PathSpec& path) override
    {
        ++listCalls;
        lastListPath = path.raw;
        mcp::ListResult r;
        r.ok = true;
        mcp::FileEntry a;
        a.name = "alpha.txt";
        a.kind = mcp::PathKind::Disk;
        a.size = 11;
        a.mtime = "2026-12-06T00:00:00Z";
        a.attrs = 0x20;
        r.entries.push_back(a);
        return r;
    }
    mcp::StatResult Stat(const mcp::PathSpec&) override
    {
        mcp::StatResult r;
        r.ok = true;
        r.exists = true;
        r.kind = mcp::PathKind::Disk;
        r.size = 11;
        r.mtime = "2026-12-06T00:00:00Z";
        r.attrs = 0x20;
        return r;
    }
    mcp::OpResult Copy(const mcp::PathSpec&, const mcp::PathSpec&, const mcp::OpFlags& flags,
                       mcp::IMcpProgress&) override
    {
        lastCopyOverwrite = flags.overwrite;
        mcp::OpResult r;
        r.ok = true;
        r.bytes = 11;
        r.flag = true; // verified
        return r;
    }
    mcp::OpResult Move(const mcp::PathSpec&, const mcp::PathSpec&, const mcp::OpFlags& flags,
                       mcp::IMcpProgress&) override
    {
        lastMoveOverwrite = flags.overwrite;
        mcp::OpResult r;
        r.ok = true;
        r.flag = true; // moved
        return r;
    }
    mcp::OpResult Delete(const mcp::PathSpec&, const mcp::OpFlags&, mcp::IMcpProgress&) override
    {
        mcp::OpResult r;
        r.ok = true;
        r.flag = true; // deleted
        return r;
    }
    mcp::OpResult MakeDir(const mcp::PathSpec&) override
    {
        mcp::OpResult r;
        r.ok = true;
        r.flag = true;
        return r;
    }

    int listCalls = 0;
    std::string lastListPath;
    bool lastCopyOverwrite = false;
    bool lastMoveOverwrite = false;
};

// A disk backend whose Copy drives IMcpProgress like a real long operation: it
// reports progress in steps and polls StopRequested between them, returning a
// "cancelled" OpResult the moment a stop is seen (T2.2). afterFirstReport lets a
// test inject an out-of-band client cancel between the first and second step,
// modelling the real host where notifications/cancelled arrives on another
// thread mid-operation.
class CancelAwareFileOps : public mcp::IFileOps
{
public:
    mcp::ListResult List(const mcp::PathSpec&) override
    {
        mcp::ListResult r;
        r.ok = true;
        return r;
    }
    mcp::StatResult Stat(const mcp::PathSpec&) override
    {
        mcp::StatResult r;
        r.ok = true;
        r.exists = true;
        return r;
    }
    mcp::OpResult Copy(const mcp::PathSpec&, const mcp::PathSpec&, const mcp::OpFlags&,
                       mcp::IMcpProgress& progress) override
    {
        ++copyCalls;
        const std::wstring item = L"\\\\?\\C:\\work\\a";
        progress.Report(0, 100, item);
        if (progress.StopRequested())
            return Cancelled();
        if (afterFirstReport)
            afterFirstReport();
        progress.Report(50, 100, item);
        if (progress.StopRequested())
            return Cancelled();
        progress.Report(100, 100, item);
        if (progress.StopRequested())
            return Cancelled();
        mcp::OpResult r;
        r.ok = true;
        r.bytes = 100;
        r.flag = true; // verified
        return r;
    }
    mcp::OpResult Move(const mcp::PathSpec&, const mcp::PathSpec&, const mcp::OpFlags&,
                       mcp::IMcpProgress&) override
    {
        mcp::OpResult r;
        r.ok = true;
        r.flag = true;
        return r;
    }
    mcp::OpResult Delete(const mcp::PathSpec&, const mcp::OpFlags&, mcp::IMcpProgress&) override
    {
        mcp::OpResult r;
        r.ok = true;
        r.flag = true;
        return r;
    }
    mcp::OpResult MakeDir(const mcp::PathSpec&) override
    {
        mcp::OpResult r;
        r.ok = true;
        r.flag = true;
        return r;
    }

    std::function<void()> afterFirstReport;
    int copyCalls = 0;

private:
    static mcp::OpResult Cancelled()
    {
        mcp::OpResult r;
        r.errorCode = "cancelled";
        return r;
    }
};

// A canned FTP backend. ListBookmarks returns two saved hosts whose struct has
// no password member by construction (D-05); the operation methods are unused by
// the engine tests (they exercise the FTP plug-in, covered by the LiveFtp suite).
class FtpOpsDouble : public mcp::IFtpOps
{
public:
    mcp::BookmarkList ListBookmarks() override
    {
        mcp::BookmarkList r;
        r.ok = true;
        mcp::BookmarkInfo prod;
        prod.handle = 1;
        prod.name = "Production";
        prod.host = "ftp.example.com";
        prod.port = 21;
        prod.user = "deploy";
        prod.protocol = 1;
        prod.savePassword = true;
        mcp::BookmarkInfo staging;
        staging.handle = 2;
        staging.name = "Staging";
        staging.host = "staging.example.com";
        staging.port = 21;
        staging.user = "anonymous";
        staging.protocol = 0;
        staging.savePassword = false;
        r.items.push_back(prod);
        r.items.push_back(staging);
        return r;
    }
    mcp::OpenResult Open(mcp::BookmarkHandle) override { return mcp::OpenResult{}; }
    mcp::ListResult List(mcp::BookmarkHandle, const std::string&) override { return mcp::ListResult{}; }
    mcp::OpResult Download(mcp::BookmarkHandle, const std::string&, const mcp::PathSpec&, const mcp::OpFlags&,
                           mcp::IMcpProgress&) override
    {
        return mcp::OpResult{};
    }
    mcp::OpResult Upload(mcp::BookmarkHandle, const mcp::PathSpec&, const std::string&, const mcp::OpFlags&,
                         mcp::IMcpProgress&) override
    {
        return mcp::OpResult{};
    }
    mcp::OpResult Delete(mcp::BookmarkHandle, const std::string&, const mcp::OpFlags&, mcp::IMcpProgress&) override
    {
        return mcp::OpResult{};
    }
    mcp::OpResult MakeDir(mcp::BookmarkHandle, const std::string&) override { return mcp::OpResult{}; }
};

// Bundles the doubles with a policy and a ready McpEngineContext so a test can
// stand one up in a line. The doubles outlive the context it hands out.
struct EngineHarness
{
    FileOpsDouble fileOps;
    FtpOpsDouble ftpOps;
    AuditDouble audit;
    mcp::RootAllowlist policy;
    mcp::McpEngineContext context;

    explicit EngineHarness(const std::string& rootsConfig = "C:\\work\n\\\\server\\share",
                           bool readBeyondRoots = false, bool defaultOverwrite = false)
    {
        policy = mcp::ParseRootAllowlist(rootsConfig, readBeyondRoots);
        context.fileOps = &fileOps;
        context.ftpOps = &ftpOps;
        context.audit = &audit;
        context.policy = &policy;
        context.defaultOverwrite = defaultOverwrite;
    }
};

// --- Reply-inspection helpers -------------------------------------------------

// Returns the integer error.code of a reply frame, or 0 for a success result.
inline int ReplyErrorCode(const std::string& frame)
{
    mcp::JsonValue reply;
    std::string error;
    if (!mcp::JsonParse(frame, reply, error))
        return -1; // a frame that will not parse is itself a failure the caller asserts on
    const mcp::JsonValue* err = reply.IsObject() ? reply.Find("error") : nullptr;
    const mcp::JsonValue* code = err != nullptr && err->IsObject() ? err->Find("code") : nullptr;
    return code != nullptr ? static_cast<int>(code->AsInt()) : 0;
}

// Returns the stable tool-result `code` string (accessDenied, allowDeleteRequired,
// a normalization reason, ...); "" means a non-error tool result (success).
inline std::string ToolResultCode(const std::string& frame)
{
    mcp::JsonValue reply;
    std::string error;
    if (!mcp::JsonParse(frame, reply, error))
        return "<unparsable>";
    const mcp::JsonValue* result = reply.IsObject() ? reply.Find("result") : nullptr;
    const mcp::JsonValue* code = result != nullptr && result->IsObject() ? result->Find("code") : nullptr;
    return (code != nullptr && code->IsString()) ? code->AsString() : std::string();
}

// True if the reply carries a top-level result object and no error.
inline bool ReplyIsResult(const std::string& frame)
{
    mcp::JsonValue reply;
    std::string error;
    if (!mcp::JsonParse(frame, reply, error))
        return false;
    return reply.IsObject() && reply.Find("result") != nullptr && reply.Find("error") == nullptr;
}

// Drives initialize + notifications/initialized on a session so a test can go
// straight to the tool call it cares about.
inline void CompleteHandshake(mcp::McpSession& session)
{
    TransportDouble boot;
    session.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-05"}})",
                     boot);
    session.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", boot);
}

} // namespace tests
