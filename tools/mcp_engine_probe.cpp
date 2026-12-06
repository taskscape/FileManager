// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// MCP protocol/engine boundary probe (mcp-spec.md T0.2 acceptance).
//
// Compiled by tools/test-mcp-engine.ps1 straight from the plug-in's
// host-independent engine sources with ONLY `/I src/plugins/mcpsrv/engine /I
// src` on the include path and no plug-in, host, or SDK libraries. It drives a
// full MCP exchange — initialize -> initialized -> tools/list -> tools/call —
// against in-memory doubles for the host seams (IFileOps, IFtpOps, IMcpAudit,
// IMcpTransport), proving the dispatcher is testable with no live sockets,
// host, or FTP plug-in. It also checks the privacy invariant that no saved-host
// password ever crosses the boundary (D-05) and the stable error codes for a
// batch, a parse error, an unknown tool, and a schema-invalid call (C.3.5).
//
// The probe deliberately compiles the real engine translation units, so a
// regression in framing, dispatch, or the seam contracts fails the build or the
// assertions rather than going unnoticed.
//
// T1.1 adds RunFramingTable(): a table-driven suite over malformed, truncated,
// batch, and over-limit frames (nesting depth, body size, string length,
// members/items, total value count, number-lexeme length) asserting the stable
// -32700 / -32600 mapping (mcp-spec.md C.3.5) and that the bounded parser
// rejects hostile input without crashing, hanging, or over-allocating.
//
// T1.2 adds RunLifecycleTable(): per-scenario FRESH sessions that exercise the
// MCP lifecycle (mcp-spec.md C.3.2) — strict pre-initialize gating of tool
// methods (-32002 before a successful initialize, success after), protocol-
// version negotiation (supported request echoed and proceeds; unsupported
// returns the server's preferred version and does NOT proceed; omitted falls
// back to the preferred revision), ping answered before initialize, and
// shutdown dropping the lifecycle state so tool methods are refused again.
//
// T1.3 adds RunToolSchemaTable(): on an initialized session, every catalogue
// tool is driven with at least one schema-valid argument set (which must reach a
// tool result, not a -32602) and at least one schema-invalid set — missing
// required argument, wrong value type, out-of-range/fractional bookmark handle,
// or an undeclared argument — each of which must be rejected as -32602 before
// dispatch (mcp-spec.md C.3.3, C.3.5), proving the catalogue schema is the
// authoritative, enforced contract rather than documentation.
//
// T1.4 adds RunPathUnitChecks() and RunPathConfinementTable(): the first drives
// NormalizeDiskPath/IsDiskPathAllowed directly — the canonical \\?\ form, drive-
// letter casing, '.'/'..' resolution, and the stable rejection reason codes for
// device, stream, relative, incomplete-UNC, root-escaping, 8.3, and illegal-
// character forms — and confirms the predicate refuses a resolved junction/
// symlink target that lands outside a root and honours ReadBeyondRoots. The
// second runs an initialized session with a two-root allowlist and asserts the
// dispatcher enforces confinement end to end — within/outside a drive root and a
// UNC root, a '..' that escapes the root, device/stream/8.3/illegal forms, and
// the destructive guards (fs_delete's allowDelete, and fs_copy/fs_move source and
// target confinement) — proving the confinement boundary (mcp-spec.md C.6.3) is
// enforced before any operation is dispatched, not merely documented.
//
// T2.2 adds RunProgressCancelTable(): the disk ops are now wired to IFileOps, so
// a confinement-passing fs_copy reaches the backend; the probe drives one that
// reports progress and polls for a stop, and asserts progress notifications are
// emitted only when the client opts in with a _meta.progressToken (and echo it),
// and that both a server stop and a client notifications/cancelled abort the
// in-flight operation with the stable "cancelled" tool result (mcp-spec.md C.5.3).

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "jsonrpc.h"
#include "mcp_engine.h"
#include "mcp_session.h"
#include "path_kind.h"
#include "tools.h"

namespace
{

int g_failures = 0;

void Check(bool condition, const char* what)
{
    if (condition)
    {
        std::printf("  ok   %s\n", what);
    }
    else
    {
        std::printf("  FAIL %s\n", what);
        ++g_failures;
    }
}

// --- In-memory doubles for the host seams ------------------------------------

// Captures every frame the engine emits so the probe can inspect the reply.
class TransportDouble : public mcp::IMcpTransport
{
public:
    void Send(const std::string& jsonFrame) override { frames.push_back(jsonFrame); }
    bool StopRequested() override { return false; }

    std::vector<std::string> frames;
};

// Records a secret-free entry per tool call (the audit seam never sees a secret).
class AuditDouble : public mcp::IMcpAudit
{
public:
    void Record(const mcp::AuditEntry& entry) override { records.push_back(entry); }
    std::vector<mcp::AuditEntry> records;
};

// A canned disk/UNC backend. List/Stat/MakeDir return fixed data and record the
// arguments the engine passed, so the probe confirms the dispatcher actually
// reached the seam. The progress-bearing operations are unused in T0.2.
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
        a.mtime = "2026-12-05T00:00:00Z";
        a.attrs = 0x20;
        mcp::FileEntry b;
        b.name = "sub";
        b.kind = mcp::PathKind::Disk;
        b.size = 0;
        b.mtime = "2026-12-05T00:00:00Z";
        b.attrs = 0x10;
        r.entries.push_back(a);
        r.entries.push_back(b);
        return r;
    }
    mcp::StatResult Stat(const mcp::PathSpec&) override
    {
        mcp::StatResult r;
        r.ok = true;
        r.exists = true;
        r.kind = mcp::PathKind::Disk;
        r.size = 11;
        r.mtime = "2026-12-05T00:00:00Z";
        r.attrs = 0x20;
        return r;
    }
    // Records the overwrite flag the engine passed, so the DefaultOverwrite table
    // can prove an omitted flag inherits the host default while an explicit flag
    // wins (mcp-spec.md C.7).
    mutable bool lastCopyOverwrite = false;
    mutable bool lastMoveOverwrite = false;

    // T2.2 wired fs_copy/fs_move/fs_delete to IFileOps, so a confinement-passing
    // disk op now reaches here and must get a definite result; return success so
    // the confinement table sees an allowed op reach the backend ("" tool code).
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
};

// A canned FTP backend. ListBookmarks returns two saved hosts whose struct has
// no password member by construction (D-05); the other methods are unused here.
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
    mcp::ListResult List(mcp::BookmarkHandle, const std::string&) override
    {
        return mcp::ListResult{};
    }
    mcp::OpResult Download(mcp::BookmarkHandle, const std::string&, const mcp::PathSpec&,
                           const mcp::OpFlags&, mcp::IMcpProgress&) override
    {
        return mcp::OpResult{};
    }
    mcp::OpResult Upload(mcp::BookmarkHandle, const mcp::PathSpec&, const std::string&,
                         const mcp::OpFlags&, mcp::IMcpProgress&) override
    {
        return mcp::OpResult{};
    }
    mcp::OpResult Delete(mcp::BookmarkHandle, const std::string&, const mcp::OpFlags&,
                         mcp::IMcpProgress&) override
    {
        return mcp::OpResult{};
    }
    mcp::OpResult MakeDir(mcp::BookmarkHandle, const std::string&) override
    {
        return mcp::OpResult{};
    }
};

// A disk backend whose Copy drives IMcpProgress the way a real long operation
// does: it reports progress in steps and polls StopRequested between them,
// returning a "cancelled" OpResult the moment a stop is seen (T2.2). The
// afterFirstReport hook lets a test inject an out-of-band client cancel
// (a notifications/cancelled frame) between the first and second step, modelling
// the real host where that frame arrives on another thread mid-operation.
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

// A transport whose StopRequested is always true, modelling a server Stop or a
// closed connection: the operation must abort cooperatively (T2.2).
class StoppingTransport : public TransportDouble
{
public:
    bool StopRequested() override { return true; }
};

// Parses a frame the engine produced; fails the probe if it will not decode.
mcp::JsonValue ParseFrame(const std::string& frame, const char* what)
{
    mcp::JsonValue value;
    std::string error;
    if (!mcp::JsonParse(frame, value, error))
    {
        std::printf("  FAIL %s: reply did not parse (%s)\n", what, error.c_str());
        ++g_failures;
    }
    return value;
}

const mcp::JsonValue* Member(const mcp::JsonValue& v, const char* key)
{
    return v.IsObject() ? v.Find(key) : nullptr;
}

bool ContainsCi(const std::string& haystack, const char* needle)
{
    std::string lower;
    lower.reserve(haystack.size());
    for (size_t i = 0; i < haystack.size(); ++i)
    {
        unsigned char c = static_cast<unsigned char>(haystack[i]);
        if (c >= 'A' && c <= 'Z')
            c = static_cast<unsigned char>(c - 'A' + 'a');
        lower.push_back(static_cast<char>(c));
    }
    return lower.find(needle) != std::string::npos;
}

// Table-driven JSON-RPC framing and bounded-parse checks (mcp-spec.md T1.1).
// Each case feeds a raw frame to ParseJsonRpcRequest and asserts it either
// accepts a well-formed request or rejects it with the stable JSON-RPC code:
// malformed/truncated -> -32700, batch/invalid-envelope/over-limit -> -32600.
// The over-limit cases also prove the parser terminates and stays bounded: the
// probe would hang or crash here if a limit were not enforced.
void RunFramingTable()
{
    std::printf("\nJSON-RPC framing & bounded-parse table (T1.1)\n");

    struct FrameCase
    {
        const char* name;
        std::string input;
        bool expectOk;
        int expectCode;
    };

    std::vector<FrameCase> cases;
    cases.push_back({"valid request", R"({"jsonrpc":"2.0","id":1,"method":"ping"})", true, 0});
    cases.push_back(
        {"valid notification (no id)", R"({"jsonrpc":"2.0","method":"notifications/initialized"})", true, 0});
    cases.push_back({"empty frame", "", false, mcp::kJsonRpcParseError});
    cases.push_back({"whitespace only", "   \t\r\n ", false, mcp::kJsonRpcParseError});
    cases.push_back({"truncated string", R"({"jsonrpc":"2.0","id":1,"method":"pi)", false, mcp::kJsonRpcParseError});
    cases.push_back({"truncated after comma", R"({"jsonrpc":"2.0",)", false, mcp::kJsonRpcParseError});
    cases.push_back(
        {"trailing garbage", R"({"jsonrpc":"2.0","id":1,"method":"ping"} xyz)", false, mcp::kJsonRpcParseError});
    cases.push_back(
        {"raw control char in string", std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"a\tb\"}"), false,
         mcp::kJsonRpcParseError});
    cases.push_back({"batch array", R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])", false, mcp::kJsonRpcInvalidRequest});
    cases.push_back({"non-object scalar", "42", false, mcp::kJsonRpcInvalidRequest});
    cases.push_back({"missing jsonrpc", R"({"id":1,"method":"ping"})", false, mcp::kJsonRpcInvalidRequest});
    cases.push_back(
        {"wrong jsonrpc version", R"({"jsonrpc":"1.0","id":1,"method":"ping"})", false, mcp::kJsonRpcInvalidRequest});
    cases.push_back({"missing method", R"({"jsonrpc":"2.0","id":1})", false, mcp::kJsonRpcInvalidRequest});

    // Over-limit inputs: every one must map to -32600 and be rejected without
    // over-recursing or over-allocating.
    {
        std::string deep = R"({"jsonrpc":"2.0","id":1,"method":"x","params":)";
        deep += std::string(200, '[');
        deep += std::string(200, ']');
        deep += "}";
        cases.push_back({"nesting beyond MaxDepth", deep, false, mcp::kJsonRpcInvalidRequest});
    }
    {
        std::string big = R"({"jsonrpc":"2.0","id":1,"method":"x","params":{"p":")";
        big += std::string((1u << 20) + 64, 'a'); // whole frame exceeds MaxBytes
        big += "\"}}";
        cases.push_back({"frame beyond MaxBytes", big, false, mcp::kJsonRpcInvalidRequest});
    }
    {
        std::string longStr = R"({"jsonrpc":"2.0","id":1,"method":"x","params":{"p":")";
        longStr += std::string((1u << 16) + 16, 'a'); // string exceeds MaxString, frame under MaxBytes
        longStr += "\"}}";
        cases.push_back({"string beyond MaxString", longStr, false, mcp::kJsonRpcInvalidRequest});
    }
    {
        std::string manyMembers = R"({"jsonrpc":"2.0","id":1,"method":"x","params":{)";
        for (int i = 0; i < 300; ++i)
        {
            char member[32];
            std::snprintf(member, sizeof(member), "%s\"k%d\":0", i ? "," : "", i);
            manyMembers += member;
        }
        manyMembers += "}}";
        cases.push_back({"object beyond MaxMembers", manyMembers, false, mcp::kJsonRpcInvalidRequest});
    }
    {
        std::string manyItems = R"({"jsonrpc":"2.0","id":1,"method":"x","params":[)";
        manyItems.reserve((1u << 16) * 2 + 64);
        for (unsigned i = 0; i < (1u << 16) + 8; ++i)
        {
            if (i)
                manyItems += ",";
            manyItems += "0";
        }
        manyItems += "]}";
        cases.push_back({"array/value count beyond limit", manyItems, false, mcp::kJsonRpcInvalidRequest});
    }
    {
        std::string bigNum = R"({"jsonrpc":"2.0","id":1,"method":"x","params":)";
        bigNum += std::string(64, '9'); // lexeme exceeds MaxNumber
        bigNum += "}";
        cases.push_back({"number lexeme beyond MaxNumber", bigNum, false, mcp::kJsonRpcInvalidRequest});
    }

    for (size_t i = 0; i < cases.size(); ++i)
    {
        const FrameCase& c = cases[i];
        mcp::JsonRpcRequest request;
        int code = 0;
        std::string message;
        bool ok = mcp::ParseJsonRpcRequest(c.input, request, code, message);
        if (c.expectOk)
            Check(ok, c.name);
        else
            Check(!ok && code == c.expectCode, c.name);
    }
}

// Returns the integer `error.code` of a reply frame, or 0 if the frame carries
// no error object (a success result). Keeps the lifecycle assertions terse.
int ReplyErrorCode(const std::string& frame, const char* what)
{
    mcp::JsonValue reply = ParseFrame(frame, what);
    const mcp::JsonValue* error = Member(reply, "error");
    const mcp::JsonValue* code = error != nullptr ? Member(*error, "code") : nullptr;
    return code != nullptr ? static_cast<int>(code->AsInt()) : 0;
}

// Returns the stable tool-result `code` string of a reply frame. ErrorResult sets
// it (accessDenied, notImplemented, a normalization reason, a guard code, ...); a
// success result has no such member, so "" distinguishes a non-error tool result.
// Keeps the T1.4 confinement table terse.
std::string ToolResultCode(const std::string& frame, const char* what)
{
    mcp::JsonValue reply = ParseFrame(frame, what);
    const mcp::JsonValue* result = Member(reply, "result");
    const mcp::JsonValue* code = result != nullptr ? Member(*result, "code") : nullptr;
    return (code != nullptr && code->IsString()) ? code->AsString() : std::string();
}

// Normalizes a disk path for a unit assertion, returning the canonical \\?\ form
// or "" if the form would be rejected (the rejection cases are asserted
// separately). Lets the allowlist checks below read a path through the same
// normalization the dispatcher applies.
std::string NormalizedOrEmpty(const std::string& raw)
{
    std::string out;
    std::string reason;
    if (!mcp::NormalizeDiskPath(raw, out, reason))
        out.clear();
    return out;
}

// Table-driven MCP lifecycle checks (mcp-spec.md C.3.2, T1.2). Every scenario
// runs against a FRESH session so pre-initialize gating and version negotiation
// start from a clean lifecycle state; the shared doubles are only reached once a
// handshake has (or has not) completed, so their state does not matter here.
void RunLifecycleTable(const mcp::McpEngineContext& context)
{
    std::printf("\nMCP lifecycle table (T1.2)\n");

    // tools/list before a successful initialize is refused (strict gating).
    {
        mcp::McpSession s(context);
        TransportDouble t;
        s.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})", t);
        Check(ReplyErrorCode(t.frames.back(), "tools/list before initialize") == mcp::kMcpNotInitialized,
              "tools/list before initialize is refused with -32002");
    }

    // tools/call before initialize is refused and does not mark the session up.
    {
        mcp::McpSession s(context);
        TransportDouble t;
        s.Dispatch(
            R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"fs_list","arguments":{"path":"C:\\x"}}})",
            t);
        Check(ReplyErrorCode(t.frames.back(), "tools/call before initialize") == mcp::kMcpNotInitialized,
              "tools/call before initialize is refused with -32002");
        Check(!s.InitializeSucceeded(), "a pre-initialize tool call leaves the session uninitialized");
    }

    // ping is always answered, even before initialize.
    {
        mcp::McpSession s(context);
        TransportDouble t;
        s.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"ping"})", t);
        mcp::JsonValue reply = ParseFrame(t.frames.back(), "ping before initialize");
        Check(Member(reply, "result") != nullptr && Member(reply, "error") == nullptr,
              "ping is answered before initialize");
    }

    // A supported requested version is echoed and the handshake proceeds.
    {
        mcp::McpSession s(context);
        TransportDouble t;
        s.Dispatch(
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05"}})", t);
        mcp::JsonValue reply = ParseFrame(t.frames.back(), "initialize with a supported older version");
        const mcp::JsonValue* result = Member(reply, "result");
        const mcp::JsonValue* pv = result != nullptr ? Member(*result, "protocolVersion") : nullptr;
        Check(pv != nullptr && pv->AsString() == "2024-11-05", "a supported requested version is echoed back");
        Check(s.InitializeSucceeded() && s.NegotiatedProtocolVersion() == "2024-11-05",
              "a supported initialize completes the handshake at the requested version");
        TransportDouble t2;
        s.Dispatch(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", t2);
        mcp::JsonValue reply2 = ParseFrame(t2.frames.back(), "tools/list after a supported initialize");
        const mcp::JsonValue* r2 = Member(reply2, "result");
        const mcp::JsonValue* tools = r2 != nullptr ? Member(*r2, "tools") : nullptr;
        Check(tools != nullptr && tools->IsArray(), "tool methods flow once the handshake succeeds");
    }

    // An omitted version negotiates the server's preferred revision.
    {
        mcp::McpSession s(context);
        TransportDouble t;
        s.Dispatch(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})", t);
        mcp::JsonValue reply = ParseFrame(t.frames.back(), "initialize with no version");
        const mcp::JsonValue* result = Member(reply, "result");
        const mcp::JsonValue* pv = result != nullptr ? Member(*result, "protocolVersion") : nullptr;
        Check(pv != nullptr && pv->AsString() == mcp::kPreferredProtocolVersion,
              "an omitted version negotiates the preferred revision");
        Check(s.InitializeSucceeded(), "initialize with no version completes the handshake");
    }

    // An unsupported version returns the preferred version and does NOT proceed.
    {
        mcp::McpSession s(context);
        TransportDouble t;
        s.Dispatch(
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"1999-01-01"}})", t);
        mcp::JsonValue reply = ParseFrame(t.frames.back(), "initialize with an unsupported version");
        Check(Member(reply, "error") == nullptr, "a version mismatch is reported as a result, not an error");
        const mcp::JsonValue* result = Member(reply, "result");
        const mcp::JsonValue* pv = result != nullptr ? Member(*result, "protocolVersion") : nullptr;
        Check(pv != nullptr && pv->AsString() == mcp::kPreferredProtocolVersion,
              "a version mismatch returns the server's supported version");
        Check(!s.InitializeSucceeded(), "a version mismatch does not complete the handshake");
        TransportDouble t2;
        s.Dispatch(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", t2);
        Check(ReplyErrorCode(t2.frames.back(), "tools/list after a version mismatch") ==
                  mcp::kMcpNotInitialized,
              "a mismatched session does not proceed: tool methods stay refused");
    }

    // shutdown drops the lifecycle state, re-gating tool methods (C.3.2).
    {
        mcp::McpSession s(context);
        TransportDouble t;
        s.Dispatch(
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", t);
        s.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", t);
        Check(s.InitializeSucceeded() && s.IsInitialized(), "the handshake completes before shutdown");
        s.Dispatch(R"({"jsonrpc":"2.0","id":2,"method":"shutdown"})", t);
        mcp::JsonValue reply = ParseFrame(t.frames.back(), "shutdown");
        Check(Member(reply, "result") != nullptr, "shutdown is acknowledged with a result");
        Check(!s.InitializeSucceeded() && !s.IsInitialized(), "shutdown drops the lifecycle state");
        TransportDouble t2;
        s.Dispatch(R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})", t2);
        Check(ReplyErrorCode(t2.frames.back(), "tools/list after shutdown") == mcp::kMcpNotInitialized,
              "tool methods are refused again after shutdown");
    }
}

// Table-driven tool-schema validation (mcp-spec.md C.3.3, C.3.5, T1.3). Each
// case is a full tools/call "params" object; on an initialized session a
// schema-valid call must NOT come back as -32602 (it reaches a tool result,
// which may itself be a notImplemented/backend isError result — that is fine
// here), while a schema-invalid call MUST be rejected as -32602 before dispatch.
// Every catalogue tool has at least one valid and one invalid case.
void RunToolSchemaTable(const mcp::McpEngineContext& context)
{
    std::printf("\nTool schema validation table (T1.3)\n");

    mcp::McpSession session(context);
    TransportDouble boot;
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", boot);
    session.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", boot);

    struct SchemaCase
    {
        const char* name;
        std::string params; // the tools/call "params" object body
        bool expectValid;   // true: not -32602; false: schema-invalid -> -32602
    };

    std::vector<SchemaCase> cases;
    cases.push_back({"fs_list valid", R"({"name":"fs_list","arguments":{"path":"C:\\work"}})", true});
    cases.push_back({"fs_list missing required path", R"({"name":"fs_list","arguments":{}})", false});
    cases.push_back({"fs_list wrong path type", R"({"name":"fs_list","arguments":{"path":123}})", false});
    cases.push_back(
        {"fs_list undeclared argument", R"({"name":"fs_list","arguments":{"path":"C:\\w","bogus":1}})", false});
    cases.push_back({"fs_stat valid", R"({"name":"fs_stat","arguments":{"path":"C:\\w"}})", true});
    cases.push_back({"fs_stat missing required path", R"({"name":"fs_stat","arguments":{}})", false});
    cases.push_back(
        {"fs_copy valid", R"({"name":"fs_copy","arguments":{"source":"C:\\a","target":"C:\\b"}})", true});
    cases.push_back({"fs_copy missing target", R"({"name":"fs_copy","arguments":{"source":"C:\\a"}})", false});
    cases.push_back({"fs_copy wrong overwrite type",
                     R"({"name":"fs_copy","arguments":{"source":"C:\\a","target":"C:\\b","overwrite":"yes"}})",
                     false});
    cases.push_back(
        {"fs_move valid", R"({"name":"fs_move","arguments":{"source":"C:\\a","target":"C:\\b"}})", true});
    cases.push_back({"fs_move missing source", R"({"name":"fs_move","arguments":{"target":"C:\\b"}})", false});
    cases.push_back(
        {"fs_delete valid", R"({"name":"fs_delete","arguments":{"path":"C:\\a","allowDelete":true}})", true});
    cases.push_back(
        {"fs_delete missing guard", R"({"name":"fs_delete","arguments":{"path":"C:\\a"}})", false});
    cases.push_back({"fs_delete wrong guard type",
                     R"({"name":"fs_delete","arguments":{"path":"C:\\a","allowDelete":"true"}})", false});
    cases.push_back({"fs_mkdir valid", R"({"name":"fs_mkdir","arguments":{"path":"C:\\a"}})", true});
    cases.push_back({"fs_mkdir missing required path", R"({"name":"fs_mkdir","arguments":{}})", false});
    cases.push_back({"ftp_list_bookmarks valid (no args)", R"({"name":"ftp_list_bookmarks","arguments":{}})", true});
    cases.push_back(
        {"ftp_list_bookmarks undeclared argument", R"({"name":"ftp_list_bookmarks","arguments":{"foo":1}})", false});
    cases.push_back({"ftp_open valid", R"({"name":"ftp_open","arguments":{"handle":1}})", true});
    cases.push_back({"ftp_open missing handle", R"({"name":"ftp_open","arguments":{}})", false});
    cases.push_back({"ftp_open fractional handle", R"({"name":"ftp_open","arguments":{"handle":1.5}})", false});
    cases.push_back(
        {"ftp_open out-of-range handle", R"({"name":"ftp_open","arguments":{"handle":4294967296}})", false});
    cases.push_back(
        {"ftp_list valid", R"({"name":"ftp_list","arguments":{"handle":1,"remotePath":"/pub"}})", true});
    cases.push_back({"ftp_list missing remotePath", R"({"name":"ftp_list","arguments":{"handle":1}})", false});

    int id = 100;
    for (size_t i = 0; i < cases.size(); ++i)
    {
        const SchemaCase& c = cases[i];
        TransportDouble t;
        std::string frame = std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(id++) +
                            R"(,"method":"tools/call","params":)" + c.params + "}";
        session.Dispatch(frame, t);
        int code = ReplyErrorCode(t.frames.back(), c.name);
        if (c.expectValid)
            Check(code != mcp::kJsonRpcInvalidParams, c.name);
        else
            Check(code == mcp::kJsonRpcInvalidParams, c.name);
    }
}

// Direct lexical checks of the path-confinement primitives (mcp-spec.md C.3.4,
// C.6.3, T1.4). NormalizeDiskPath is pure and performs no filesystem access, so
// its canonical output and its stable rejection reason codes are asserted here
// with no session; IsDiskPathAllowed is checked as the case-insensitive,
// component-boundary predicate that T2.1 re-applies to a path whose real
// 8.3/junction/symlink targets have been resolved.
void RunPathUnitChecks()
{
    std::printf("\nPath normalization & confinement unit checks (T1.4)\n");

    struct NormOk
    {
        const char* name;
        std::string raw;
        std::string expect; // canonical \\?\ form
    };
    std::vector<NormOk> okCases;
    okCases.push_back({"drive path -> \\\\?\\ form", "C:\\work", "\\\\?\\C:\\work"});
    okCases.push_back({"lower drive letter upper-cased", "c:\\work\\sub", "\\\\?\\C:\\work\\sub"});
    okCases.push_back({"forward slashes folded", "C:/work/sub", "\\\\?\\C:\\work\\sub"});
    okCases.push_back({"'.' segment dropped", "C:\\work\\.\\sub", "\\\\?\\C:\\work\\sub"});
    okCases.push_back({"'..' resolved within the root", "C:\\work\\a\\..\\b", "\\\\?\\C:\\work\\b"});
    okCases.push_back({"bare drive root keeps a separator", "C:\\", "\\\\?\\C:\\"});
    okCases.push_back({"UNC share -> \\\\?\\UNC form", "\\\\server\\share\\dir", "\\\\?\\UNC\\server\\share\\dir"});
    okCases.push_back({"UNC share root", "\\\\server\\share", "\\\\?\\UNC\\server\\share"});
    for (size_t i = 0; i < okCases.size(); ++i)
    {
        const NormOk& c = okCases[i];
        std::string out;
        std::string reason;
        bool ok = mcp::NormalizeDiskPath(c.raw, out, reason);
        Check(ok && out == c.expect && reason.empty(), c.name);
    }

    struct NormBad
    {
        const char* name;
        std::string raw;
        const char* reason; // stable rejection code
    };
    std::vector<NormBad> badCases;
    badCases.push_back({"device namespace rejected", "\\\\?\\C:\\work", "devicePath"});
    badCases.push_back({"alternate data stream rejected", "C:\\work\\file.txt:secret", "streamPath"});
    badCases.push_back({"drive-relative form rejected", "C:relative", "relativePath"});
    badCases.push_back({"scheme-less relative form rejected", "work\\sub", "relativePath"});
    badCases.push_back({"incomplete UNC rejected", "\\\\server", "incompleteUnc"});
    badCases.push_back({"'..' above the drive root rejected", "C:\\..\\windows", "escapesRoot"});
    badCases.push_back({"8.3 short-name component rejected", "C:\\work\\PROGRA~1", "shortName8dot3"});
    badCases.push_back({"wildcard character rejected", "C:\\work\\a*b", "invalidChar"});
    for (size_t i = 0; i < badCases.size(); ++i)
    {
        const NormBad& c = badCases[i];
        std::string out;
        std::string reason;
        bool ok = mcp::NormalizeDiskPath(c.raw, out, reason);
        Check(!ok && reason == c.reason, c.name);
    }

    // Allowlist predicate over two roots (a drive root and a UNC root): a write is
    // always confined; a read is confined unless ReadBeyondRoots is set.
    mcp::RootAllowlist roots = mcp::ParseRootAllowlist("C:\\work\n\\\\server\\share", false);
    Check(roots.roots.size() == 2, "two roots parsed from the allowlist config");

    Check(mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\work\\sub"), roots, mcp::PathAccess::Write),
          "a write within a drive root is allowed");
    Check(mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\work"), roots, mcp::PathAccess::Write),
          "the root itself is allowed");
    Check(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\work-other\\x"), roots, mcp::PathAccess::Write),
          "a sibling sharing a name prefix is outside the root (component boundary)");
    Check(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\other"), roots, mcp::PathAccess::Write),
          "a write outside every root is refused");
    Check(mcp::IsDiskPathAllowed(NormalizedOrEmpty("\\\\server\\share\\pub"), roots, mcp::PathAccess::Write),
          "a write within a UNC root is allowed");
    Check(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("\\\\server\\other\\pub"), roots, mcp::PathAccess::Write),
          "a different UNC share is outside the root");
    Check(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\other"), roots, mcp::PathAccess::Read),
          "a read outside every root is refused when ReadBeyondRoots is off");

    mcp::RootAllowlist readBeyond = mcp::ParseRootAllowlist("C:\\work", true);
    Check(mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\elsewhere"), readBeyond, mcp::PathAccess::Read),
          "a read outside the roots is allowed when ReadBeyondRoots is on");
    Check(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\elsewhere"), readBeyond, mcp::PathAccess::Write),
          "a write outside the roots stays refused even with ReadBeyondRoots on");

    // Junction/symlink confinement: T2.1 resolves a reparse point to its real
    // target and re-applies this predicate. The lexical path "C:\\work\\link\\x"
    // would pass, but the RESOLVED target the operation layer computes
    // ("C:\\other\\x") must be refused — this predicate is exactly what catches
    // that escape once the target is known, for both read and write.
    Check(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\other\\x"), roots, mcp::PathAccess::Read) &&
              !mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\other\\x"), roots, mcp::PathAccess::Write),
          "a resolved junction/symlink target outside the root is refused");
}

// Secret redaction (mcp-spec.md T4.3 / D-05): RedactSecretsForAudit is the single
// choke point every audit detail passes through (tools.cpp), so a stored FTP
// password embedded in a URL can never reach the log. The audit-sink probe proves
// token-prefix-only logging by construction; this proves the complementary half --
// that URL userinfo is stripped while the useful, non-secret parts survive, and
// that non-URL details are passed through untouched.
void RunRedactionChecks()
{
    std::printf("\nAudit secret-redaction unit checks (T4.3/D-05)\n");

    Check(mcp::RedactSecretsForAudit("ftp://user:s3cret@host:21/pub/f.txt") ==
              "ftp://<redacted>@host:21/pub/f.txt",
          "URL userinfo (user:password@) is replaced with <redacted>, host/port/path kept");
    Check(mcp::RedactSecretsForAudit("ftp://user:pass@a/x https://u:p@b/y") ==
              "ftp://<redacted>@a/x https://<redacted>@b/y",
          "every URL's userinfo in a detail line is redacted, not only the first");
    Check(mcp::RedactSecretsForAudit("ftp://host/pub/f.txt") == "ftp://host/pub/f.txt",
          "a URL without userinfo is returned verbatim (nothing to redact)");
    Check(mcp::RedactSecretsForAudit("handle=ftp3 bytes=4096 path=C:\\work\\a.txt") ==
              "handle=ftp3 bytes=4096 path=C:\\work\\a.txt",
          "a non-URL detail (bookmark handle, count, disk path) is passed through untouched");
    Check(mcp::RedactSecretsForAudit("").empty(),
          "an empty detail redacts to empty");
}

// Table-driven end-to-end path confinement (mcp-spec.md C.3.4, C.6.3, T1.4). On an
// initialized session with a two-root allowlist (a drive root and a UNC root,
// ReadBeyondRoots off), each tools/call must yield the expected stable tool-result
// code: "" for an allowed disk read that reaches the backend, "notImplemented" for
// an allowed write/transfer validated then deferred to a later phase,
// "accessDenied" for a path outside the allowlist, the normalization reason for an
// un-confinable form, "invalidPath" for a form classification screens out up
// front, and the guard code for a missing destructive opt-in. This proves the
// dispatcher enforces confinement and the guards BEFORE any operation runs.
void RunPathConfinementTable(const mcp::McpEngineContext& base)
{
    std::printf("\nPath confinement & guard table (T1.4)\n");

    // A dedicated two-root policy for this table (the main exchange's policy lists
    // only C:\work); the backends and audit sink are reused from the base context.
    mcp::RootAllowlist policy = mcp::ParseRootAllowlist("C:\\work\n\\\\server\\share", false);
    mcp::McpEngineContext ctx = base;
    ctx.policy = &policy;

    mcp::McpSession session(ctx);
    TransportDouble boot;
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", boot);
    session.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", boot);

    struct ConfineCase
    {
        const char* name;
        std::string params;     // the tools/call "params" object body
        const char* expectCode; // "" == a non-error tool result
    };

    std::vector<ConfineCase> cases;
    // Disk reads: within a root reaches the backend; outside is refused.
    cases.push_back({"read within a drive root", R"({"name":"fs_list","arguments":{"path":"C:\\work\\reports"}})", ""});
    cases.push_back({"read outside every root", R"({"name":"fs_list","arguments":{"path":"C:\\secrets"}})", "accessDenied"});
    cases.push_back({"read within a UNC root", R"({"name":"fs_list","arguments":{"path":"\\\\server\\share\\pub"}})", ""});
    cases.push_back({"read outside the UNC share", R"({"name":"fs_list","arguments":{"path":"\\\\server\\other\\pub"}})", "accessDenied"});
    // '..' cannot tunnel out of a root, but one that stays inside is fine.
    cases.push_back({"'..' escaping the root is denied", R"({"name":"fs_list","arguments":{"path":"C:\\work\\..\\windows"}})", "accessDenied"});
    cases.push_back({"'..' within the root is allowed", R"({"name":"fs_list","arguments":{"path":"C:\\work\\a\\..\\b"}})", ""});
    cases.push_back({"'..' above the drive root is rejected", R"({"name":"fs_list","arguments":{"path":"C:\\..\\windows"}})", "escapesRoot"});
    // Un-confinable forms surface their normalization reason (or classification's).
    cases.push_back({"device namespace rejected", R"({"name":"fs_list","arguments":{"path":"\\\\?\\C:\\work"}})", "invalidPath"});
    cases.push_back({"alternate data stream rejected", R"({"name":"fs_list","arguments":{"path":"C:\\work\\f.txt:ads"}})", "streamPath"});
    cases.push_back({"8.3 short name rejected", R"({"name":"fs_list","arguments":{"path":"C:\\work\\PROGRA~1"}})", "shortName8dot3"});
    cases.push_back({"wildcard character rejected", R"({"name":"fs_list","arguments":{"path":"C:\\work\\a*b"}})", "invalidChar"});
    // fs_mkdir is a write: confined to the allowlist.
    cases.push_back({"mkdir within a root is validated", R"({"name":"fs_mkdir","arguments":{"path":"C:\\work\\new"}})", ""});
    cases.push_back({"mkdir outside a root is denied", R"({"name":"fs_mkdir","arguments":{"path":"C:\\elsewhere\\new"}})", "accessDenied"});
    // fs_delete guard (D-07) then write confinement.
    cases.push_back({"delete without the guard is refused", R"({"name":"fs_delete","arguments":{"path":"C:\\work\\x","allowDelete":false}})", "allowDeleteRequired"});
    cases.push_back({"delete with the guard, within a root, reaches the backend", R"({"name":"fs_delete","arguments":{"path":"C:\\work\\x","allowDelete":true}})", ""});
    cases.push_back({"delete with the guard, outside a root, is denied", R"({"name":"fs_delete","arguments":{"path":"C:\\elsewhere\\x","allowDelete":true}})", "accessDenied"});
    // fs_copy / fs_move: both endpoints confined — a copy source is a read, a move
    // source is a write, and both targets are writes. T2.2 wires the disk op, so a
    // confinement-passing call now reaches the backend (a "" success tool result).
    cases.push_back({"copy within the roots reaches the backend", R"({"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"}})", ""});
    cases.push_back({"copy target outside a root is denied", R"({"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\elsewhere\\b"}})", "accessDenied"});
    cases.push_back({"copy source outside a root is denied (source is a read)", R"({"name":"fs_copy","arguments":{"source":"C:\\elsewhere\\a","target":"C:\\work\\b"}})", "accessDenied"});
    cases.push_back({"move within the roots reaches the backend", R"({"name":"fs_move","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"}})", ""});
    cases.push_back({"move target outside a root is denied", R"({"name":"fs_move","arguments":{"source":"C:\\work\\a","target":"C:\\elsewhere\\b"}})", "accessDenied"});

    int id = 200;
    for (size_t i = 0; i < cases.size(); ++i)
    {
        const ConfineCase& c = cases[i];
        TransportDouble t;
        std::string frame = std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(id++) +
                            R"(,"method":"tools/call","params":)" + c.params + "}";
        session.Dispatch(frame, t);
        Check(ToolResultCode(t.frames.back(), c.name) == c.expectCode, c.name);
    }
}

// ftp:/ftps: endpoint routing and the ftps-downgrade guard (mcp-spec.md C.3.4,
// D-05, C3). The canned FTP backend exposes an FTPS bookmark (ftp.example.com,
// protocol 1) and a plaintext one (staging.example.com, protocol 0). An ftps://
// URL that matches only a plaintext bookmark must be REFUSED ("tlsRequired"),
// never silently downgraded to send the stored credential in the clear; a plain
// ftp:// URL is unaffected, and an FTPS bookmark satisfies ftps://. "ftpError"
// here just means the resolver admitted the URL and reached the stubbed (not-ok)
// List backend -- i.e. the guard did NOT fire.
void RunFtpEndpointTable(const mcp::McpEngineContext& base)
{
    std::printf("\nftp endpoint routing & ftps downgrade guard (C3)\n");

    mcp::McpSession session(base);
    TransportDouble boot;
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", boot);
    session.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", boot);

    struct FtpCase
    {
        const char* name;
        std::string params;     // the tools/call "params" object body
        const char* expectCode; // stable tool-result code
    };

    std::vector<FtpCase> cases;
    cases.push_back({"ftps to a plaintext bookmark is refused, not downgraded",
                     R"({"name":"fs_list","arguments":{"path":"ftps://staging.example.com/pub"}})", "tlsRequired"});
    cases.push_back({"ftps to an FTPS bookmark is admitted to the backend",
                     R"({"name":"fs_list","arguments":{"path":"ftps://ftp.example.com/pub"}})", "ftpError"});
    cases.push_back({"plain ftp to a plaintext bookmark still routes (guard does not fire)",
                     R"({"name":"fs_list","arguments":{"path":"ftp://staging.example.com/pub"}})", "ftpError"});
    cases.push_back({"ftps with no matching bookmark stays interactiveRequired",
                     R"({"name":"fs_list","arguments":{"path":"ftps://nosuch.example.com/pub"}})", "interactiveRequired"});

    int id = 300;
    for (size_t i = 0; i < cases.size(); ++i)
    {
        const FtpCase& c = cases[i];
        TransportDouble t;
        std::string frame = std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(id++) +
                            R"(,"method":"tools/call","params":)" + c.params + "}";
        session.Dispatch(frame, t);
        Check(ToolResultCode(t.frames.back(), c.name) == c.expectCode, c.name);
    }
}

// Progress reporting and cooperative cancellation (mcp-spec.md T2.2). Drives a
// backend that reports progress and polls for a stop, and asserts: a tools/call
// with a _meta.progressToken emits notifications/progress frames echoing that
// token (and a numeric progress) before its result; a call WITHOUT a token emits
// none (progress is opt-in); a server stop (transport.StopRequested) aborts the
// op cooperatively; and a client notifications/cancelled delivered mid-operation
// does too — both surfacing the stable "cancelled" tool result.
void RunProgressCancelTable(const mcp::McpEngineContext& base)
{
    std::printf("\nProgress & cancellation table (T2.2)\n");

    mcp::RootAllowlist policy = mcp::ParseRootAllowlist("C:\\work", false);
    CancelAwareFileOps fileOps;
    mcp::McpEngineContext ctx = base;
    ctx.fileOps = &fileOps;
    ctx.policy = &policy;

    // Counts the notifications/progress frames in a capture (ignoring the single
    // final result frame) and verifies each echoes the expected token and a
    // numeric progress; sets tokensOk false if any frame deviates.
    auto scanProgress = [](const TransportDouble& t, const char* expectToken, bool& tokensOk) -> int {
        int n = 0;
        tokensOk = true;
        for (size_t i = 0; i < t.frames.size(); ++i)
        {
            mcp::JsonValue f = ParseFrame(t.frames[i], "progress scan");
            const mcp::JsonValue* method = Member(f, "method");
            if (method == nullptr || !method->IsString() || method->AsString() != "notifications/progress")
                continue;
            ++n;
            const mcp::JsonValue* params = Member(f, "params");
            const mcp::JsonValue* token = params != nullptr ? Member(*params, "progressToken") : nullptr;
            const mcp::JsonValue* prog = params != nullptr ? Member(*params, "progress") : nullptr;
            if (token == nullptr || !token->IsString() || token->AsString() != expectToken ||
                prog == nullptr || !prog->IsNumber())
                tokensOk = false;
        }
        return n;
    };

    mcp::McpSession session(ctx);
    TransportDouble boot;
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", boot);
    session.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", boot);

    // 1) A progressToken yields progress notifications that echo it, then a
    //    successful result carrying the backend's copied-byte count.
    {
        TransportDouble t;
        session.Dispatch(
            R"({"jsonrpc":"2.0","id":501,"method":"tools/call","params":{"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"},"_meta":{"progressToken":"tok-1"}}})",
            t);
        bool tokensOk = false;
        int n = scanProgress(t, "tok-1", tokensOk);
        Check(n >= 1, "a progressToken yields at least one notifications/progress frame");
        Check(tokensOk, "every progress frame echoes the client's token and a numeric progress");
        Check(ToolResultCode(t.frames.back(), "copy with progress") == "",
              "the copy completes with a success tool result");
        mcp::JsonValue reply = ParseFrame(t.frames.back(), "copy result");
        const mcp::JsonValue* result = Member(reply, "result");
        const mcp::JsonValue* sc = result != nullptr ? Member(*result, "structuredContent") : nullptr;
        const mcp::JsonValue* bytes = sc != nullptr ? Member(*sc, "bytesCopied") : nullptr;
        Check(bytes != nullptr && bytes->AsInt() == 100, "the result reports bytesCopied from the backend");
    }

    // 2) No progressToken: the op still runs, but no progress notification is
    //    emitted (progress is opt-in via _meta.progressToken).
    {
        TransportDouble t;
        session.Dispatch(
            R"({"jsonrpc":"2.0","id":502,"method":"tools/call","params":{"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"}}})",
            t);
        bool tokensOk = false;
        int n = scanProgress(t, "", tokensOk);
        Check(n == 0, "no progressToken means no progress notifications");
        Check(ToolResultCode(t.frames.back(), "copy without token") == "",
              "the copy still completes successfully without a token");
    }

    // 3) A server stop (transport.StopRequested) aborts the op -> "cancelled".
    {
        StoppingTransport t;
        session.Dispatch(
            R"({"jsonrpc":"2.0","id":503,"method":"tools/call","params":{"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"},"_meta":{"progressToken":"tok-3"}}})",
            t);
        Check(ToolResultCode(t.frames.back(), "server stop") == "cancelled",
              "a server stop cancels the in-flight copy");
    }

    // 4) A client notifications/cancelled, delivered mid-operation (modelled by
    //    the backend's hook dispatching it into the same session before the
    //    second step), aborts the op -> "cancelled".
    {
        TransportDouble t;
        fileOps.afterFirstReport = [&session]() {
            TransportDouble cancelT;
            session.Dispatch(
                R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":504}})", cancelT);
        };
        session.Dispatch(
            R"({"jsonrpc":"2.0","id":504,"method":"tools/call","params":{"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"},"_meta":{"progressToken":"tok-4"}}})",
            t);
        fileOps.afterFirstReport = nullptr;
        Check(ToolResultCode(t.frames.back(), "client cancel") == "cancelled",
              "a client notifications/cancelled aborts the in-flight copy");
    }
}

// DefaultOverwrite table (mcp-spec.md C.7): the server default fills ONLY an
// omitted overwrite flag; an explicit client flag always wins. Drives fs_copy
// against a backend that records the overwrite flag the engine actually passed.
void RunDefaultOverwriteTable(const mcp::McpEngineContext& base)
{
    std::printf("\nDefaultOverwrite table (C.7)\n");

    mcp::RootAllowlist policy = mcp::ParseRootAllowlist("C:\\work", false);

    // Runs one initialized, confinement-passing fs_copy under the given server
    // default and returns the overwrite flag the backend saw.
    auto copyOverwriteSeen = [&](bool defaultOverwrite, const char* argsObject) -> bool {
        FileOpsDouble fileOps;
        mcp::McpEngineContext ctx = base;
        ctx.fileOps = &fileOps;
        ctx.policy = &policy;
        ctx.defaultOverwrite = defaultOverwrite;
        mcp::McpSession session(ctx);
        TransportDouble boot;
        session.Dispatch(
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})", boot);
        session.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", boot);
        TransportDouble t;
        std::string frame =
            std::string(R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"fs_copy","arguments":)") +
            argsObject + "}}";
        session.Dispatch(frame, t);
        // The copy must reach the backend (allowed path) for the flag to mean anything.
        Check(ToolResultCode(t.frames.back(), "default-overwrite copy") == "",
              "the default-overwrite copy reached the backend");
        return fileOps.lastCopyOverwrite;
    };

    // An omitted flag inherits the server default (off stays false; on fills true).
    Check(!copyOverwriteSeen(false, R"({"source":"C:\\work\\a","target":"C:\\work\\b"})"),
          "omitted overwrite + DefaultOverwrite off -> backend sees false");
    Check(copyOverwriteSeen(true, R"({"source":"C:\\work\\a","target":"C:\\work\\b"})"),
          "omitted overwrite + DefaultOverwrite on -> backend sees true");

    // An explicit flag always wins over the server default, either direction.
    Check(copyOverwriteSeen(false, R"({"source":"C:\\work\\a","target":"C:\\work\\b","overwrite":true})"),
          "explicit overwrite:true wins when DefaultOverwrite is off");
    Check(!copyOverwriteSeen(true, R"({"source":"C:\\work\\a","target":"C:\\work\\b","overwrite":false})"),
          "explicit overwrite:false wins when DefaultOverwrite is on");
}

} // namespace

int main()
{
    std::printf("MCP engine boundary probe (T0.2)\n");

    TransportDouble transport;
    AuditDouble audit;
    FileOpsDouble fileOps;
    FtpOpsDouble ftpOps;

    mcp::McpEngineContext context;
    context.fileOps = &fileOps;
    context.ftpOps = &ftpOps;
    context.audit = &audit;
    // T1.4: wire a confinement policy so disk operations are checked against a
    // configured allowlist. The main exchange lists C:\work, so allow exactly it;
    // a null policy would be fail-closed and refuse that read.
    mcp::RootAllowlist policy = mcp::ParseRootAllowlist("C:\\work", false);
    context.policy = &policy;

    mcp::McpSession session(context);

    // 1) initialize -----------------------------------------------------------
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}})",
        transport);
    Check(transport.frames.size() == 1, "initialize produced exactly one reply frame");
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "initialize");
        const mcp::JsonValue* result = Member(reply, "result");
        Check(result != nullptr && result->IsObject(), "initialize reply has a result object");
        if (result != nullptr)
        {
            const mcp::JsonValue* pv = Member(*result, "protocolVersion");
            Check(pv != nullptr && pv->IsString() && pv->AsString() == "2025-11-25",
                  "initialize echoes the client's negotiated protocol version");
            const mcp::JsonValue* serverInfo = Member(*result, "serverInfo");
            const mcp::JsonValue* name = serverInfo != nullptr ? Member(*serverInfo, "name") : nullptr;
            Check(name != nullptr && name->AsString() == "FileManager MCP Server",
                  "initialize advertises the server name");
            const mcp::JsonValue* caps = Member(*result, "capabilities");
            const mcp::JsonValue* tools = caps != nullptr ? Member(*caps, "tools") : nullptr;
            const mcp::JsonValue* listChanged = tools != nullptr ? Member(*tools, "listChanged") : nullptr;
            Check(listChanged != nullptr && listChanged->IsBool() && !listChanged->AsBool(),
                  "initialize advertises tools capability with listChanged:false");
        }
    }

    // 2) initialized notification (no reply) ----------------------------------
    size_t framesBefore = transport.frames.size();
    session.Dispatch(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", transport);
    Check(transport.frames.size() == framesBefore, "initialized notification produces no reply");
    Check(session.IsInitialized(), "session records that initialization completed");

    // 3) tools/list -----------------------------------------------------------
    session.Dispatch(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", transport);
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "tools/list");
        const mcp::JsonValue* result = Member(reply, "result");
        const mcp::JsonValue* tools = result != nullptr ? Member(*result, "tools") : nullptr;
        Check(tools != nullptr && tools->IsArray() && tools->Size() >= 9,
              "tools/list returns the full catalogue");
        bool sawFsList = false;
        bool sawBookmarks = false;
        bool everyToolHasSchema = true;
        if (tools != nullptr && tools->IsArray())
        {
            for (size_t i = 0; i < tools->Size(); ++i)
            {
                const mcp::JsonValue& t = tools->At(i);
                const mcp::JsonValue* n = Member(t, "name");
                const mcp::JsonValue* schema = Member(t, "inputSchema");
                if (schema == nullptr || !schema->IsObject())
                    everyToolHasSchema = false;
                if (n != nullptr && n->AsString() == "fs_list")
                    sawFsList = true;
                if (n != nullptr && n->AsString() == "ftp_list_bookmarks")
                    sawBookmarks = true;
            }
        }
        Check(sawFsList, "tools/list includes fs_list");
        Check(sawBookmarks, "tools/list includes ftp_list_bookmarks");
        Check(everyToolHasSchema, "every tool advertises a JSON input schema");
    }

    // 4) tools/call fs_list ---------------------------------------------------
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"fs_list","arguments":{"path":"C:\\work"}}})",
        transport);
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "tools/call fs_list");
        const mcp::JsonValue* result = Member(reply, "result");
        const mcp::JsonValue* isError = result != nullptr ? Member(*result, "isError") : nullptr;
        Check(isError != nullptr && isError->IsBool() && !isError->AsBool(),
              "fs_list returns a successful tool result");
        const mcp::JsonValue* structured =
            result != nullptr ? Member(*result, "structuredContent") : nullptr;
        const mcp::JsonValue* entries = structured != nullptr ? Member(*structured, "entries") : nullptr;
        Check(entries != nullptr && entries->IsArray() && entries->Size() == 2,
              "fs_list surfaces the backend's two entries");
        const mcp::JsonValue* content = result != nullptr ? Member(*result, "content") : nullptr;
        Check(content != nullptr && content->IsArray() && content->Size() >= 1,
              "fs_list result carries a text content block");
        Check(fileOps.listCalls == 1 && fileOps.lastListPath == "C:\\work",
              "the dispatcher reached IFileOps::List with the classified path");
    }

    // 4b) an ftp: path is refused, not misrouted to the disk backend, and no
    //     credential embedded in the URL is echoed or audited (C.3.4, D-05) ----
    {
        int listCallsBefore = fileOps.listCalls;
        size_t auditBefore = audit.records.size();
        session.Dispatch(
            R"({"jsonrpc":"2.0","id":31,"method":"tools/call","params":{"name":"fs_list","arguments":{"path":"ftp://deploy:s3cr3t@ftp.example.com/pub"}}})",
            transport);
        const std::string& frame = transport.frames.back();
        mcp::JsonValue reply = ParseFrame(frame, "fs_list ftp path");
        const mcp::JsonValue* result = Member(reply, "result");
        const mcp::JsonValue* isError = result != nullptr ? Member(*result, "isError") : nullptr;
        Check(isError != nullptr && isError->IsBool() && isError->AsBool(),
              "fs_list refuses an ftp path instead of routing it to the disk backend");
        Check(fileOps.listCalls == listCallsBefore,
              "fs_list did not reach IFileOps::List for an ftp path");
        Check(!ContainsCi(frame, "s3cr3t"), "the ftp password never appears in the reply frame");
        bool secretAudited = false;
        for (size_t i = auditBefore; i < audit.records.size(); ++i)
        {
            if (ContainsCi(audit.records[i].detail, "s3cr3t") ||
                ContainsCi(audit.records[i].detail, "deploy"))
                secretAudited = true;
        }
        Check(!secretAudited, "no ftp credential (user or password) reaches an audit record");
    }

    // 5) tools/call ftp_list_bookmarks — and the no-password invariant --------
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"ftp_list_bookmarks"}})",
        transport);
    {
        const std::string& frame = transport.frames.back();
        mcp::JsonValue reply = ParseFrame(frame, "tools/call ftp_list_bookmarks");
        const mcp::JsonValue* result = Member(reply, "result");
        const mcp::JsonValue* structured =
            result != nullptr ? Member(*result, "structuredContent") : nullptr;
        const mcp::JsonValue* bookmarks =
            structured != nullptr ? Member(*structured, "bookmarks") : nullptr;
        Check(bookmarks != nullptr && bookmarks->IsArray() && bookmarks->Size() == 2,
              "ftp_list_bookmarks surfaces the saved hosts");
        bool noPasswordKey = true;
        if (bookmarks != nullptr && bookmarks->IsArray())
        {
            for (size_t i = 0; i < bookmarks->Size(); ++i)
            {
                if (Member(bookmarks->At(i), "password") != nullptr ||
                    Member(bookmarks->At(i), "pass") != nullptr)
                    noPasswordKey = false;
            }
        }
        Check(noPasswordKey, "no bookmark object carries a password field");
        // The spec-defined savePassword flag (C.4.2) legitimately contains the
        // word "password"; the invariant is that no actual password *field*
        // crosses the boundary, so scan for the quote-delimited key tokens,
        // which match "password"/"passwd" but not "savePassword".
        Check(!ContainsCi(frame, "\"password\"") && !ContainsCi(frame, "\"passwd\""),
              "no password field token appears anywhere in the bookmark frame");
    }

    // 5b) a bookmark handle must be a whole, in-range integer: a fractional or
    //     oversized handle is -32602, never a silent truncation onto a different
    //     saved host and its stored credentials (D-05, C.3.5) -----------------
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":41,"method":"tools/call","params":{"name":"ftp_open","arguments":{"handle":1.9}}})",
        transport);
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "fractional handle");
        const mcp::JsonValue* error = Member(reply, "error");
        const mcp::JsonValue* code = error != nullptr ? Member(*error, "code") : nullptr;
        Check(code != nullptr && code->AsInt() == -32602, "a fractional ftp handle maps to -32602");
    }
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":42,"method":"tools/call","params":{"name":"ftp_open","arguments":{"handle":4294967296}}})",
        transport);
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "out-of-range handle");
        const mcp::JsonValue* error = Member(reply, "error");
        const mcp::JsonValue* code = error != nullptr ? Member(*error, "code") : nullptr;
        Check(code != nullptr && code->AsInt() == -32602, "an out-of-range ftp handle maps to -32602");
    }

    // 6) unknown tool -> -32601 ----------------------------------------------
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"no_such_tool"}})",
        transport);
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "unknown tool");
        const mcp::JsonValue* error = Member(reply, "error");
        const mcp::JsonValue* code = error != nullptr ? Member(*error, "code") : nullptr;
        Check(code != nullptr && code->AsInt() == -32601, "unknown tool maps to -32601");
    }

    // 7) schema-invalid call (missing required path) -> -32602 ----------------
    session.Dispatch(
        R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"fs_list","arguments":{}}})",
        transport);
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "schema-invalid fs_list");
        const mcp::JsonValue* error = Member(reply, "error");
        const mcp::JsonValue* code = error != nullptr ? Member(*error, "code") : nullptr;
        Check(code != nullptr && code->AsInt() == -32602, "missing argument maps to -32602");
    }

    // 8) JSON-RPC batch rejected -> -32600 ------------------------------------
    session.Dispatch(R"([{"jsonrpc":"2.0","id":7,"method":"ping"}])", transport);
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "batch");
        const mcp::JsonValue* error = Member(reply, "error");
        const mcp::JsonValue* code = error != nullptr ? Member(*error, "code") : nullptr;
        Check(code != nullptr && code->AsInt() == -32600, "a JSON-RPC batch is rejected with -32600");
    }

    // 9) malformed frame -> -32700 -------------------------------------------
    session.Dispatch("{ this is not json", transport);
    {
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "malformed frame");
        const mcp::JsonValue* error = Member(reply, "error");
        const mcp::JsonValue* code = error != nullptr ? Member(*error, "code") : nullptr;
        Check(code != nullptr && code->AsInt() == -32700, "malformed JSON maps to -32700");
    }

    // 10) bounded parse: an over-limit frame surfaces -32600 through the session,
    // proving the T1.1 limit mapping flows all the way to the reply frame (C.3.5).
    {
        std::string tooDeep = R"({"jsonrpc":"2.0","id":8,"method":"x","params":)";
        tooDeep += std::string(200, '[');
        tooDeep += std::string(200, ']');
        tooDeep += "}";
        session.Dispatch(tooDeep, transport);
        mcp::JsonValue reply = ParseFrame(transport.frames.back(), "over-limit frame");
        const mcp::JsonValue* error = Member(reply, "error");
        const mcp::JsonValue* code = error != nullptr ? Member(*error, "code") : nullptr;
        Check(code != nullptr && code->AsInt() == -32600,
              "an over-limit frame maps to -32600 through the session");
    }

    // The audit seam saw the tool calls that reached a handler (fs_list and
    // ftp_list_bookmarks); its records carry no secret (D-05, C.6.4).
    Check(audit.records.size() >= 2, "the audit seam recorded the tool calls");

    // Table-driven JSON-RPC framing and bounded-parse coverage (T1.1).
    RunFramingTable();

    // Table-driven MCP lifecycle coverage (T1.2): gating, version negotiation,
    // ping-before-init, and shutdown re-gating, each on a fresh session.
    RunLifecycleTable(context);

    // Table-driven tool-schema validation (T1.3): a valid and a schema-invalid
    // case per catalogue tool, asserting the -32602 before-dispatch contract.
    RunToolSchemaTable(context);

    // Table-driven path confinement coverage (T1.4): the normalization and
    // allowlist primitives directly, then confinement and the destructive guards
    // enforced end to end through the dispatcher (mcp-spec.md C.3.4, C.6.3).
    RunPathUnitChecks();
    RunPathConfinementTable(context);

    // ftp endpoint routing + the ftps-downgrade guard (C3): an ftps:// URL never
    // silently resolves to a plaintext bookmark (mcp-spec.md C.3.4, D-05).
    RunFtpEndpointTable(context);

    // Audit secret-redaction choke point (T4.3/D-05): URL userinfo stripped,
    // non-URL details untouched -- the complement to the audit sink's structural
    // token-prefix-only guarantee.
    RunRedactionChecks();

    // Table-driven progress + cancellation coverage (T2.2): progress
    // notifications gated on an opt-in token, and a server stop and a client
    // cancel both aborting an in-flight operation (mcp-spec.md C.5.3).
    RunProgressCancelTable(context);

    // Server default for an omitted overwrite flag; explicit client flags win
    // (mcp-spec.md C.7 DefaultOverwrite).
    RunDefaultOverwriteTable(context);

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
