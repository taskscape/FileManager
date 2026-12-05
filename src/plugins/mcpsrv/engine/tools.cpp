// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP tool registry and dispatch (mcp-spec.md C.3.3), declared in tools.h.
// Engine invariant (T0.2): standard library only, and no dependence on `char`
// signedness.
//
//****************************************************************************

#include "tools.h"

#include "path_kind.h"

#include <limits>

namespace mcp
{

namespace
{

const char* PathKindName(PathKind kind)
{
    switch (kind)
    {
    case PathKind::Disk: return "disk";
    case PathKind::Ftp: return "ftp";
    default: return "unknown";
    }
}

// --- JSON Schema fragment builders -------------------------------------------
// Minimal JSON Schema objects for the catalogue. TODO(T1.3): these become the
// authoritative schemas the dispatcher validates every argument against.

JsonValue StringProp(const std::string& description)
{
    JsonValue p = JsonValue::Object();
    p.Set("type", JsonValue::Str("string"));
    p.Set("description", JsonValue::Str(description));
    return p;
}

JsonValue BoolProp(const std::string& description)
{
    JsonValue p = JsonValue::Object();
    p.Set("type", JsonValue::Str("boolean"));
    p.Set("description", JsonValue::Str(description));
    return p;
}

JsonValue IntProp(const std::string& description)
{
    JsonValue p = JsonValue::Object();
    p.Set("type", JsonValue::Str("integer"));
    p.Set("description", JsonValue::Str(description));
    return p;
}

JsonValue ObjectSchema(JsonValue properties, JsonValue required)
{
    JsonValue schema = JsonValue::Object();
    schema.Set("type", JsonValue::Str("object"));
    schema.Set("properties", properties);
    if (required.Size() > 0)
        schema.Set("required", required);
    return schema;
}

JsonValue RequiredList(std::initializer_list<const char*> names)
{
    JsonValue arr = JsonValue::Array();
    for (const char* n : names)
        arr.Push(JsonValue::Str(n));
    return arr;
}

JsonValue ToolEntry(const std::string& name, const std::string& description, JsonValue inputSchema)
{
    JsonValue t = JsonValue::Object();
    t.Set("name", JsonValue::Str(name));
    t.Set("description", JsonValue::Str(description));
    t.Set("inputSchema", inputSchema);
    return t;
}

// --- Result serialization ----------------------------------------------------

JsonValue FileEntryToJson(const FileEntry& e)
{
    JsonValue j = JsonValue::Object();
    j.Set("name", JsonValue::Str(e.name));
    j.Set("kind", JsonValue::Str(PathKindName(e.kind)));
    j.Set("size", JsonValue::Int(static_cast<long long>(e.size)));
    j.Set("mtime", JsonValue::Str(e.mtime));
    j.Set("attrs", JsonValue::Int(static_cast<long long>(e.attrs)));
    return j;
}

// A saved-host record. By construction there is no password member to leak
// (mcp-spec.md D-05, C.4.2); this serializer therefore cannot emit one.
JsonValue BookmarkToJson(const BookmarkInfo& b)
{
    JsonValue j = JsonValue::Object();
    j.Set("handle", JsonValue::Int(b.handle));
    j.Set("name", JsonValue::Str(b.name));
    j.Set("host", JsonValue::Str(b.host));
    j.Set("port", JsonValue::Int(b.port));
    j.Set("user", JsonValue::Str(b.user));
    j.Set("protocol", JsonValue::Int(b.protocol));
    j.Set("savePassword", JsonValue::Bool(b.savePassword));
    return j;
}

// Wraps structured data as an MCP tool result with a text content block and a
// machine-readable structuredContent object (C.3.3). isError stays false here.
JsonValue SuccessResult(const std::string& text, JsonValue structured)
{
    JsonValue content = JsonValue::Array();
    JsonValue block = JsonValue::Object();
    block.Set("type", JsonValue::Str("text"));
    block.Set("text", JsonValue::Str(text));
    content.Push(block);

    JsonValue result = JsonValue::Object();
    result.Set("content", content);
    result.Set("structuredContent", structured);
    result.Set("isError", JsonValue::Bool(false));
    return result;
}

// A tool-level failure (C.3.5): a result with isError:true and a stable code
// string. Transport-level errors (unknown tool, bad arguments) are NOT routed
// here — those become JSON-RPC errors in the caller.
JsonValue ErrorResult(const std::string& code, const std::string& message)
{
    JsonValue content = JsonValue::Array();
    JsonValue block = JsonValue::Object();
    block.Set("type", JsonValue::Str("text"));
    block.Set("text", JsonValue::Str(message));
    content.Push(block);

    JsonValue result = JsonValue::Object();
    result.Set("content", content);
    result.Set("code", JsonValue::Str(code));
    result.Set("isError", JsonValue::Bool(true));
    return result;
}

ToolCallOutcome Ok(JsonValue result)
{
    ToolCallOutcome o;
    o.protocolError = false;
    o.result = std::move(result);
    return o;
}

ToolCallOutcome ProtocolError(int code, const std::string& message)
{
    ToolCallOutcome o;
    o.protocolError = true;
    o.errorCode = code;
    o.errorMessage = message;
    return o;
}

// Reads a required string argument. On absence/wrong-type sets a -32602 outcome.
bool RequireString(const JsonValue& args, const char* key, std::string& out, ToolCallOutcome& err)
{
    const JsonValue* v = args.IsObject() ? args.Find(key) : nullptr;
    if (v == nullptr || !v->IsString())
    {
        err = ProtocolError(kJsonRpcInvalidParams,
                            std::string("missing or non-string argument \"") + key + "\"");
        return false;
    }
    out = v->AsString();
    return true;
}

// Reads a required bookmark handle. A handle MUST be a JSON integer that fits in
// BookmarkHandle: a real would let AsInt truncate (1.9 -> 1) and an out-of-range
// value would narrow, either way aliasing a *different* saved host and its stored
// credentials — so both are -32602 (mcp-spec.md D-05, C.3.5). The (min)()/(max)()
// parenthesization defuses any min/max macro, though the SDK-free engine defines
// none. TODO(T1.3): fold into the authoritative JSON-Schema argument validation.
bool RequireHandle(const JsonValue& args, const char* key, BookmarkHandle& out,
                   ToolCallOutcome& err)
{
    const JsonValue* v = args.IsObject() ? args.Find(key) : nullptr;
    if (v == nullptr || v->Type() != JsonType::Int)
    {
        err = ProtocolError(kJsonRpcInvalidParams,
                            std::string("argument \"") + key + "\" must be an integer handle");
        return false;
    }
    long long raw = v->AsInt();
    const long long lo = static_cast<long long>((std::numeric_limits<BookmarkHandle>::min)());
    const long long hi = static_cast<long long>((std::numeric_limits<BookmarkHandle>::max)());
    if (raw < lo || raw > hi)
    {
        err = ProtocolError(kJsonRpcInvalidParams,
                            std::string("argument \"") + key + "\" is out of range");
        return false;
    }
    out = static_cast<BookmarkHandle>(raw);
    return true;
}

void Audit(McpEngineContext& ctx, const std::string& tool, const std::string& outcome,
           const std::string& detail)
{
    if (ctx.audit != nullptr)
    {
        AuditEntry e;
        e.tool = tool;
        e.outcome = outcome;
        // Defence in depth for D-05/C.6.4: strip any URL userinfo here, at the one
        // choke point, so no call site can record a credential even by mistake.
        // Non-URL details (handles, counts, disk paths) pass through unchanged.
        e.detail = RedactSecretsForAudit(detail);
        ctx.audit->Record(e);
    }
}

// --- Individual tool handlers ------------------------------------------------

ToolCallOutcome DoFsList(const JsonValue& args, McpEngineContext& ctx)
{
    ToolCallOutcome err;
    std::string path;
    if (!RequireString(args, "path", path, err))
        return err;
    PathSpec spec = MakePathSpec(path);
    if (spec.kind == PathKind::Unknown)
    {
        Audit(ctx, "fs_list", "rejected", "invalidPath");
        return Ok(ErrorResult("invalidPath", "path is not a recognized disk or ftp path"));
    }
    if (spec.kind == PathKind::Ftp)
    {
        // Refuse rather than hand an ftp: path to the disk/UNC backend, which
        // would list an unrelated local path (a confused deputy). A client
        // reaches an FTP host through ftp_open + ftp_list. TODO(T1.4/T3.x): route
        // ftp: paths to IFtpOps once remote-path routing lands.
        Audit(ctx, "fs_list", "notImplemented", "ftp");
        return Ok(ErrorResult("notImplemented",
                              "fs_list does not yet route ftp: paths; use ftp_open then ftp_list"));
    }
    if (ctx.fileOps == nullptr)
        return Ok(ErrorResult("unavailable", "file operations backend is not available"));
    ListResult r = ctx.fileOps->List(spec);
    if (!r.ok)
    {
        Audit(ctx, "fs_list", "error", r.errorCode);
        return Ok(ErrorResult(r.errorCode.empty() ? "ioError" : r.errorCode, "listing failed"));
    }
    JsonValue entries = JsonValue::Array();
    for (const FileEntry& e : r.entries)
        entries.Push(FileEntryToJson(e));
    JsonValue structured = JsonValue::Object();
    structured.Set("entries", entries);
    Audit(ctx, "fs_list", "ok", path);
    return Ok(SuccessResult("listed " + std::to_string(r.entries.size()) + " entries", structured));
}

ToolCallOutcome DoFsStat(const JsonValue& args, McpEngineContext& ctx)
{
    ToolCallOutcome err;
    std::string path;
    if (!RequireString(args, "path", path, err))
        return err;
    PathSpec spec = MakePathSpec(path);
    if (spec.kind == PathKind::Unknown)
    {
        Audit(ctx, "fs_stat", "rejected", "invalidPath");
        return Ok(ErrorResult("invalidPath", "path is not a recognized disk or ftp path"));
    }
    if (spec.kind == PathKind::Ftp)
    {
        // See DoFsList: fs_stat has no FTP routing yet, and IFtpOps has no Stat;
        // refuse instead of statting an unrelated local path. TODO(T1.4/T3.x).
        Audit(ctx, "fs_stat", "notImplemented", "ftp");
        return Ok(ErrorResult("notImplemented",
                              "fs_stat does not yet route ftp: paths; use ftp_open then ftp_list"));
    }
    if (ctx.fileOps == nullptr)
        return Ok(ErrorResult("unavailable", "file operations backend is not available"));
    StatResult r = ctx.fileOps->Stat(spec);
    if (!r.ok)
    {
        Audit(ctx, "fs_stat", "error", r.errorCode);
        return Ok(ErrorResult(r.errorCode.empty() ? "ioError" : r.errorCode, "stat failed"));
    }
    JsonValue structured = JsonValue::Object();
    structured.Set("exists", JsonValue::Bool(r.exists));
    structured.Set("kind", JsonValue::Str(PathKindName(r.kind)));
    structured.Set("size", JsonValue::Int(static_cast<long long>(r.size)));
    structured.Set("mtime", JsonValue::Str(r.mtime));
    structured.Set("attrs", JsonValue::Int(static_cast<long long>(r.attrs)));
    Audit(ctx, "fs_stat", "ok", path);
    return Ok(SuccessResult(r.exists ? "exists" : "absent", structured));
}

ToolCallOutcome DoFsMkdir(const JsonValue& args, McpEngineContext& ctx)
{
    ToolCallOutcome err;
    std::string path;
    if (!RequireString(args, "path", path, err))
        return err;
    PathSpec spec = MakePathSpec(path);
    if (spec.kind != PathKind::Disk)
    {
        Audit(ctx, "fs_mkdir", "rejected", "invalidPath");
        return Ok(ErrorResult("invalidPath", "fs_mkdir requires a disk path"));
    }
    if (ctx.fileOps == nullptr)
        return Ok(ErrorResult("unavailable", "file operations backend is not available"));
    OpResult r = ctx.fileOps->MakeDir(spec);
    if (!r.ok)
    {
        Audit(ctx, "fs_mkdir", "error", r.errorCode);
        return Ok(ErrorResult(r.errorCode.empty() ? "ioError" : r.errorCode, r.message));
    }
    JsonValue structured = JsonValue::Object();
    structured.Set("created", JsonValue::Bool(r.flag));
    Audit(ctx, "fs_mkdir", "ok", path);
    return Ok(SuccessResult("created", structured));
}

ToolCallOutcome DoFtpListBookmarks(McpEngineContext& ctx)
{
    if (ctx.ftpOps == nullptr)
        return Ok(ErrorResult("ftpUnavailable", "the FTP plug-in is not available"));
    BookmarkList r = ctx.ftpOps->ListBookmarks();
    if (!r.ok)
    {
        Audit(ctx, "ftp_list_bookmarks", "error", r.errorCode);
        return Ok(ErrorResult(r.errorCode.empty() ? "ftpError" : r.errorCode,
                              "bookmark enumeration failed"));
    }
    JsonValue items = JsonValue::Array();
    for (const BookmarkInfo& b : r.items)
        items.Push(BookmarkToJson(b)); // never carries a password (D-05)
    JsonValue structured = JsonValue::Object();
    structured.Set("bookmarks", items);
    Audit(ctx, "ftp_list_bookmarks", "ok", std::to_string(r.items.size()) + " bookmarks");
    return Ok(SuccessResult("listed " + std::to_string(r.items.size()) + " bookmarks", structured));
}

ToolCallOutcome DoFtpOpen(const JsonValue& args, McpEngineContext& ctx)
{
    ToolCallOutcome err;
    BookmarkHandle handle = 0;
    if (!RequireHandle(args, "handle", handle, err))
        return err;
    if (ctx.ftpOps == nullptr)
        return Ok(ErrorResult("ftpUnavailable", "the FTP plug-in is not available"));
    OpenResult r = ctx.ftpOps->Open(handle);
    if (!r.ok)
    {
        // interactiveRequired is a normal, documented tool-level outcome (R-02).
        Audit(ctx, "ftp_open", "error", r.errorCode);
        return Ok(ErrorResult(r.errorCode.empty() ? "ftpError" : r.errorCode,
                              "could not open the bookmark"));
    }
    JsonValue structured = JsonValue::Object();
    structured.Set("connected", JsonValue::Bool(r.connected));
    structured.Set("initialPath", JsonValue::Str(r.initialPath));
    Audit(ctx, "ftp_open", "ok", "handle " + std::to_string(handle));
    return Ok(SuccessResult("connected", structured));
}

ToolCallOutcome DoFtpList(const JsonValue& args, McpEngineContext& ctx)
{
    ToolCallOutcome err;
    BookmarkHandle handle = 0;
    if (!RequireHandle(args, "handle", handle, err))
        return err;
    std::string remotePath;
    if (!RequireString(args, "remotePath", remotePath, err))
        return err;
    if (ctx.ftpOps == nullptr)
        return Ok(ErrorResult("ftpUnavailable", "the FTP plug-in is not available"));
    ListResult r = ctx.ftpOps->List(handle, remotePath);
    if (!r.ok)
    {
        Audit(ctx, "ftp_list", "error", r.errorCode);
        return Ok(ErrorResult(r.errorCode.empty() ? "ftpError" : r.errorCode, "listing failed"));
    }
    JsonValue entries = JsonValue::Array();
    for (const FileEntry& e : r.entries)
        entries.Push(FileEntryToJson(e));
    JsonValue structured = JsonValue::Object();
    structured.Set("entries", entries);
    Audit(ctx, "ftp_list", "ok", "handle " + std::to_string(handle));
    return Ok(SuccessResult("listed " + std::to_string(r.entries.size()) + " entries", structured));
}

// A tool whose seam call carries IMcpProgress is not wired for T0.2. It still
// appears in the catalogue so a client sees the full surface, but calling it
// returns a tool-level notImplemented result. TODO(T2.1)/TODO(T3.2): implement.
ToolCallOutcome DoNotImplemented(const std::string& tool, McpEngineContext& ctx)
{
    Audit(ctx, tool, "notImplemented", "");
    return Ok(ErrorResult("notImplemented", tool + " lands in a later phase (T2.x/T3.x)"));
}

} // namespace

JsonValue BuildToolsListResult()
{
    JsonValue tools = JsonValue::Array();

    {
        JsonValue props = JsonValue::Object();
        props.Set("path", StringProp("disk, UNC, or ftp: path to list"));
        props.Set("glob", StringProp("optional name filter"));
        props.Set("maxEntries", IntProp("optional cap on returned entries"));
        tools.Push(ToolEntry("fs_list", "List a directory on a disk, UNC, or ftp path.",
                             ObjectSchema(props, RequiredList({"path"}))));
    }
    {
        JsonValue props = JsonValue::Object();
        props.Set("path", StringProp("disk, UNC, or ftp: path to stat"));
        tools.Push(ToolEntry("fs_stat", "Read metadata for a single item.",
                             ObjectSchema(props, RequiredList({"path"}))));
    }
    {
        JsonValue props = JsonValue::Object();
        props.Set("source", StringProp("source path (any kind)"));
        props.Set("target", StringProp("target path (any kind)"));
        props.Set("overwrite", BoolProp("overwrite an existing target (default false)"));
        tools.Push(ToolEntry("fs_copy", "Copy a file; disk<->ftp is a transfer.",
                             ObjectSchema(props, RequiredList({"source", "target"}))));
    }
    {
        JsonValue props = JsonValue::Object();
        props.Set("source", StringProp("source path (any kind)"));
        props.Set("target", StringProp("target path (any kind)"));
        props.Set("overwrite", BoolProp("overwrite an existing target (default false)"));
        tools.Push(ToolEntry("fs_move", "Move a file; cross-volume/kind is copy+delete.",
                             ObjectSchema(props, RequiredList({"source", "target"}))));
    }
    {
        JsonValue props = JsonValue::Object();
        props.Set("path", StringProp("path to delete"));
        props.Set("recursive", BoolProp("recurse into directories (default false)"));
        props.Set("allowDelete", BoolProp("must be true to proceed (guard)"));
        tools.Push(ToolEntry("fs_delete", "Delete a file or directory (guarded).",
                             ObjectSchema(props, RequiredList({"path", "allowDelete"}))));
    }
    {
        JsonValue props = JsonValue::Object();
        props.Set("path", StringProp("disk path to create"));
        tools.Push(ToolEntry("fs_mkdir", "Create a directory, including intermediates.",
                             ObjectSchema(props, RequiredList({"path"}))));
    }
    {
        JsonValue props = JsonValue::Object();
        tools.Push(ToolEntry("ftp_list_bookmarks",
                             "List saved FTP hosts (never returns a password).",
                             ObjectSchema(props, RequiredList({}))));
    }
    {
        JsonValue props = JsonValue::Object();
        props.Set("handle", IntProp("bookmark handle from ftp_list_bookmarks"));
        tools.Push(ToolEntry("ftp_open", "Open a saved FTP host using stored credentials.",
                             ObjectSchema(props, RequiredList({"handle"}))));
    }
    {
        JsonValue props = JsonValue::Object();
        props.Set("handle", IntProp("bookmark handle from ftp_list_bookmarks"));
        props.Set("remotePath", StringProp("remote directory to list"));
        tools.Push(ToolEntry("ftp_list", "List a remote directory on a saved FTP host.",
                             ObjectSchema(props, RequiredList({"handle", "remotePath"}))));
    }

    JsonValue result = JsonValue::Object();
    result.Set("tools", tools);
    return result;
}

ToolCallOutcome DispatchToolCall(const std::string& name, const JsonValue& arguments,
                                 McpEngineContext& ctx)
{
    // Unknown tool is a transport-level error, not a tool result (C.3.5).
    if (name == "fs_list")
        return DoFsList(arguments, ctx);
    if (name == "fs_stat")
        return DoFsStat(arguments, ctx);
    if (name == "fs_mkdir")
        return DoFsMkdir(arguments, ctx);
    if (name == "ftp_list_bookmarks")
        return DoFtpListBookmarks(ctx);
    if (name == "ftp_open")
        return DoFtpOpen(arguments, ctx);
    if (name == "ftp_list")
        return DoFtpList(arguments, ctx);
    if (name == "fs_copy" || name == "fs_move" || name == "fs_delete")
        return DoNotImplemented(name, ctx);

    return ProtocolError(kJsonRpcMethodNotFound, "unknown tool: " + name);
}

} // namespace mcp
