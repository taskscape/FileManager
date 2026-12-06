// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Implementation of the minimal JSON value model and JSON-RPC 2.0 framing
// declared in jsonrpc.h (mcp-spec.md C.3.1). Engine invariant (T0.2): standard
// library only, and no dependence on `char` signedness — the scanner reads
// every byte through `unsigned char` so the plug-in build (/J, char unsigned)
// and the console test (no /J, char signed) parse byte-for-byte identically.
//
//****************************************************************************

#include "jsonrpc.h"

#include <cstdio>

namespace mcp
{

namespace
{

// Classifies why a parse stopped so the caller can map it to the right JSON-RPC
// code (mcp-spec.md C.3.5): a grammar or encoding problem is a parse error
// (-32700); a breach of the JsonLimits budget is an oversized/invalid request
// (-32600).
enum class ParseFail
{
    None,
    Syntax,
    Limit,
};

// Reads one byte as its unsigned value. Centralizing this is the single place
// that guarantees the parser never observes a negative `char` under /J-less
// builds (engine invariant, mcp-spec.md T0.2).
inline unsigned char ByteAt(const std::string& s, size_t i)
{
    return static_cast<unsigned char>(s[i]);
}

class Parser
{
public:
    Parser(const std::string& text, const JsonLimits& limits, std::string& error)
        : text_(text), limits_(limits), error_(error) {}

    bool Parse(JsonValue& out)
    {
        SkipWs();
        if (!ParseValue(out, 0))
            return false;
        SkipWs();
        if (pos_ != text_.size())
        {
            Fail(ParseFail::Syntax, "trailing characters after JSON document");
            return false;
        }
        return true;
    }

    ParseFail Failure() const { return fail_; }

private:
    // Records the first failure; later cascade errors are less informative.
    void Fail(ParseFail kind, const char* message)
    {
        if (fail_ == ParseFail::None)
        {
            fail_ = kind;
            error_ = message;
        }
    }

    // Caps the total number of values so a flat-but-huge document cannot exhaust
    // memory even when every individual container stays within its own bound.
    bool CountValue()
    {
        if (++valueCount_ > limits_.MaxValues)
        {
            Fail(ParseFail::Limit, "JSON document exceeds the maximum value count");
            return false;
        }
        return true;
    }
    void SkipWs()
    {
        while (pos_ < text_.size())
        {
            unsigned char c = ByteAt(text_, pos_);
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
                ++pos_;
            else
                break;
        }
    }

    bool ParseValue(JsonValue& out, int depth)
    {
        if (depth > limits_.MaxDepth)
        {
            Fail(ParseFail::Limit, "maximum JSON nesting depth exceeded");
            return false;
        }
        if (!CountValue())
            return false;
        if (pos_ >= text_.size())
        {
            Fail(ParseFail::Syntax, "unexpected end of JSON input");
            return false;
        }
        unsigned char c = ByteAt(text_, pos_);
        switch (c)
        {
        case '{':
            return ParseObject(out, depth);
        case '[':
            return ParseArray(out, depth);
        case '"':
        {
            std::string s;
            if (!ParseString(s))
                return false;
            out = JsonValue::Str(s);
            return true;
        }
        case 't':
        case 'f':
            return ParseBool(out);
        case 'n':
            return ParseNull(out);
        default:
            if (c == '-' || (c >= '0' && c <= '9'))
                return ParseNumber(out);
            Fail(ParseFail::Syntax, "unexpected character in JSON value");
            return false;
        }
    }

    bool ParseObject(JsonValue& out, int depth)
    {
        out = JsonValue::Object();
        ++pos_; // consume '{'
        SkipWs();
        if (pos_ < text_.size() && ByteAt(text_, pos_) == '}')
        {
            ++pos_;
            return true;
        }
        size_t members = 0;
        for (;;)
        {
            SkipWs();
            if (pos_ >= text_.size() || ByteAt(text_, pos_) != '"')
            {
                Fail(ParseFail::Syntax, "expected string key in JSON object");
                return false;
            }
            std::string key;
            if (!ParseString(key))
                return false;
            if (++members > limits_.MaxMembers)
            {
                Fail(ParseFail::Limit, "object exceeds the maximum member count");
                return false;
            }
            SkipWs();
            if (pos_ >= text_.size() || ByteAt(text_, pos_) != ':')
            {
                Fail(ParseFail::Syntax, "expected ':' in JSON object");
                return false;
            }
            ++pos_; // consume ':'
            SkipWs();
            JsonValue value;
            if (!ParseValue(value, depth + 1))
                return false;
            out.Set(key, value);
            SkipWs();
            if (pos_ >= text_.size())
            {
                Fail(ParseFail::Syntax, "unterminated JSON object");
                return false;
            }
            unsigned char sep = ByteAt(text_, pos_);
            if (sep == ',')
            {
                ++pos_;
                continue;
            }
            if (sep == '}')
            {
                ++pos_;
                return true;
            }
            Fail(ParseFail::Syntax, "expected ',' or '}' in JSON object");
            return false;
        }
    }

    bool ParseArray(JsonValue& out, int depth)
    {
        out = JsonValue::Array();
        ++pos_; // consume '['
        SkipWs();
        if (pos_ < text_.size() && ByteAt(text_, pos_) == ']')
        {
            ++pos_;
            return true;
        }
        size_t items = 0;
        for (;;)
        {
            SkipWs();
            JsonValue value;
            if (!ParseValue(value, depth + 1))
                return false;
            if (++items > limits_.MaxItems)
            {
                Fail(ParseFail::Limit, "array exceeds the maximum element count");
                return false;
            }
            out.Push(value);
            SkipWs();
            if (pos_ >= text_.size())
            {
                Fail(ParseFail::Syntax, "unterminated JSON array");
                return false;
            }
            unsigned char sep = ByteAt(text_, pos_);
            if (sep == ',')
            {
                ++pos_;
                continue;
            }
            if (sep == ']')
            {
                ++pos_;
                return true;
            }
            Fail(ParseFail::Syntax, "expected ',' or ']' in JSON array");
            return false;
        }
    }

    bool ParseString(std::string& out)
    {
        ++pos_; // consume opening quote
        out.clear();
        while (pos_ < text_.size())
        {
            unsigned char c = ByteAt(text_, pos_++);
            if (c == '"')
                return true;
            if (c == '\\')
            {
                if (pos_ >= text_.size())
                    break;
                unsigned char esc = ByteAt(text_, pos_++);
                switch (esc)
                {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                {
                    // Decode a \uXXXX escape to UTF-8. Surrogate pairs are handled
                    // so clients that escape non-BMP code points round trip; the
                    // decoded length is bounded against MaxString below (T1.1).
                    unsigned int cp = 0;
                    if (!ReadHex4(cp))
                        return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF)
                    {
                        if (pos_ + 1 < text_.size() && ByteAt(text_, pos_) == '\\' &&
                            ByteAt(text_, pos_ + 1) == 'u')
                        {
                            pos_ += 2;
                            unsigned int lo = 0;
                            if (!ReadHex4(lo))
                                return false;
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        }
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    Fail(ParseFail::Syntax, "invalid JSON string escape");
                    return false;
                }
            }
            else if (c < 0x20)
            {
                Fail(ParseFail::Syntax, "control character in JSON string");
                return false;
            }
            else
            {
                // Pass the raw byte through (UTF-8 continuation bytes included).
                out.push_back(static_cast<char>(c));
            }
            // Bound the decoded string so one huge value cannot over-allocate
            // (mcp-spec.md C.3.1); a closing quote returns above before this runs.
            if (out.size() > limits_.MaxString)
            {
                Fail(ParseFail::Limit, "string exceeds the maximum length");
                return false;
            }
        }
        Fail(ParseFail::Syntax, "unterminated JSON string");
        return false;
    }

    bool ReadHex4(unsigned int& out)
    {
        if (pos_ + 4 > text_.size())
        {
            Fail(ParseFail::Syntax, "truncated \\u escape");
            return false;
        }
        out = 0;
        for (int i = 0; i < 4; ++i)
        {
            unsigned char c = ByteAt(text_, pos_++);
            out <<= 4;
            if (c >= '0' && c <= '9')
                out |= static_cast<unsigned int>(c - '0');
            else if (c >= 'a' && c <= 'f')
                out |= static_cast<unsigned int>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                out |= static_cast<unsigned int>(c - 'A' + 10);
            else
            {
                Fail(ParseFail::Syntax, "invalid hex digit in \\u escape");
                return false;
            }
        }
        return true;
    }

    static void AppendUtf8(std::string& out, unsigned int cp)
    {
        if (cp <= 0x7F)
        {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp <= 0x7FF)
        {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else if (cp <= 0xFFFF)
        {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool ParseNumber(JsonValue& out)
    {
        size_t start = pos_;
        bool isDouble = false;
        if (pos_ < text_.size() && ByteAt(text_, pos_) == '-')
            ++pos_;
        while (pos_ < text_.size())
        {
            unsigned char c = ByteAt(text_, pos_);
            if (c >= '0' && c <= '9')
            {
                ++pos_;
            }
            else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-')
            {
                isDouble = true;
                ++pos_;
            }
            else
            {
                break;
            }
        }
        if (pos_ - start > limits_.MaxNumber)
        {
            Fail(ParseFail::Limit, "number lexeme exceeds the maximum length");
            return false;
        }
        std::string token = text_.substr(start, pos_ - start);
        if (token.empty() || token == "-")
        {
            Fail(ParseFail::Syntax, "malformed JSON number");
            return false;
        }
        if (isDouble)
        {
            out = JsonValue::Double(std::strtod(token.c_str(), nullptr));
        }
        else
        {
            // strtoll keeps ids and byte counts exact within 64 bits.
            out = JsonValue::Int(std::strtoll(token.c_str(), nullptr, 10));
        }
        return true;
    }

    bool ParseBool(JsonValue& out)
    {
        if (text_.compare(pos_, 4, "true") == 0)
        {
            pos_ += 4;
            out = JsonValue::Bool(true);
            return true;
        }
        if (text_.compare(pos_, 5, "false") == 0)
        {
            pos_ += 5;
            out = JsonValue::Bool(false);
            return true;
        }
        Fail(ParseFail::Syntax, "invalid JSON literal");
        return false;
    }

    bool ParseNull(JsonValue& out)
    {
        if (text_.compare(pos_, 4, "null") == 0)
        {
            pos_ += 4;
            out = JsonValue::Null();
            return true;
        }
        Fail(ParseFail::Syntax, "invalid JSON literal");
        return false;
    }

    const std::string& text_;
    const JsonLimits& limits_;
    std::string& error_;
    size_t pos_ = 0;
    size_t valueCount_ = 0;
    ParseFail fail_ = ParseFail::None;
};

} // namespace

JsonValue JsonValue::Bool(bool v)
{
    JsonValue j;
    j.type_ = JsonType::Bool;
    j.bool_ = v;
    return j;
}

JsonValue JsonValue::Int(long long v)
{
    JsonValue j;
    j.type_ = JsonType::Int;
    j.int_ = v;
    return j;
}

JsonValue JsonValue::Double(double v)
{
    JsonValue j;
    j.type_ = JsonType::Double;
    j.dbl_ = v;
    return j;
}

JsonValue JsonValue::Str(const std::string& v)
{
    JsonValue j;
    j.type_ = JsonType::String;
    j.str_ = v;
    return j;
}

JsonValue JsonValue::Array()
{
    JsonValue j;
    j.type_ = JsonType::Array;
    return j;
}

JsonValue JsonValue::Object()
{
    JsonValue j;
    j.type_ = JsonType::Object;
    return j;
}

bool JsonValue::AsBool(bool fallback) const
{
    return type_ == JsonType::Bool ? bool_ : fallback;
}

long long JsonValue::AsInt(long long fallback) const
{
    if (type_ == JsonType::Int)
        return int_;
    if (type_ == JsonType::Double)
        return static_cast<long long>(dbl_);
    return fallback;
}

double JsonValue::AsDouble(double fallback) const
{
    if (type_ == JsonType::Double)
        return dbl_;
    if (type_ == JsonType::Int)
        return static_cast<double>(int_);
    return fallback;
}

void JsonValue::Push(JsonValue v)
{
    type_ = JsonType::Array;
    arr_.push_back(std::move(v));
}

void JsonValue::Set(const std::string& key, JsonValue v)
{
    type_ = JsonType::Object;
    for (auto& kv : obj_)
    {
        if (kv.first == key)
        {
            kv.second = std::move(v);
            return;
        }
    }
    obj_.emplace_back(key, std::move(v));
}

const JsonValue* JsonValue::Find(const std::string& key) const
{
    for (const auto& kv : obj_)
    {
        if (kv.first == key)
            return &kv.second;
    }
    return nullptr;
}

namespace
{

void SerializeString(const std::string& s, std::string& out)
{
    out.push_back('"');
    for (size_t i = 0; i < s.size(); ++i)
    {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                out += buf;
            }
            else
            {
                // Emit the byte verbatim; UTF-8 sequences survive intact and no
                // byte is reinterpreted as a signed character (engine invariant).
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

void SerializeValue(const JsonValue& v, std::string& out)
{
    switch (v.Type())
    {
    case JsonType::Null:
        out += "null";
        break;
    case JsonType::Bool:
        out += v.AsBool() ? "true" : "false";
        break;
    case JsonType::Int:
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld", v.AsInt());
        out += buf;
        break;
    }
    case JsonType::Double:
    {
        // Serialize the stored real with enough precision to round-trip; AsInt
        // would truncate it. Doubles are rare on this surface (ids, sizes, and
        // ports are integers) but must still serialize correctly.
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.17g", v.AsDouble());
        out += buf;
        break;
    }
    case JsonType::String:
        SerializeString(v.AsString(), out);
        break;
    case JsonType::Array:
    {
        out.push_back('[');
        for (size_t i = 0; i < v.Size(); ++i)
        {
            if (i)
                out.push_back(',');
            SerializeValue(v.At(i), out);
        }
        out.push_back(']');
        break;
    }
    case JsonType::Object:
    {
        out.push_back('{');
        const auto& members = v.Members();
        for (size_t i = 0; i < members.size(); ++i)
        {
            if (i)
                out.push_back(',');
            SerializeString(members[i].first, out);
            out.push_back(':');
            SerializeValue(members[i].second, out);
        }
        out.push_back('}');
        break;
    }
    }
}

} // namespace

std::string JsonValue::Serialize() const
{
    std::string out;
    SerializeValue(*this, out);
    return out;
}

JsonLimits McpFrameJsonLimits()
{
    // Conservative bounds for a single loopback MCP request frame. MCP requests
    // are small (a method and a shallow arguments object); these caps leave ample
    // headroom for a long \\?\ path argument while still rejecting hostile input
    // before it can over-allocate. The HTTP listener also caps the raw body at
    // the transport layer in a later phase (defense in depth).
    JsonLimits limits;
    limits.MaxBytes = 1u << 20;   // 1 MiB whole frame
    limits.MaxDepth = 64;         // real frames are shallow
    limits.MaxString = 1u << 16;  // 64 KiB, comfortably above a long Windows path
    limits.MaxMembers = 256;      // members per object
    limits.MaxItems = 1u << 16;   // elements per array
    limits.MaxNumber = 40;        // a 64-bit int is <=20 digits; a double lexeme <=~25
    limits.MaxValues = 1u << 16;  // total values per document
    return limits;
}

bool JsonParse(const std::string& text, const JsonLimits& limits, JsonValue& out,
               int& rpcErrorCode, std::string& error)
{
    error.clear();
    rpcErrorCode = 0;
    if (text.size() > limits.MaxBytes)
    {
        // Reject an oversized frame before parsing so it is never walked into a
        // DOM (mcp-spec.md C.3.1); oversized maps to -32600.
        rpcErrorCode = kJsonRpcInvalidRequest;
        error = "request body exceeds the maximum size";
        return false;
    }
    Parser parser(text, limits, error);
    if (parser.Parse(out))
        return true;
    // A limit breach is an oversized/invalid request (-32600); anything else is
    // malformed or truncated JSON (-32700). (mcp-spec.md C.3.5)
    rpcErrorCode =
        parser.Failure() == ParseFail::Limit ? kJsonRpcInvalidRequest : kJsonRpcParseError;
    return false;
}

bool JsonParse(const std::string& text, JsonValue& out, std::string& error)
{
    int rpcErrorCode = 0;
    return JsonParse(text, McpFrameJsonLimits(), out, rpcErrorCode, error);
}

bool ParseJsonRpcRequest(const std::string& frame, JsonRpcRequest& out, int& errorCode,
                         std::string& errorMessage)
{
    JsonValue root;
    int parseCode = 0;
    std::string parseError;
    if (!JsonParse(frame, McpFrameJsonLimits(), root, parseCode, parseError))
    {
        // -32700 for malformed/truncated JSON, -32600 for an over-limit frame
        // (mcp-spec.md C.3.5); the bounded parser decides which.
        errorCode = parseCode;
        errorMessage = parseError;
        return false;
    }
    if (root.IsArray())
    {
        // JSON-RPC batches are rejected per current MCP guidance (C.3.1).
        errorCode = kJsonRpcInvalidRequest;
        errorMessage = "JSON-RPC batches are not supported";
        return false;
    }
    if (!root.IsObject())
    {
        errorCode = kJsonRpcInvalidRequest;
        errorMessage = "request must be a JSON object";
        return false;
    }
    const JsonValue* version = root.Find("jsonrpc");
    if (version == nullptr || !version->IsString() || version->AsString() != "2.0")
    {
        errorCode = kJsonRpcInvalidRequest;
        errorMessage = "missing or invalid \"jsonrpc\" version";
        return false;
    }
    const JsonValue* method = root.Find("method");
    if (method == nullptr || !method->IsString())
    {
        errorCode = kJsonRpcInvalidRequest;
        errorMessage = "missing or invalid \"method\"";
        return false;
    }
    out.method = method->AsString();
    const JsonValue* id = root.Find("id");
    if (id != nullptr && !id->IsNull())
    {
        out.hasId = true;
        out.id = *id;
    }
    else
    {
        out.hasId = false;
        out.id = JsonValue::Null();
    }
    const JsonValue* params = root.Find("params");
    out.params = params != nullptr ? *params : JsonValue::Null();
    return true;
}

std::string MakeResultFrame(const JsonValue& id, const JsonValue& result)
{
    JsonValue frame = JsonValue::Object();
    frame.Set("jsonrpc", JsonValue::Str("2.0"));
    frame.Set("id", id);
    frame.Set("result", result);
    return frame.Serialize();
}

std::string MakeErrorFrame(const JsonValue& id, int code, const std::string& message)
{
    JsonValue error = JsonValue::Object();
    error.Set("code", JsonValue::Int(code));
    error.Set("message", JsonValue::Str(message));
    JsonValue frame = JsonValue::Object();
    frame.Set("jsonrpc", JsonValue::Str("2.0"));
    frame.Set("id", id);
    frame.Set("error", error);
    return frame.Serialize();
}

std::string MakeNotificationFrame(const std::string& method, const JsonValue& params)
{
    // A notification carries no id, which is exactly what distinguishes a
    // server->client progress event from a response (T2.2, mcp-spec.md C.3.1).
    JsonValue frame = JsonValue::Object();
    frame.Set("jsonrpc", JsonValue::Str("2.0"));
    frame.Set("method", JsonValue::Str(method));
    frame.Set("params", params);
    return frame.Serialize();
}

} // namespace mcp
