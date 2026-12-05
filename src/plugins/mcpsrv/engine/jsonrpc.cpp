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

// Fixed nesting bound. A real body is shallow; this cap exists only so that
// deliberately deep input is rejected before the recursive parser can exhaust
// the stack (mcp-spec.md C.6.5). TODO(T1.1): fold into the shared bounded reader.
constexpr int kMaxDepth = 64;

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
    Parser(const std::string& text, std::string& error) : text_(text), error_(error) {}

    bool Parse(JsonValue& out)
    {
        SkipWs();
        if (!ParseValue(out, 0))
            return false;
        SkipWs();
        if (pos_ != text_.size())
        {
            error_ = "trailing characters after JSON document";
            return false;
        }
        return true;
    }

private:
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
        if (depth > kMaxDepth)
        {
            error_ = "maximum JSON nesting depth exceeded";
            return false;
        }
        if (pos_ >= text_.size())
        {
            error_ = "unexpected end of JSON input";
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
            error_ = "unexpected character in JSON value";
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
        for (;;)
        {
            SkipWs();
            if (pos_ >= text_.size() || ByteAt(text_, pos_) != '"')
            {
                error_ = "expected string key in JSON object";
                return false;
            }
            std::string key;
            if (!ParseString(key))
                return false;
            SkipWs();
            if (pos_ >= text_.size() || ByteAt(text_, pos_) != ':')
            {
                error_ = "expected ':' in JSON object";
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
                error_ = "unterminated JSON object";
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
            error_ = "expected ',' or '}' in JSON object";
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
        for (;;)
        {
            SkipWs();
            JsonValue value;
            if (!ParseValue(value, depth + 1))
                return false;
            out.Push(value);
            SkipWs();
            if (pos_ >= text_.size())
            {
                error_ = "unterminated JSON array";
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
            error_ = "expected ',' or ']' in JSON array";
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
                    // Decode a \uXXXX escape to UTF-8. Surrogate pairs are
                    // handled so clients that escape non-BMP code points round
                    // trip. TODO(T1.1): share the full reader's string limits.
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
                    error_ = "invalid JSON string escape";
                    return false;
                }
            }
            else if (c < 0x20)
            {
                error_ = "control character in JSON string";
                return false;
            }
            else
            {
                // Pass the raw byte through (UTF-8 continuation bytes included).
                out.push_back(static_cast<char>(c));
            }
        }
        error_ = "unterminated JSON string";
        return false;
    }

    bool ReadHex4(unsigned int& out)
    {
        if (pos_ + 4 > text_.size())
        {
            error_ = "truncated \\u escape";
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
                error_ = "invalid hex digit in \\u escape";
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
        std::string token = text_.substr(start, pos_ - start);
        if (token.empty() || token == "-")
        {
            error_ = "malformed JSON number";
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
        error_ = "invalid JSON literal";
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
        error_ = "invalid JSON literal";
        return false;
    }

    const std::string& text_;
    std::string& error_;
    size_t pos_ = 0;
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

bool JsonParse(const std::string& text, JsonValue& out, std::string& error)
{
    error.clear();
    Parser parser(text, error);
    return parser.Parse(out);
}

bool ParseJsonRpcRequest(const std::string& frame, JsonRpcRequest& out, int& errorCode,
                         std::string& errorMessage)
{
    JsonValue root;
    std::string parseError;
    if (!JsonParse(frame, root, parseError))
    {
        errorCode = kJsonRpcParseError;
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

} // namespace mcp
