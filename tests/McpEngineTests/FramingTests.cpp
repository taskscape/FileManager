// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// JSON-RPC framing and bounded-parse coverage (mcp-spec.md C.3.1, C.3.5, T1.1).
// ParseJsonRpcRequest must accept a well-formed request/notification and reject
// everything else with the stable JSON-RPC code: malformed or truncated JSON ->
// -32700, a batch array / non-object envelope / over-limit frame -> -32600. The
// over-limit cases double as a liveness proof: the bounded parser must terminate
// without over-recursing or over-allocating, so a missing limit would hang or
// crash this binary rather than merely misclassify.

#include "TestFramework.h"

#include "jsonrpc.h"

#include <cstdio>
#include <string>

using namespace tests;

namespace
{

// Feeds one raw frame to ParseJsonRpcRequest and checks the accept/reject outcome
// and (on reject) the stable JSON-RPC code.
void ExpectFrame(const std::string& input, bool expectOk, int expectCode, const char* what)
{
    mcp::JsonRpcRequest request;
    int code = 0;
    std::string message;
    bool ok = mcp::ParseJsonRpcRequest(input, request, code, message);
    if (expectOk)
        Check(ok, what, __FILE__, __LINE__);
    else
        Check(!ok && code == expectCode, what, __FILE__, __LINE__);
}

} // namespace

ME_TEST(Framing, accepts_a_wellformed_request)
{
    ExpectFrame(R"({"jsonrpc":"2.0","id":1,"method":"ping"})", true, 0, "valid request accepted");
}

ME_TEST(Framing, accepts_a_notification_without_id)
{
    ExpectFrame(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", true, 0, "valid notification accepted");
}

ME_TEST(Framing, rejects_malformed_and_truncated_as_parse_error)
{
    ExpectFrame("", false, mcp::kJsonRpcParseError, "empty frame -> -32700");
    ExpectFrame("   \t\r\n ", false, mcp::kJsonRpcParseError, "whitespace only -> -32700");
    ExpectFrame(R"({"jsonrpc":"2.0","id":1,"method":"pi)", false, mcp::kJsonRpcParseError, "truncated string -> -32700");
    ExpectFrame(R"({"jsonrpc":"2.0",)", false, mcp::kJsonRpcParseError, "truncated after comma -> -32700");
    ExpectFrame(R"({"jsonrpc":"2.0","id":1,"method":"ping"} xyz)", false, mcp::kJsonRpcParseError,
                "trailing garbage -> -32700");
    // A raw control byte inside a string is not legal JSON and must be rejected.
    ExpectFrame(std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"a\tb\"}"), false, mcp::kJsonRpcParseError,
                "raw control char in string -> -32700");
}

ME_TEST(Framing, rejects_batch_and_bad_envelope_as_invalid_request)
{
    ExpectFrame(R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])", false, mcp::kJsonRpcInvalidRequest,
                "batch array rejected (MCP forbids batches) -> -32600");
    ExpectFrame("42", false, mcp::kJsonRpcInvalidRequest, "non-object scalar -> -32600");
    ExpectFrame(R"({"id":1,"method":"ping"})", false, mcp::kJsonRpcInvalidRequest, "missing jsonrpc -> -32600");
    ExpectFrame(R"({"jsonrpc":"1.0","id":1,"method":"ping"})", false, mcp::kJsonRpcInvalidRequest,
                "wrong jsonrpc version -> -32600");
    ExpectFrame(R"({"jsonrpc":"2.0","id":1})", false, mcp::kJsonRpcInvalidRequest, "missing method -> -32600");
}

ME_TEST(Framing, rejects_nesting_beyond_max_depth)
{
    std::string deep = R"({"jsonrpc":"2.0","id":1,"method":"x","params":)";
    deep += std::string(200, '[');
    deep += std::string(200, ']');
    deep += "}";
    ExpectFrame(deep, false, mcp::kJsonRpcInvalidRequest, "nesting beyond MaxDepth -> -32600 (no stack overflow)");
}

ME_TEST(Framing, rejects_frame_beyond_max_bytes)
{
    std::string big = R"({"jsonrpc":"2.0","id":1,"method":"x","params":{"p":")";
    big += std::string((1u << 20) + 64, 'a'); // whole frame exceeds MaxBytes
    big += "\"}}";
    ExpectFrame(big, false, mcp::kJsonRpcInvalidRequest, "frame beyond MaxBytes -> -32600 (no over-allocation)");
}

ME_TEST(Framing, rejects_string_beyond_max_string)
{
    std::string longStr = R"({"jsonrpc":"2.0","id":1,"method":"x","params":{"p":")";
    longStr += std::string((1u << 16) + 16, 'a'); // string over MaxString, frame under MaxBytes
    longStr += "\"}}";
    ExpectFrame(longStr, false, mcp::kJsonRpcInvalidRequest, "string beyond MaxString -> -32600");
}

ME_TEST(Framing, rejects_object_beyond_max_members)
{
    std::string manyMembers = R"({"jsonrpc":"2.0","id":1,"method":"x","params":{)";
    for (int i = 0; i < 300; ++i)
    {
        char member[32];
        std::snprintf(member, sizeof(member), "%s\"k%d\":0", i ? "," : "", i);
        manyMembers += member;
    }
    manyMembers += "}}";
    ExpectFrame(manyMembers, false, mcp::kJsonRpcInvalidRequest, "object beyond MaxMembers -> -32600");
}

ME_TEST(Framing, rejects_array_beyond_value_count)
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
    ExpectFrame(manyItems, false, mcp::kJsonRpcInvalidRequest, "array/value count beyond limit -> -32600");
}

ME_TEST(Framing, rejects_number_lexeme_beyond_max_number)
{
    std::string bigNum = R"({"jsonrpc":"2.0","id":1,"method":"x","params":)";
    bigNum += std::string(64, '9'); // lexeme exceeds MaxNumber
    bigNum += "}";
    ExpectFrame(bigNum, false, mcp::kJsonRpcInvalidRequest, "number lexeme beyond MaxNumber -> -32600");
}
