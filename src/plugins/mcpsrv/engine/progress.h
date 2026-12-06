// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Progress reporting and cooperative cancellation for the protocol engine
// (mcp-spec.md T2.2, C.5.3). Two host-independent pieces:
//
//   CancellationRegistry — a thread-safe set of in-flight request ids that have
//     been asked to cancel. The dispatcher marks an id when a client sends
//     `notifications/cancelled`; an operation worker consults it through its
//     IMcpProgress. Because an operation runs on a worker thread while the
//     cancel notification arrives on the listener, the registry is guarded by a
//     mutex (standard library only, per the engine invariant).
//
//   EngineProgress — the concrete IMcpProgress the dispatcher hands to a long
//     operation. Report() forwards to the transport as a `notifications/progress`
//     frame, but only when the client supplied a progressToken in the request's
//     `_meta` (otherwise the client did not ask to be notified, so nothing is
//     sent). StopRequested() is true when the transport asks to stop (server
//     Stop / closed connection) OR this request's id has been cancelled, so a
//     server stop and a client cancel both abort cooperatively.
//
// Engine invariant (mcp-spec.md T0.2): standard library only (no precomp.h,
// spl_*.h, dbg.h, WinLib) and no dependence on `char` signedness.
//
//****************************************************************************

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>

#include "jsonrpc.h"
#include "mcp_engine.h"

namespace mcp
{

// Thread-safe set of request ids (carried as their serialized JSON key, so a
// string id and a numeric id compare exactly as the client sent them) that have
// been asked to cancel. RequestCancel is idempotent; IsCancelled is a lookup;
// Forget clears an id once its operation has finished so the set stays bounded.
class CancellationRegistry
{
public:
    void RequestCancel(const std::string& idKey);
    bool IsCancelled(const std::string& idKey) const;
    void Forget(const std::string& idKey);

private:
    mutable std::mutex mutex_;
    std::unordered_set<std::string> cancelled_;
};

// The dispatcher's IMcpProgress for one tool call. `transport` is where progress
// notifications go; `cancels` and `idKey` let StopRequested see a client cancel;
// `progressToken` is the client's opaque token (Null when none was supplied, in
// which case no notification is ever emitted). Progress is throttled to whole
// per-mille steps so a byte-granular backend cannot flood the SSE stream.
class EngineProgress : public IMcpProgress
{
public:
    EngineProgress(IMcpTransport& transport, const CancellationRegistry& cancels, std::string idKey,
                   JsonValue progressToken);

    void Report(uint64_t done, uint64_t total, const std::wstring& item) override;
    bool StopRequested() override;

private:
    IMcpTransport& transport_;
    const CancellationRegistry& cancels_;
    std::string idKey_;
    JsonValue progressToken_;
    bool hasToken_;
    // Throttle state: the last per-mille we emitted (-1 before the first), plus
    // the last `done` so an unknown total (0) can still rate-limit by bytes.
    long lastPermille_ = -1;
    uint64_t lastDone_ = 0;
    bool emittedOnce_ = false;
};

// UTF-16 -> UTF-8 for a progress `message`. The engine's strings are UTF-8 but
// IMcpProgress carries the item path as std::wstring (UTF-16 on Windows, the
// only platform this engine targets); this standard-library encoder handles the
// BMP and surrogate pairs so a long path survives the seam without Win32.
std::string Utf8FromWide(const std::wstring& w);

} // namespace mcp
