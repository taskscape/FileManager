// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Host-independent JSON value model and JSON-RPC 2.0 framing for the MCP
// protocol engine (mcp-spec.md C.3.1): a bounded recursive-descent parser, a
// deterministic insertion-ordered serializer, and helpers that build JSON-RPC
// result and error frames and classify an inbound request (single object,
// batch, or garbage) into a stable JSON-RPC error code.
//
// T1.1: parsing is bounded by an explicit JsonLimits budget (body size, nesting
// depth, string length, members/items per container, number-lexeme length, and
// total value count) so malformed, truncated, deeply nested, or oversized input
// is rejected before it can over-recurse or over-allocate (mcp-spec.md C.3.1,
// C.6.5). Over-limit input maps to -32600 and malformed JSON to -32700 (C.3.5).
// We apply the bounded-reader discipline of the repository's handoff engine
// reader (handoff/engine/json.h: JsonLimits/JsonError) directly here instead of
// linking it: that reader is UTF-16/std::wstring-based while this engine's value
// model is UTF-8/std::string, and the engine conformance test
// (tools/test-mcp-engine.ps1) compiles only this plug-in's own engine
// translation units. Keeping the bounded reader in-engine preserves both
// invariants. The concrete limit values live in jsonrpc.cpp (McpFrameJsonLimits).
//
// Engine invariant (mcp-spec.md T0.2): standard library only (no precomp.h,
// spl_*.h, dbg.h, WinLib) and no dependence on `char` signedness — every byte
// the scanner inspects is read through `unsigned char` so /J (char unsigned in
// the plug-in build) and the un-/J console test behave identically.
//
//****************************************************************************

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace mcp
{

// JSON numbers are split into integer and real so round-tripping an id or a
// size does not introduce a decimal point the client did not send.
enum class JsonType
{
    Null,
    Bool,
    Int,
    Double,
    String,
    Array,
    Object,
};

// A small JSON DOM. Objects preserve insertion order so serialized frames are
// deterministic, which keeps the engine's conformance tests exact.
class JsonValue
{
public:
    JsonValue() : type_(JsonType::Null) {}

    static JsonValue Null() { return JsonValue(); }
    static JsonValue Bool(bool v);
    static JsonValue Int(long long v);
    static JsonValue Double(double v);
    static JsonValue Str(const std::string& v);
    static JsonValue Array();
    static JsonValue Object();

    JsonType Type() const { return type_; }
    bool IsNull() const { return type_ == JsonType::Null; }
    bool IsObject() const { return type_ == JsonType::Object; }
    bool IsArray() const { return type_ == JsonType::Array; }
    bool IsString() const { return type_ == JsonType::String; }
    bool IsNumber() const { return type_ == JsonType::Int || type_ == JsonType::Double; }
    bool IsBool() const { return type_ == JsonType::Bool; }

    bool AsBool(bool fallback = false) const;
    long long AsInt(long long fallback = 0) const;
    double AsDouble(double fallback = 0.0) const;
    const std::string& AsString() const { return str_; }

    // Array access.
    void Push(JsonValue v);
    size_t Size() const { return arr_.size(); }
    const JsonValue& At(size_t i) const { return arr_[i]; }

    // Object access. Set appends or replaces; Find returns nullptr when absent.
    void Set(const std::string& key, JsonValue v);
    const JsonValue* Find(const std::string& key) const;
    bool Has(const std::string& key) const { return Find(key) != nullptr; }
    const std::vector<std::pair<std::string, JsonValue>>& Members() const { return obj_; }

    // Serializes to compact JSON. The serializer escapes control bytes and the
    // JSON metacharacters; non-ASCII bytes are emitted verbatim (UTF-8 passes
    // through), which is why no byte is interpreted as a signed character.
    std::string Serialize() const;

private:
    JsonType type_;
    bool bool_ = false;
    long long int_ = 0;
    double dbl_ = 0.0;
    std::string str_;
    std::vector<JsonValue> arr_;
    std::vector<std::pair<std::string, JsonValue>> obj_;
};

// Resource budget for one inbound frame. Every size/depth/count is capped so a
// hostile or buggy client cannot make the parser over-recurse or over-allocate
// (mcp-spec.md C.3.1, C.6.5). Modeled on the handoff engine reader's JsonLimits
// (handoff/engine/json.h); sizes here count UTF-8 bytes rather than UTF-16 units
// because this engine's string model is UTF-8.
struct JsonLimits
{
    size_t MaxBytes;   // whole frame, rejected before parsing begins
    int MaxDepth;      // array/object nesting
    size_t MaxString;  // decoded string value, UTF-8 bytes
    size_t MaxMembers; // members per object
    size_t MaxItems;   // elements per array
    size_t MaxNumber;  // number lexeme length
    size_t MaxValues;  // total JSON values per document (bounds memory independently of nesting)
};

// The limits applied to an inbound MCP request frame on the loopback transport.
JsonLimits McpFrameJsonLimits();

// Parses one JSON document under `limits`. Returns false on malformed input or a
// limit breach; `error` carries a human-readable reason and `rpcErrorCode` the
// stable JSON-RPC code to surface — kJsonRpcParseError (-32700) for malformed or
// truncated JSON, kJsonRpcInvalidRequest (-32600) for a limit breach (C.3.5). On
// success `rpcErrorCode` is 0. The depth bound is checked before each descent,
// so hostile nesting cannot exhaust the stack.
bool JsonParse(const std::string& text, const JsonLimits& limits, JsonValue& out,
               int& rpcErrorCode, std::string& error);

// Convenience overload that parses under McpFrameJsonLimits() and discards the
// JSON-RPC code (used to decode frames the engine itself produced).
bool JsonParse(const std::string& text, JsonValue& out, std::string& error);

// Stable JSON-RPC / MCP error codes (mcp-spec.md C.3.5).
constexpr int kJsonRpcParseError = -32700;
constexpr int kJsonRpcInvalidRequest = -32600;
constexpr int kJsonRpcMethodNotFound = -32601;
constexpr int kJsonRpcInvalidParams = -32602;
constexpr int kJsonRpcInternalError = -32603;
constexpr int kMcpAuthError = -32001;      // missing/invalid token (C.3.5)
constexpr int kMcpNotInitialized = -32002; // request before a successful initialize (C.3.2 lifecycle)

// A decoded inbound JSON-RPC request. A request with no `id` is a notification
// and MUST NOT be answered (JSON-RPC 2.0, MCP `initialized`).
struct JsonRpcRequest
{
    JsonValue id;        // Null when `hasId` is false
    bool hasId = false;  // true for a call, false for a notification
    std::string method;
    JsonValue params;    // Null when omitted
};

// Classifies an inbound frame. On success fills `out` and returns true. On
// failure returns false and sets `errorCode` to the stable JSON-RPC code:
//   kJsonRpcParseError    — not valid JSON
//   kJsonRpcInvalidRequest — a JSON-RPC batch (array, rejected per MCP) or a
//                            non-object / malformed envelope.
bool ParseJsonRpcRequest(const std::string& frame, JsonRpcRequest& out, int& errorCode,
                         std::string& errorMessage);

// Builds a serialized `{"jsonrpc":"2.0","id":...,"result":...}` frame.
std::string MakeResultFrame(const JsonValue& id, const JsonValue& result);

// Builds a serialized `{"jsonrpc":"2.0","id":...,"error":{code,message}}` frame.
// `id` may be Null when the offending request had no usable id.
std::string MakeErrorFrame(const JsonValue& id, int code, const std::string& message);

// Builds a serialized server->client NOTIFICATION frame
// `{"jsonrpc":"2.0","method":...,"params":...}` — no `id`, so the client never
// replies (JSON-RPC 2.0). The engine emits these for `notifications/progress`
// over the SSE stream during a long operation (mcp-spec.md C.3.1, T2.2).
std::string MakeNotificationFrame(const std::string& method, const JsonValue& params);

} // namespace mcp
