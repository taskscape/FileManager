// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

//****************************************************************************
//
// Copyright (c) 2026 Taskscape Ltd
//
// This is a part of the File Manager SDK library.
//
// Progress reporting and cooperative cancellation (mcp-spec.md T2.2), declared
// in progress.h. Engine invariant (T0.2): standard library only, and no
// dependence on `char` signedness.
//
//****************************************************************************

#include "progress.h"

namespace mcp
{

void CancellationRegistry::RequestCancel(const std::string& idKey)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_.insert(idKey);
}

bool CancellationRegistry::IsCancelled(const std::string& idKey) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_.find(idKey) != cancelled_.end();
}

void CancellationRegistry::Forget(const std::string& idKey)
{
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_.erase(idKey);
}

std::string Utf8FromWide(const std::wstring& w)
{
    std::string out;
    out.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i)
    {
        // Read through an unsigned type so the engine never interprets a code
        // unit as a signed value (the /J invariant); wchar_t is 16-bit here.
        uint32_t cp = static_cast<uint32_t>(static_cast<uint16_t>(w[i]));
        if (cp >= 0xD800 && cp <= 0xDBFF && (i + 1) < w.size())
        {
            const uint32_t lo = static_cast<uint32_t>(static_cast<uint16_t>(w[i + 1]));
            if (lo >= 0xDC00 && lo <= 0xDFFF)
            {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        if (cp < 0x80)
        {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp < 0x800)
        {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else if (cp < 0x10000)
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
    return out;
}

EngineProgress::EngineProgress(IMcpTransport& transport, const CancellationRegistry& cancels,
                               std::string idKey, JsonValue progressToken)
    : transport_(transport), cancels_(cancels), idKey_(std::move(idKey)),
      progressToken_(std::move(progressToken)), hasToken_(!progressToken_.IsNull())
{
}

void EngineProgress::Report(uint64_t done, uint64_t total, const std::wstring& item)
{
    // No progressToken means the client did not ask to be notified (MCP: progress
    // notifications are opt-in via _meta.progressToken), so emit nothing — but
    // StopRequested still works, so cancellation is unaffected.
    if (!hasToken_)
        return;

    // Throttle to whole per-mille steps so a byte-granular backend (CopyFileExW
    // fires every chunk) cannot flood the SSE stream; when the total is unknown
    // (0) rate-limit by a coarse byte delta instead. The first report and each
    // advancing step are emitted; a repeat at the same per-mille is dropped.
    const long permille = (total > 0) ? static_cast<long>((done * 1000ull) / total) : -1;
    bool emit = false;
    if (!emittedOnce_)
        emit = true;
    else if (total > 0)
        emit = (permille != lastPermille_);
    else
        emit = (done >= lastDone_ + (4ull * 1024 * 1024));
    if (!emit)
        return;

    JsonValue params = JsonValue::Object();
    params.Set("progressToken", progressToken_);
    params.Set("progress", JsonValue::Int(static_cast<long long>(done)));
    if (total > 0)
        params.Set("total", JsonValue::Int(static_cast<long long>(total)));
    if (!item.empty())
        params.Set("message", JsonValue::Str(Utf8FromWide(item)));
    transport_.Send(MakeNotificationFrame("notifications/progress", params));

    lastPermille_ = permille;
    lastDone_ = done;
    emittedOnce_ = true;
}

bool EngineProgress::StopRequested()
{
    // A server Stop / closed connection (transport) and a client cancel
    // (registry) both abort the operation cooperatively (mcp-spec.md T2.2).
    return transport_.StopRequested() || cancels_.IsCancelled(idKey_);
}

} // namespace mcp
