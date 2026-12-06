// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP tool registry and dispatch (mcp-spec.md C.3.3), declared in tools.h.
//
// T1.3: the catalogue is the single authoritative registry. `tools/list` is
// built from it, and `tools/call` resolves the tool and validates its arguments
// against the tool's own advertised JSON Schema BEFORE any handler runs — an
// unknown tool is -32601 and schema-invalid arguments are -32602 (C.3.5),
// decided in one place rather than by ad-hoc per-handler checks that could drift
// from the published schema.
//
// Engine invariant (T0.2): standard library only, and no dependence on `char`
// signedness.
//
//****************************************************************************

#include "tools.h"

#include "path_kind.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <limits>
#include <utility>
#include <vector>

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
// These build the catalogue's input schemas. As of T1.3 they are authoritative:
// DispatchToolCall validates every argument object against them before dispatch,
// so a schema here is a contract, not documentation.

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

// An integer property bounded to [minimum, maximum]. The bookmark handle uses it
// so a value that cannot name a real saved host (fractional, or outside the
// handle's integer width) is rejected as -32602 during validation, never
// silently narrowed onto a *different* host and its stored credentials at
// dispatch (mcp-spec.md D-05, C.3.5).
JsonValue IntPropRanged(const std::string& description, long long minimum, long long maximum)
{
    JsonValue p = IntProp(description);
    p.Set("minimum", JsonValue::Int(minimum));
    p.Set("maximum", JsonValue::Int(maximum));
    return p;
}

JsonValue ObjectSchema(JsonValue properties, JsonValue required)
{
    JsonValue schema = JsonValue::Object();
    schema.Set("type", JsonValue::Str("object"));
    schema.Set("properties", properties);
    if (required.Size() > 0)
        schema.Set("required", required);
    // Strict catalogue (T1.3, defence in depth per D-07): an argument the schema
    // does not declare is a client mistake on a security-sensitive surface, so it
    // is rejected rather than ignored. The validator reads this flag.
    schema.Set("additionalProperties", JsonValue::Bool(false));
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

// --- Authoritative tool catalogue (registry) ---------------------------------
// One immutable record per MCP tool. Both `tools/list` and the `tools/call`
// argument validator read this list, so the advertised schema and the validated
// contract are the same object and cannot drift (T1.3).

struct ToolDef
{
    std::string name;
    std::string description;
    JsonValue schema;
};

const std::vector<ToolDef>& ToolCatalogue()
{
    // Built once on first use and never mutated; the engine reads it from the
    // dispatcher (which may run on a worker thread), and a const immutable value
    // is safe to share. Initialization is not before main(), so there is no
    // static-initialization-order concern.
    static const std::vector<ToolDef> catalogue = [] {
        // A bookmark handle is a BookmarkHandle (int); bound the schema to that
        // integer width so an out-of-range value is a validation error (D-05).
        const long long handleMin = static_cast<long long>((std::numeric_limits<BookmarkHandle>::min)());
        const long long handleMax = static_cast<long long>((std::numeric_limits<BookmarkHandle>::max)());

        std::vector<ToolDef> c;

        {
            JsonValue props = JsonValue::Object();
            props.Set("path", StringProp("disk, UNC, or ftp: path to list"));
            props.Set("glob", StringProp("optional name filter"));
            props.Set("maxEntries", IntProp("optional cap on returned entries"));
            c.push_back({"fs_list", "List a directory on a disk, UNC, or ftp path.",
                         ObjectSchema(props, RequiredList({"path"}))});
        }
        {
            JsonValue props = JsonValue::Object();
            props.Set("path", StringProp("disk, UNC, or ftp: path to stat"));
            c.push_back({"fs_stat", "Read metadata for a single item.",
                         ObjectSchema(props, RequiredList({"path"}))});
        }
        {
            JsonValue props = JsonValue::Object();
            props.Set("source", StringProp("source path (any kind)"));
            props.Set("target", StringProp("target path (any kind)"));
            props.Set("overwrite", BoolProp("overwrite an existing target (default false)"));
            c.push_back({"fs_copy", "Copy a file; disk<->ftp is a transfer.",
                         ObjectSchema(props, RequiredList({"source", "target"}))});
        }
        {
            JsonValue props = JsonValue::Object();
            props.Set("source", StringProp("source path (any kind)"));
            props.Set("target", StringProp("target path (any kind)"));
            props.Set("overwrite", BoolProp("overwrite an existing target (default false)"));
            c.push_back({"fs_move", "Move a file; cross-volume/kind is copy+delete.",
                         ObjectSchema(props, RequiredList({"source", "target"}))});
        }
        {
            JsonValue props = JsonValue::Object();
            props.Set("path", StringProp("path to delete"));
            props.Set("recursive", BoolProp("recurse into directories (default false)"));
            props.Set("allowDelete", BoolProp("must be true to proceed (guard)"));
            c.push_back({"fs_delete", "Delete a file or directory (guarded).",
                         ObjectSchema(props, RequiredList({"path", "allowDelete"}))});
        }
        {
            JsonValue props = JsonValue::Object();
            props.Set("path", StringProp("disk path to create"));
            c.push_back({"fs_mkdir", "Create a directory, including intermediates.",
                         ObjectSchema(props, RequiredList({"path"}))});
        }
        {
            JsonValue props = JsonValue::Object();
            c.push_back({"ftp_list_bookmarks", "List saved FTP hosts (never returns a password).",
                         ObjectSchema(props, RequiredList({}))});
        }
        {
            JsonValue props = JsonValue::Object();
            props.Set("handle", IntPropRanged("bookmark handle from ftp_list_bookmarks", handleMin, handleMax));
            c.push_back({"ftp_open", "Open a saved FTP host using stored credentials.",
                         ObjectSchema(props, RequiredList({"handle"}))});
        }
        {
            JsonValue props = JsonValue::Object();
            props.Set("handle", IntPropRanged("bookmark handle from ftp_list_bookmarks", handleMin, handleMax));
            props.Set("remotePath", StringProp("remote directory to list"));
            c.push_back({"ftp_list", "List a remote directory on a saved FTP host.",
                         ObjectSchema(props, RequiredList({"handle", "remotePath"}))});
        }

        return c;
    }();
    return catalogue;
}

const ToolDef* FindTool(const std::string& name)
{
    for (const ToolDef& def : ToolCatalogue())
    {
        if (def.name == name)
            return &def;
    }
    return nullptr;
}

// --- Schema-driven argument validation (T1.3) --------------------------------
// A bounded JSON-Schema subset sufficient for the catalogue: an object schema
// with typed, optionally-required properties, optional integer bounds, and no
// additional members. It never recurses into nested object/array item schemas
// (the catalogue has none), so it cannot be driven to over-recurse by input.

bool TypeMatches(const std::string& expected, const JsonValue& value)
{
    if (expected == "string") return value.IsString();
    if (expected == "integer") return value.Type() == JsonType::Int; // reject reals and bools
    if (expected == "number") return value.IsNumber();
    if (expected == "boolean") return value.IsBool();
    if (expected == "array") return value.IsArray();
    if (expected == "object") return value.IsObject();
    return true; // an unconstrained type accepts any value
}

// Validates `args` against a catalogue `schema`. Returns false and a
// human-readable reason on the first violation; the caller maps that to -32602.
bool ValidateArguments(const JsonValue& schema, const JsonValue& args, std::string& error)
{
    // Catalogue schemas are object schemas; arguments arrive as an object (the
    // session substitutes an empty object for an omitted "arguments"). Anything
    // else (e.g. "arguments": 42) is schema-invalid, not a silent empty object.
    if (!args.IsObject())
    {
        error = "arguments must be a JSON object";
        return false;
    }

    const JsonValue* properties = schema.Find("properties");
    const JsonValue* required = schema.Find("required");

    // Every required property must be present.
    if (required != nullptr && required->IsArray())
    {
        for (size_t i = 0; i < required->Size(); ++i)
        {
            const JsonValue& name = required->At(i);
            if (name.IsString() && args.Find(name.AsString()) == nullptr)
            {
                error = "missing required argument \"" + name.AsString() + "\"";
                return false;
            }
        }
    }

    bool allowAdditional = false;
    const JsonValue* additional = schema.Find("additionalProperties");
    if (additional != nullptr && additional->IsBool())
        allowAdditional = additional->AsBool();

    for (const std::pair<std::string, JsonValue>& member : args.Members())
    {
        const std::string& key = member.first;
        const JsonValue* propSchema = properties != nullptr ? properties->Find(key) : nullptr;
        if (propSchema == nullptr)
        {
            if (!allowAdditional)
            {
                error = "unknown argument \"" + key + "\"";
                return false;
            }
            continue; // an additional property, permitted and unconstrained
        }

        const JsonValue* type = propSchema->Find("type");
        if (type != nullptr && type->IsString())
        {
            if (!TypeMatches(type->AsString(), member.second))
            {
                error = "argument \"" + key + "\" must be of type " + type->AsString();
                return false;
            }
            if (type->AsString() == "integer" && member.second.Type() == JsonType::Int)
            {
                long long n = member.second.AsInt();
                const JsonValue* minimum = propSchema->Find("minimum");
                const JsonValue* maximum = propSchema->Find("maximum");
                if ((minimum != nullptr && minimum->Type() == JsonType::Int && n < minimum->AsInt()) ||
                    (maximum != nullptr && maximum->Type() == JsonType::Int && n > maximum->AsInt()))
                {
                    error = "argument \"" + key + "\" is out of range";
                    return false;
                }
            }
        }
    }
    return true;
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

// Reads an argument the schema has already validated. DispatchToolCall validates
// every argument object against the tool schema before a handler runs, so these
// never fail for a dispatched call; the fallbacks only keep a mis-wired direct
// call from dereferencing a missing field rather than returning a default.
const std::string& ArgString(const JsonValue& args, const char* key)
{
    static const std::string kEmpty;
    const JsonValue* v = args.IsObject() ? args.Find(key) : nullptr;
    return (v != nullptr && v->IsString()) ? v->AsString() : kEmpty;
}

BookmarkHandle ArgHandle(const JsonValue& args, const char* key)
{
    const JsonValue* v = args.IsObject() ? args.Find(key) : nullptr;
    return (v != nullptr && v->Type() == JsonType::Int) ? static_cast<BookmarkHandle>(v->AsInt()) : 0;
}

bool ArgBool(const JsonValue& args, const char* key)
{
    const JsonValue* v = args.IsObject() ? args.Find(key) : nullptr;
    return (v != nullptr && v->IsBool()) ? v->AsBool() : false;
}

// Like ArgBool, but returns 'fallback' when the key is absent, so a server-side
// default can apply to an omitted flag. A present-but-wrong-type value (which the
// schema validation already rejects before dispatch) reads as false.
bool ArgBoolOr(const JsonValue& args, const char* key, bool fallback)
{
    const JsonValue* v = args.IsObject() ? args.Find(key) : nullptr;
    if (v == nullptr)
        return fallback;
    return v->IsBool() ? v->AsBool() : false;
}

// Collects the guard flags (mcp-spec.md D-07). recursive and allowDelete always
// default false, so a client must opt in to every destructive action. overwrite
// also defaults false UNLESS the host enabled DefaultOverwrite (C.7): then an
// omitted overwrite flag takes that server default, while an explicit client flag
// still wins. The overwrite guard is unchanged -- overwriting an existing target
// needs the effective flag true, whatever supplied it.
OpFlags ReadOpFlags(const JsonValue& args, bool defaultOverwrite)
{
    OpFlags flags;
    flags.overwrite = ArgBoolOr(args, "overwrite", defaultOverwrite);
    flags.recursive = ArgBool(args, "recursive");
    flags.allowDelete = ArgBool(args, "allowDelete");
    return flags;
}

// 'bytes' defaults to -1 ("not applicable"); the byte-bearing ops (copy/move/
// delete) pass their processed count so the audit log can record it (C.6.4).
void Audit(McpEngineContext& ctx, const std::string& tool, const std::string& outcome,
           const std::string& detail, long long bytes = -1)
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
        e.bytes = bytes;
        ctx.audit->Record(e);
    }
}

// Normalizes a disk path argument and confines it to the policy allowlist for the
// given access (T1.4, mcp-spec.md C.6.3). On success fills spec.normalized with
// the \\?\ form the operation backends use and returns true. On a rejection it
// sets `out` to a tool-level error result — a stable form code (invalidPath,
// streamPath, escapesRoot, shortName8dot3, devicePath, ...) for a path that
// cannot be confined, or accessDenied for one outside the allowlist — and returns
// false; the caller returns `out` unchanged. A null policy is treated as an empty,
// fail-closed allowlist, so a mis-wired host confines everything out rather than
// leaving disk operations unguarded.
bool ResolveDiskPath(McpEngineContext& ctx, const char* tool, const std::string& raw,
                     PathAccess access, PathSpec& spec, ToolCallOutcome& out)
{
    std::string normalized;
    std::string reason;
    if (!NormalizeDiskPath(raw, normalized, reason))
    {
        Audit(ctx, tool, "rejected", reason);
        out = Ok(ErrorResult(reason.empty() ? "invalidPath" : reason,
                             "path could not be normalized for confinement"));
        return false;
    }
    static const RootAllowlist kFailClosed; // empty allowlist used when no policy is wired
    const RootAllowlist& allow = (ctx.policy != nullptr) ? *ctx.policy : kFailClosed;
    if (!IsDiskPathAllowed(normalized, allow, access))
    {
        Audit(ctx, tool, "rejected", "accessDenied");
        out = Ok(ErrorResult("accessDenied",
                             access == PathAccess::Write
                                 ? "path is outside the configured write allowlist"
                                 : "path is outside the configured read allowlist"));
        return false;
    }
    spec.normalized = normalized;
    return true;
}

// Case-insensitive ASCII compare for host/user matching. Reads each byte as its
// unsigned value so the plug-in build (/J) and the console test agree, matching
// the engine invariant used throughout path_kind (T0.2). FTP hosts and the
// "anonymous" user are ASCII, so a byte-wise fold is sufficient.
bool EqualsAsciiCi(const std::string& a, const std::string& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb)
            return false;
    }
    return true;
}

// Resolves an ftp:/ftps: endpoint string to the saved bookmark it names and the
// remote path within it, so a tool taking an ftp: path reuses the same
// handle-addressed IFtpOps as the ftp_* tools (mcp-spec.md C.3.4). Matches a
// bookmark by host (case-insensitive) and port (a URL with no port uses the
// default FTP port 21) and, when the URL carries one, user. On a match fills
// `handle` + `remotePath` and returns true. On failure returns false and sets a
// tool-level code + message: "ftpUnavailable" (no FTP plug-in), "invalidPath"
// (unparseable URL), "tlsRequired" when an ftps:// URL matches only a plaintext
// bookmark (never silently downgraded), or "interactiveRequired" when no saved
// bookmark covers the host — headless cannot supply credentials for an unknown
// host (C.3.5). No URL password is ever consulted (ParseFtpUrl drops it); the
// bookmark's stored credential stays inside the FTP plug-in (D-05).
bool ResolveFtpEndpoint(McpEngineContext& ctx, const std::string& raw, BookmarkHandle& handle,
                        std::string& remotePath, std::string& code, std::string& message)
{
    if (ctx.ftpOps == nullptr)
    {
        code = "ftpUnavailable";
        message = "the FTP plug-in is not available";
        return false;
    }
    FtpUrlParts parts;
    if (!ParseFtpUrl(raw, parts))
    {
        code = "invalidPath";
        message = "the ftp path could not be parsed";
        return false;
    }
    BookmarkList bl = ctx.ftpOps->ListBookmarks();
    if (!bl.ok)
    {
        code = bl.errorCode.empty() ? "ftpUnavailable" : bl.errorCode;
        message = "bookmark enumeration failed";
        return false;
    }
    const int effPort = parts.port != 0 ? parts.port : 21;
    bool sawInsecureMatch = false; // host/port/user matched, but the bookmark is plain FTP
    for (const BookmarkInfo& b : bl.items)
    {
        if (!EqualsAsciiCi(b.host, parts.host) || b.port != effPort)
            continue;
        if (!parts.user.empty() && !EqualsAsciiCi(b.user, parts.user))
            continue;
        // An ftps:// URL demands an encrypted control connection. Never silently
        // fall back to a plaintext bookmark (protocol == 0) -- that would send the
        // stored credential in the clear (mcp-spec.md D-05). Skip the plain match
        // and remember it so the refusal explains why rather than looking like "no
        // bookmark". A plain ftp:// URL (parts.secure == false) is unaffected.
        if (parts.secure && b.protocol == 0)
        {
            sawInsecureMatch = true;
            continue;
        }
        handle = b.handle;
        remotePath = parts.remotePath;
        return true;
    }
    if (sawInsecureMatch)
    {
        code = "tlsRequired";
        message = "ftps:// requires a TLS (FTPS) bookmark, but the saved bookmark for this host "
                  "uses plain FTP; refusing to send the stored credential unencrypted";
        return false;
    }
    code = "interactiveRequired";
    message = "no saved FTP bookmark matches the ftp path; open it interactively first";
    return false;
}

// Build a disk PathSpec for a unique scratch file under 'tempDir', used only for
// bounded ftp<->ftp staging (T3.3). Only 'raw' and 'kind' are set: the disk
// backend normalizes 'raw' when 'normalized' is empty, and the scratch path is
// internal, so it is deliberately never run through the allowlist. The name
// carries the target leaf (for readable logs) behind a per-process-unique prefix
// so two concurrent transfers never collide; the atomic counter makes the
// increment race-free, and the steady-clock seed keeps names distinct across
// process restarts (a stale same-name file is harmless: the download overwrites).
// Construct a filesystem path from a UTF-8 byte string without the deprecated
// u8path (C++20+) and without an aliasing cast: copy each byte into a char8_t
// string, whose filesystem::path ctor is defined to interpret UTF-8. Used only
// for the internal ftp<->ftp staging file, which the engine sizes and removes
// directly (std-lib only, host-independent) rather than through the fileOps
// backend -- that backend confines every path to the allowlist (defence in
// depth), so it would refuse a scratch path outside every configured root.
std::filesystem::path Utf8Path(const std::string& utf8)
{
    std::u8string s;
    s.reserve(utf8.size());
    for (unsigned char c : utf8)
        s.push_back(static_cast<char8_t>(c));
    return std::filesystem::path(s);
}

PathSpec MakeStagingSpec(const std::string& tempDir, const std::string& remote)
{
    std::string dir = tempDir;
    if (!dir.empty() && dir.back() != '\\' && dir.back() != '/')
        dir.push_back('\\');
    size_t slash = remote.find_last_of('/');
    std::string leaf = (slash == std::string::npos) ? remote : remote.substr(slash + 1);
    if (leaf.empty())
        leaf = "stage";
    static std::atomic<unsigned long long> seq{0};
    const unsigned long long n = seq.fetch_add(1, std::memory_order_relaxed);
    const unsigned long long seed =
        static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
    PathSpec spec;
    spec.kind = PathKind::Disk;
    spec.raw = dir + "mcpftp_" + std::to_string(seed) + "_" + std::to_string(n) + "_" + leaf;
    return spec;
}

// --- Individual tool handlers ------------------------------------------------
// Each handler runs only after DispatchToolCall has validated its arguments
// against the tool schema, so required arguments are present, correctly typed,
// and in range; the handlers therefore read arguments directly and spend their
// checks on semantics (path kind, backend availability) rather than shape.

ToolCallOutcome DoFsList(const JsonValue& args, McpEngineContext& ctx)
{
    const std::string& path = ArgString(args, "path");
    PathSpec spec = MakePathSpec(path);
    if (spec.kind == PathKind::Unknown)
    {
        Audit(ctx, "fs_list", "rejected", "invalidPath");
        return Ok(ErrorResult("invalidPath", "path is not a recognized disk or ftp path"));
    }
    if (spec.kind == PathKind::Ftp)
    {
        // Route an ftp: path to the FTP backend by resolving it to the saved
        // bookmark it names (T3.2, C.3.4). fs_list on an ftp: path is thus the
        // general form of ftp_list, which addresses the same List op by handle.
        BookmarkHandle handle = 0;
        std::string remotePath, code, message;
        if (!ResolveFtpEndpoint(ctx, path, handle, remotePath, code, message))
        {
            Audit(ctx, "fs_list", "error", path); // RedactSecretsForAudit strips any URL userinfo
            return Ok(ErrorResult(code, message));
        }
        ListResult r = ctx.ftpOps->List(handle, remotePath);
        if (!r.ok)
        {
            Audit(ctx, "fs_list", "error", r.errorCode);
            return Ok(ErrorResult(r.errorCode.empty() ? "ftpError" : r.errorCode, "listing failed"));
        }
        JsonValue ftpEntries = JsonValue::Array();
        for (const FileEntry& e : r.entries)
            ftpEntries.Push(FileEntryToJson(e));
        JsonValue ftpStructured = JsonValue::Object();
        ftpStructured.Set("entries", ftpEntries);
        Audit(ctx, "fs_list", "ok", path);
        return Ok(SuccessResult("listed " + std::to_string(r.entries.size()) + " entries", ftpStructured));
    }
    // Normalize and confine the disk path before reading (T1.4, C.6.3).
    ToolCallOutcome denied;
    if (!ResolveDiskPath(ctx, "fs_list", path, PathAccess::Read, spec, denied))
        return denied;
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
    const std::string& path = ArgString(args, "path");
    PathSpec spec = MakePathSpec(path);
    if (spec.kind == PathKind::Unknown)
    {
        Audit(ctx, "fs_stat", "rejected", "invalidPath");
        return Ok(ErrorResult("invalidPath", "path is not a recognized disk or ftp path"));
    }
    if (spec.kind == PathKind::Ftp)
    {
        // The ABI has no Stat, so derive it from the parent listing (T3.3, C.4.3):
        // the root always exists and is a directory; otherwise list the parent and
        // match the leaf by name, reporting absent when it is not present. kind is
        // the path kind ("ftp"), and the file/directory distinction (as everywhere
        // else) rides in attrs (FILE_ATTRIBUTE_DIRECTORY, 0x10).
        BookmarkHandle handle = 0;
        std::string remotePath, code, message;
        if (!ResolveFtpEndpoint(ctx, path, handle, remotePath, code, message))
        {
            Audit(ctx, "fs_stat", "error", path);
            return Ok(ErrorResult(code, message));
        }
        std::string rp = remotePath;
        while (rp.size() > 1 && rp.back() == '/')
            rp.pop_back(); // a trailing slash never changes what is being stat-ed
        JsonValue structured = JsonValue::Object();
        structured.Set("kind", JsonValue::Str("ftp"));
        if (rp.empty() || rp == "/")
        {
            structured.Set("exists", JsonValue::Bool(true));
            structured.Set("size", JsonValue::Int(0));
            structured.Set("mtime", JsonValue::Str(""));
            structured.Set("attrs", JsonValue::Int(0x10)); // FILE_ATTRIBUTE_DIRECTORY
            Audit(ctx, "fs_stat", "ok", path);
            return Ok(SuccessResult("exists", structured));
        }
        size_t slash = rp.find_last_of('/');
        std::string parent = (slash == 0) ? "/" : rp.substr(0, slash);
        std::string leaf = rp.substr(slash + 1);
        ListResult r = ctx.ftpOps->List(handle, parent);
        if (!r.ok)
        {
            Audit(ctx, "fs_stat", "error", r.errorCode);
            return Ok(ErrorResult(r.errorCode.empty() ? "ftpError" : r.errorCode, "stat failed"));
        }
        const FileEntry* match = nullptr;
        for (const FileEntry& e : r.entries)
        {
            if (e.name == leaf)
            {
                match = &e;
                break;
            }
        }
        if (match == nullptr)
        {
            structured.Set("exists", JsonValue::Bool(false));
            structured.Set("size", JsonValue::Int(0));
            structured.Set("mtime", JsonValue::Str(""));
            structured.Set("attrs", JsonValue::Int(0));
            Audit(ctx, "fs_stat", "ok", path);
            return Ok(SuccessResult("absent", structured));
        }
        structured.Set("exists", JsonValue::Bool(true));
        structured.Set("size", JsonValue::Int(static_cast<long long>(match->size)));
        structured.Set("mtime", JsonValue::Str(match->mtime));
        structured.Set("attrs", JsonValue::Int(static_cast<long long>(match->attrs)));
        Audit(ctx, "fs_stat", "ok", path);
        return Ok(SuccessResult("exists", structured));
    }
    // Normalize and confine the disk path before reading (T1.4, C.6.3).
    ToolCallOutcome denied;
    if (!ResolveDiskPath(ctx, "fs_stat", path, PathAccess::Read, spec, denied))
        return denied;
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
    const std::string& path = ArgString(args, "path");
    PathSpec spec = MakePathSpec(path);
    if (spec.kind == PathKind::Unknown)
    {
        Audit(ctx, "fs_mkdir", "rejected", "invalidPath");
        return Ok(ErrorResult("invalidPath", "path is not a recognized disk or ftp path"));
    }
    if (spec.kind == PathKind::Ftp)
    {
        // Remote mkdir over the FTP automation ABI (T3.3, C.4.3). Confinement is
        // the bookmark set, not the disk allowlist (as with the other ftp tools):
        // resolve the ftp URL to a saved bookmark + remote path, then create.
        BookmarkHandle handle = 0;
        std::string remotePath, code, message;
        if (!ResolveFtpEndpoint(ctx, path, handle, remotePath, code, message))
        {
            Audit(ctx, "fs_mkdir", "error", path);
            return Ok(ErrorResult(code, message));
        }
        OpResult r = ctx.ftpOps->MakeDir(handle, remotePath);
        if (!r.ok)
        {
            Audit(ctx, "fs_mkdir", "error", r.errorCode);
            return Ok(ErrorResult(r.errorCode.empty() ? "ftpError" : r.errorCode,
                                  r.message.empty() ? "mkdir failed" : r.message));
        }
        JsonValue structured = JsonValue::Object();
        structured.Set("created", JsonValue::Bool(r.flag));
        Audit(ctx, "fs_mkdir", "ok", path);
        return Ok(SuccessResult("created", structured));
    }
    // mkdir is a write: confine the target to the allowlist (T1.4, C.6.3).
    ToolCallOutcome denied;
    if (!ResolveDiskPath(ctx, "fs_mkdir", path, PathAccess::Write, spec, denied))
        return denied;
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
    BookmarkHandle handle = ArgHandle(args, "handle");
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
    BookmarkHandle handle = ArgHandle(args, "handle");
    const std::string& remotePath = ArgString(args, "remotePath");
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

// fs_delete: enforces the allowDelete guard (D-07) and, for a disk path,
// normalization + write confinement (T1.4), then performs the removal through
// IFileOps with cooperative cancellation (T2.2). The recursive/reparse guards
// are enforced inside the backend where the filesystem is known.
ToolCallOutcome DoFsDelete(const JsonValue& args, McpEngineContext& ctx, IMcpProgress& progress)
{
    // fs_delete ignores overwrite, but pass the host default uniformly so every
    // handler reads flags the same way.
    OpFlags flags = ReadOpFlags(args, ctx.defaultOverwrite);
    if (!flags.allowDelete)
    {
        // The guard is value-level: the schema requires the key, this requires true.
        Audit(ctx, "fs_delete", "rejected", "allowDeleteRequired");
        return Ok(ErrorResult("allowDeleteRequired", "fs_delete requires allowDelete:true (guard)"));
    }
    const std::string& path = ArgString(args, "path");
    PathSpec spec = MakePathSpec(path);
    if (spec.kind == PathKind::Ftp)
    {
        // Remote delete (T3.2): the allowDelete guard above is kind-independent, so
        // it has already gated this. Resolve the ftp: path to its bookmark and hand
        // the remote path to the FTP backend; recursive directory removal still
        // requires the recursive flag, enforced in the driver/engine.
        BookmarkHandle handle = 0;
        std::string remotePath, code, message;
        if (!ResolveFtpEndpoint(ctx, path, handle, remotePath, code, message))
        {
            Audit(ctx, "fs_delete", "error", path);
            return Ok(ErrorResult(code, message));
        }
        OpResult r = ctx.ftpOps->Delete(handle, remotePath, flags, progress);
        if (!r.ok)
        {
            Audit(ctx, "fs_delete", "error", r.errorCode);
            return Ok(ErrorResult(r.errorCode.empty() ? "ftpError" : r.errorCode,
                                  r.message.empty() ? "delete failed" : r.message));
        }
        JsonValue ftpStructured = JsonValue::Object();
        ftpStructured.Set("deleted", JsonValue::Bool(r.flag));
        Audit(ctx, "fs_delete", "ok", path);
        return Ok(SuccessResult("deleted", ftpStructured));
    }
    if (spec.kind != PathKind::Disk)
    {
        Audit(ctx, "fs_delete", "rejected", "invalidPath");
        return Ok(ErrorResult("invalidPath", "path is not a recognized disk or ftp path"));
    }
    ToolCallOutcome denied;
    if (!ResolveDiskPath(ctx, "fs_delete", path, PathAccess::Write, spec, denied))
        return denied;
    if (ctx.fileOps == nullptr)
        return Ok(ErrorResult("unavailable", "file operations backend is not available"));
    OpResult r = ctx.fileOps->Delete(spec, flags, progress);
    if (!r.ok)
    {
        Audit(ctx, "fs_delete", "error", r.errorCode);
        return Ok(ErrorResult(r.errorCode.empty() ? "ioError" : r.errorCode,
                              r.message.empty() ? "delete failed" : r.message));
    }
    JsonValue structured = JsonValue::Object();
    structured.Set("deleted", JsonValue::Bool(r.flag));
    Audit(ctx, "fs_delete", "ok", path, static_cast<long long>(r.bytes));
    return Ok(SuccessResult("deleted", structured));
}

// fs_copy / fs_move: classifies both endpoints and confines any disk endpoint —
// a copy source is a read, a move source is removed (a write), and both targets
// are writes (mcp-spec.md C.6.3) — then performs a disk<->disk transfer through
// IFileOps with progress and cooperative cancellation (T2.2). The overwrite and
// reparse guards are enforced inside the backend where target existence and the
// filesystem are known. A copy/move with an ftp: endpoint defers to T3.3.
ToolCallOutcome DoFsCopyOrMove(const std::string& tool, const JsonValue& args, McpEngineContext& ctx,
                               IMcpProgress& progress)
{
    const bool isMove = (tool == "fs_move");
    const OpFlags flags = ReadOpFlags(args, ctx.defaultOverwrite);
    const std::string& source = ArgString(args, "source");
    const std::string& target = ArgString(args, "target");
    PathSpec srcSpec = MakePathSpec(source);
    PathSpec dstSpec = MakePathSpec(target);
    if (srcSpec.kind == PathKind::Unknown)
    {
        Audit(ctx, tool, "rejected", "invalidSource");
        return Ok(ErrorResult("invalidPath", "source is not a recognized disk or ftp path"));
    }
    if (dstSpec.kind == PathKind::Unknown)
    {
        Audit(ctx, tool, "rejected", "invalidTarget");
        return Ok(ErrorResult("invalidPath", "target is not a recognized disk or ftp path"));
    }
    ToolCallOutcome denied;
    // ResolveDiskPath takes the tool name as const char*; fs_copy/fs_move hold it
    // as a std::string, so pass its C string.
    if (srcSpec.kind == PathKind::Disk &&
        !ResolveDiskPath(ctx, tool.c_str(), source, isMove ? PathAccess::Write : PathAccess::Read, srcSpec,
                         denied))
        return denied;
    if (dstSpec.kind == PathKind::Disk &&
        !ResolveDiskPath(ctx, tool.c_str(), target, PathAccess::Write, dstSpec, denied))
        return denied;

    // Cross-kind transfer (T3.3). An ftp: source with a disk target is a download;
    // a disk source with an ftp: target is an upload. A cross-kind fs_move adds a
    // source delete after a successful transfer (copy + delete), so the move leaves
    // only the target; a delete failure after a good transfer is reported honestly
    // because the data already lives at the destination. ftp -> ftp is handled next.
    if (srcSpec.kind == PathKind::Ftp && dstSpec.kind == PathKind::Disk)
    {
        BookmarkHandle handle = 0;
        std::string remote, code, message;
        if (!ResolveFtpEndpoint(ctx, source, handle, remote, code, message))
        {
            Audit(ctx, tool, "error", source);
            return Ok(ErrorResult(code, message));
        }
        OpResult dr = ctx.ftpOps->Download(handle, remote, dstSpec, flags, progress);
        if (!dr.ok)
        {
            Audit(ctx, tool, "error", dr.errorCode);
            return Ok(ErrorResult(dr.errorCode.empty() ? "ftpError" : dr.errorCode,
                                  dr.message.empty() ? "download failed" : dr.message));
        }
        if (isMove)
        {
            // The move itself authorizes removing the source, so set the delete
            // guard here rather than demanding allowDelete on an fs_move call.
            OpFlags delFlags = flags;
            delFlags.allowDelete = true;
            OpResult del = ctx.ftpOps->Delete(handle, remote, delFlags, progress);
            if (!del.ok)
            {
                Audit(ctx, tool, "error", del.errorCode);
                return Ok(ErrorResult(del.errorCode.empty() ? "ftpError" : del.errorCode,
                                      "downloaded to the target but could not remove the remote source"));
            }
            JsonValue moved = JsonValue::Object();
            moved.Set("moved", JsonValue::Bool(true));
            Audit(ctx, tool, "ok", source + " -> " + target);
            return Ok(SuccessResult("moved", moved));
        }
        // Report the bytes actually landed on disk; the ftp transfer is not
        // byte-compared, so verified stays false (honest, unlike a disk copy).
        uint64_t landed = 0;
        if (ctx.fileOps != nullptr)
        {
            StatResult st = ctx.fileOps->Stat(dstSpec);
            if (st.ok && st.exists)
                landed = st.size;
        }
        JsonValue ftpStructured = JsonValue::Object();
        ftpStructured.Set("bytesCopied", JsonValue::Int(static_cast<long long>(landed)));
        ftpStructured.Set("verified", JsonValue::Bool(false));
        Audit(ctx, tool, "ok", source + " -> " + target, static_cast<long long>(landed));
        return Ok(SuccessResult("copied", ftpStructured));
    }
    if (srcSpec.kind == PathKind::Disk && dstSpec.kind == PathKind::Ftp)
    {
        BookmarkHandle handle = 0;
        std::string remote, code, message;
        if (!ResolveFtpEndpoint(ctx, target, handle, remote, code, message))
        {
            Audit(ctx, tool, "error", target);
            return Ok(ErrorResult(code, message));
        }
        OpResult ur = ctx.ftpOps->Upload(handle, srcSpec, remote, flags, progress);
        if (!ur.ok)
        {
            Audit(ctx, tool, "error", ur.errorCode);
            return Ok(ErrorResult(ur.errorCode.empty() ? "ftpError" : ur.errorCode,
                                  ur.message.empty() ? "upload failed" : ur.message));
        }
        if (isMove)
        {
            // Remove the local source (srcSpec was write-confined above for a move).
            // The move authorizes the removal, so set the delete guard here (the
            // disk backend enforces allowDelete) rather than requiring it on fs_move.
            if (ctx.fileOps == nullptr)
                return Ok(ErrorResult("unavailable", "file operations backend is not available"));
            OpFlags delFlags = flags;
            delFlags.allowDelete = true;
            OpResult del = ctx.fileOps->Delete(srcSpec, delFlags, progress);
            if (!del.ok)
            {
                Audit(ctx, tool, "error", del.errorCode);
                return Ok(ErrorResult(del.errorCode.empty() ? "ioError" : del.errorCode,
                                      "uploaded to the target but could not remove the local source"));
            }
            JsonValue moved = JsonValue::Object();
            moved.Set("moved", JsonValue::Bool(true));
            Audit(ctx, tool, "ok", source + " -> " + target);
            return Ok(SuccessResult("moved", moved));
        }
        uint64_t sent = 0;
        if (ctx.fileOps != nullptr)
        {
            StatResult st = ctx.fileOps->Stat(srcSpec);
            if (st.ok && st.exists)
                sent = st.size;
        }
        JsonValue ftpStructured = JsonValue::Object();
        ftpStructured.Set("bytesCopied", JsonValue::Int(static_cast<long long>(sent)));
        ftpStructured.Set("verified", JsonValue::Bool(false));
        Audit(ctx, tool, "ok", source + " -> " + target, static_cast<long long>(sent));
        return Ok(SuccessResult("copied", ftpStructured));
    }
    if (srcSpec.kind == PathKind::Ftp && dstSpec.kind == PathKind::Ftp)
    {
        // ftp -> ftp (same or different bookmark): the ABI has no server-side (FXP)
        // transfer, so stage through a bounded host temp file -- download the source
        // to scratch, upload the scratch copy to the target, then remove it (T3.3,
        // mcp-spec.md C.4.3). The scratch path is internal and never confined to the
        // disk allowlist; it is removed on every exit (success or failure).
        if (ctx.tempDir.empty())
            return Ok(ErrorResult("unavailable", "ftp-to-ftp transfer staging is not available"));
        BookmarkHandle srcHandle = 0, dstHandle = 0;
        std::string srcRemote, dstRemote, code, message;
        if (!ResolveFtpEndpoint(ctx, source, srcHandle, srcRemote, code, message))
        {
            Audit(ctx, tool, "error", source);
            return Ok(ErrorResult(code, message));
        }
        if (!ResolveFtpEndpoint(ctx, target, dstHandle, dstRemote, code, message))
        {
            Audit(ctx, tool, "error", target);
            return Ok(ErrorResult(code, message));
        }
        PathSpec stage = MakeStagingSpec(ctx.tempDir, dstRemote);
        // Manage the scratch file with std-lib filesystem, NOT fileOps: the fileOps
        // backend confines every path to the allowlist, and this internal scratch is
        // deliberately outside it. The engine owns the staging file's whole life.
        const std::filesystem::path scratchPath = Utf8Path(stage.raw);

        // Download the source to the fresh scratch file (always overwrite: the name
        // is unique, so this only clears any stale same-name leftover).
        OpFlags stageFlags = flags;
        stageFlags.overwrite = true;
        OpResult dr = ctx.ftpOps->Download(srcHandle, srcRemote, stage, stageFlags, progress);
        if (!dr.ok)
        {
            std::error_code rmEc;
            std::filesystem::remove(scratchPath, rmEc); // best-effort scratch cleanup
            Audit(ctx, tool, "error", dr.errorCode);
            return Ok(ErrorResult(dr.errorCode.empty() ? "ftpError" : dr.errorCode,
                                  dr.message.empty() ? "download failed" : dr.message));
        }
        // Upload the scratch copy to the target, honouring the caller's overwrite.
        OpResult ur = ctx.ftpOps->Upload(dstHandle, stage, dstRemote, flags, progress);
        // Capture the staged byte count before removing the scratch file, so a copy
        // can report bytesCopied the same way the download branch does.
        std::error_code szEc;
        const std::uintmax_t stagedSz = std::filesystem::file_size(scratchPath, szEc);
        const uint64_t staged = szEc ? 0u : static_cast<uint64_t>(stagedSz);
        std::error_code rmEc;
        std::filesystem::remove(scratchPath, rmEc); // bounded staging: always clean up
        if (!ur.ok)
        {
            Audit(ctx, tool, "error", ur.errorCode);
            return Ok(ErrorResult(ur.errorCode.empty() ? "ftpError" : ur.errorCode,
                                  ur.message.empty() ? "upload failed" : ur.message));
        }
        if (isMove)
        {
            // The move authorizes removing the remote source (copy + delete); a
            // delete failure after a good upload is reported honestly, as the data
            // already lives at the destination.
            OpFlags delFlags = flags;
            delFlags.allowDelete = true;
            OpResult del = ctx.ftpOps->Delete(srcHandle, srcRemote, delFlags, progress);
            if (!del.ok)
            {
                Audit(ctx, tool, "error", del.errorCode);
                return Ok(ErrorResult(del.errorCode.empty() ? "ftpError" : del.errorCode,
                                      "copied to the target but could not remove the remote source"));
            }
            JsonValue moved = JsonValue::Object();
            moved.Set("moved", JsonValue::Bool(true));
            Audit(ctx, tool, "ok", source + " -> " + target);
            return Ok(SuccessResult("moved", moved));
        }
        JsonValue ftpStructured = JsonValue::Object();
        ftpStructured.Set("bytesCopied", JsonValue::Int(static_cast<long long>(staged)));
        ftpStructured.Set("verified", JsonValue::Bool(false));
        Audit(ctx, tool, "ok", source + " -> " + target, static_cast<long long>(staged));
        return Ok(SuccessResult("copied", ftpStructured));
    }
    if (ctx.fileOps == nullptr)
        return Ok(ErrorResult("unavailable", "file operations backend is not available"));

    OpResult r = isMove ? ctx.fileOps->Move(srcSpec, dstSpec, flags, progress)
                        : ctx.fileOps->Copy(srcSpec, dstSpec, flags, progress);
    if (!r.ok)
    {
        Audit(ctx, tool, "error", r.errorCode);
        return Ok(ErrorResult(r.errorCode.empty() ? "ioError" : r.errorCode,
                              r.message.empty() ? "operation failed" : r.message));
    }
    JsonValue structured = JsonValue::Object();
    if (isMove)
    {
        structured.Set("moved", JsonValue::Bool(r.flag));
    }
    else
    {
        structured.Set("bytesCopied", JsonValue::Int(static_cast<long long>(r.bytes)));
        structured.Set("verified", JsonValue::Bool(r.flag));
    }
    Audit(ctx, tool, "ok", source + " -> " + target, static_cast<long long>(r.bytes));
    return Ok(SuccessResult(isMove ? "moved" : "copied", structured));
}

} // namespace

JsonValue BuildToolsListResult()
{
    // Emit the authoritative catalogue so tools/list and the argument validator
    // can never advertise and enforce different schemas (T1.3).
    JsonValue tools = JsonValue::Array();
    for (const ToolDef& def : ToolCatalogue())
        tools.Push(ToolEntry(def.name, def.description, def.schema));

    JsonValue result = JsonValue::Object();
    result.Set("tools", tools);
    return result;
}

ToolCallOutcome DispatchToolCall(const std::string& name, const JsonValue& arguments,
                                 McpEngineContext& ctx, IMcpProgress& progress)
{
    // The catalogue is the registry (T1.3): an unknown tool is a transport-level
    // -32601, and a known tool's arguments are validated against its advertised
    // schema before any handler runs, so schema-invalid input is a uniform -32602
    // (C.3.5) decided here rather than inside each handler.
    const ToolDef* def = FindTool(name);
    if (def == nullptr)
        return ProtocolError(kJsonRpcMethodNotFound, "unknown tool: " + name);

    std::string validationError;
    if (!ValidateArguments(def->schema, arguments, validationError))
        return ProtocolError(kJsonRpcInvalidParams, validationError);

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
    if (name == "fs_copy" || name == "fs_move")
        return DoFsCopyOrMove(name, arguments, ctx, progress);
    if (name == "fs_delete")
        return DoFsDelete(arguments, ctx, progress);

    // A tool in the catalogue but missing a handler branch is an internal wiring
    // error, not a client error, and must not masquerade as an unknown tool.
    return ProtocolError(kJsonRpcInternalError, "tool has no handler: " + name);
}

} // namespace mcp
