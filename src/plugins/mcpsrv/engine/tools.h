// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// MCP tool registry and dispatch for the protocol engine (mcp-spec.md C.3.3).
// `BuildToolsListResult` returns the catalogue with JSON Schemas for a
// `tools/list` reply; `DispatchToolCall` resolves the tool, validates its
// arguments against that same catalogue schema, and (when valid) runs it against
// the host seams, returning an MCP tool result.
//
// T1.3 scope: the catalogue is the single authoritative registry — tools/list
// and the tools/call argument validator read the same schemas — and every
// tools/call is schema-validated before dispatch (unknown tool -> -32601,
// schema-invalid arguments -> -32602, C.3.5). Only the non-progress tools are
// wired to the seams (fs_list, fs_stat, fs_mkdir, ftp_list_bookmarks, ftp_open,
// ftp_list); the progress-bearing transfer and delete tools are still validated
// but return a tool-level `notImplemented` result. TODO(T2.1): wire
// fs_copy/fs_move/fs_delete to IFileOps with progress. TODO(T3.2): wire the
// ftp transfer/delete tools to IFtpOps.
//
// Engine invariant (mcp-spec.md T0.2): standard library only, and no dependence
// on `char` signedness.
//
//****************************************************************************

#pragma once

#include <string>

#include "jsonrpc.h"
#include "mcp_engine.h"

namespace mcp
{

// Builds the `result` object for a `tools/list` reply: {"tools":[...]}.
JsonValue BuildToolsListResult();

// The outcome of a `tools/call`. Either a protocol-level JSON-RPC error (unknown
// tool, schema-invalid arguments) that the session turns into an error frame,
// or an MCP tool result object (which itself may carry isError:true for a
// tool-level failure — C.3.5 distinguishes the two).
struct ToolCallOutcome
{
    bool protocolError = false;
    int errorCode = 0;
    std::string errorMessage;
    JsonValue result; // valid when !protocolError
};

// Dispatches one `tools/call`. `name` is the tool, `arguments` its argument
// object (Null when omitted), `ctx` supplies the operation backends and audit.
ToolCallOutcome DispatchToolCall(const std::string& name, const JsonValue& arguments,
                                 McpEngineContext& ctx);

} // namespace mcp
