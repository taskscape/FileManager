// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// Audit secret redaction (mcp-spec.md C.6.4, D-05, T4.3). RedactSecretsForAudit
// is the single choke point every audit detail passes through, so a stored FTP
// password embedded in a URL can never reach the log. These cases prove URL
// userinfo ("user:password@") is stripped from EVERY span while the non-secret
// host/port/path survive, and that a non-URL detail is passed through untouched.
// It is the structural complement to token-prefix-only logging: the privacy
// invariant holds by construction, not by the caller remembering to redact.

#include "TestFramework.h"

#include "path_kind.h"

using namespace tests;

ME_TEST(Redaction, strips_url_userinfo_but_keeps_host_port_and_path)
{
    ME_CHECK(mcp::RedactSecretsForAudit("ftp://user:s3cret@host:21/pub/f.txt") ==
             "ftp://<redacted>@host:21/pub/f.txt");
}

ME_TEST(Redaction, redacts_every_url_in_a_detail_line)
{
    ME_CHECK(mcp::RedactSecretsForAudit("ftp://user:pass@a/x https://u:p@b/y") ==
             "ftp://<redacted>@a/x https://<redacted>@b/y");
}

ME_TEST(Redaction, leaves_a_url_without_userinfo_verbatim)
{
    ME_CHECK(mcp::RedactSecretsForAudit("ftp://host/pub/f.txt") == "ftp://host/pub/f.txt");
}

ME_TEST(Redaction, passes_a_nonurl_detail_through_untouched)
{
    ME_CHECK(mcp::RedactSecretsForAudit("handle=ftp3 bytes=4096 path=C:\\work\\a.txt") ==
             "handle=ftp3 bytes=4096 path=C:\\work\\a.txt");
}

ME_TEST(Redaction, redacts_an_empty_detail_to_empty)
{
    ME_CHECK(mcp::RedactSecretsForAudit("").empty());
}
