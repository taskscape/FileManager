// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Minimal, host-independent JSON value model and JSON-RPC 2.0 framing for the
// MCP protocol engine (mcp-spec.md C.3.1). T0.2 ships only the surface the
// acceptance exchange exercises: a bounded recursive-descent parser (depth and
// nesting limited so malformed input cannot over-recurse), a deterministic
// insertion-ordered serializer, and helpers that build JSON-RPC result and
// error frames and classify an inbound request (single object, batch, or
// garbage) into a stable JSON-RPC error code.
//
// TODO(T1.1): replace this parser with the repository's bounded JSON reader and
// the full framing/limits (max body size, max string length, partial-frame
// handling) and the exhaustive error-code mapping; T0.2 intentionally keeps the
// smallest correct core.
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

// Parses one JSON document. Returns false and sets `error` on malformed input
// or when nesting exceeds the fixed depth bound; never recurses without that
// bound, so hostile input cannot exhaust the stack.
bool JsonParse(const std::string& text, JsonValue& out, std::string& error);

// Stable JSON-RPC / MCP error codes (mcp-spec.md C.3.5).
constexpr int kJsonRpcParseError = -32700;
constexpr int kJsonRpcInvalidRequest = -32600;
constexpr int kJsonRpcMethodNotFound = -32601;
constexpr int kJsonRpcInvalidParams = -32602;
constexpr int kJsonRpcInternalError = -32603;
constexpr int kMcpAuthError = -32001; // missing/invalid token (C.3.5)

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

} // namespace mcp
