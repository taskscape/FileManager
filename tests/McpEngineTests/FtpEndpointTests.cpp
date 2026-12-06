// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// ftp:/ftps: endpoint routing and the ftps-downgrade guard (mcp-spec.md C.3.4,
// D-05, C3). The canned FTP backend (Doubles.h) exposes an FTPS bookmark
// (ftp.example.com, protocol 1) and a plaintext one (staging.example.com,
// protocol 0). The security contract under test: an ftps:// URL that matches only
// a plaintext bookmark is REFUSED ("tlsRequired") rather than silently downgraded
// to send the stored credential in the clear; a plain ftp:// URL is unaffected;
// an FTPS bookmark satisfies ftps://; and the guard does not mask the ordinary
// no-such-bookmark path. A "ftpError" result means the resolver admitted the URL
// and reached the stubbed (not-ok) List backend -- i.e. the guard did NOT fire.

#include "TestFramework.h"
#include "Doubles.h"

#include "mcp_session.h"

#include <string>

using namespace tests;

namespace
{

// Drives one tools/call body on an initialized session and returns the stable
// tool-result code ("" for a non-error result).
std::string FtpCode(mcp::McpSession& session, const std::string& params, int id)
{
    TransportDouble t;
    std::string frame = std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(id) +
                        R"(,"method":"tools/call","params":)" + params + "}";
    session.Dispatch(frame, t);
    return ToolResultCode(t.frames.back());
}

} // namespace

ME_TEST(FtpEndpoint, ftps_refuses_a_plaintext_bookmark_instead_of_downgrading)
{
    EngineHarness h;
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    int id = 600;
    // The fix: ftps:// matching only a plaintext bookmark is refused, never downgraded.
    ME_CHECK(FtpCode(s, R"({"name":"fs_list","arguments":{"path":"ftps://staging.example.com/pub"}})", id++) ==
             "tlsRequired");
    // An FTPS bookmark satisfies ftps:// -> the resolver admits it and reaches the
    // stubbed (not-ok) List backend, so the guard did not fire.
    ME_CHECK(FtpCode(s, R"({"name":"fs_list","arguments":{"path":"ftps://ftp.example.com/pub"}})", id++) ==
             "ftpError");
    // A plain ftp:// URL is unaffected: it still routes to the plaintext bookmark.
    ME_CHECK(FtpCode(s, R"({"name":"fs_list","arguments":{"path":"ftp://staging.example.com/pub"}})", id++) ==
             "ftpError");
    // The guard does not swallow the ordinary no-such-bookmark path.
    ME_CHECK(FtpCode(s, R"({"name":"fs_list","arguments":{"path":"ftps://nosuch.example.com/pub"}})", id++) ==
             "interactiveRequired");
}
