// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// Path classification, normalization, confinement, and destructive guards
// (mcp-spec.md C.3.4, C.6.3, D-07, T1.4). Two layers are covered: the pure
// primitives (NormalizeDiskPath's canonical \\?\ form and stable rejection
// reasons; IsDiskPathAllowed's case-insensitive, component-boundary predicate
// honouring ReadBeyondRoots), and the end-to-end enforcement through an
// initialized session with a two-root allowlist -- within/outside each root, a
// '..' escape, device/stream/8.3/illegal forms, and the fs_delete/overwrite
// guards -- proving confinement and the guards run BEFORE any operation, not as
// documentation. The resolved-junction case is the predicate T2.1 re-applies to a
// reparse target once the live filesystem has resolved it.

#include "TestFramework.h"
#include "Doubles.h"

#include "mcp_session.h"
#include "path_kind.h"

#include <string>

using namespace tests;

namespace
{

// Normalizes a disk path for an allowlist assertion, or "" if it would be
// rejected (the rejection cases are asserted directly against NormalizeDiskPath).
std::string NormalizedOrEmpty(const std::string& raw)
{
    std::string out;
    std::string reason;
    if (!mcp::NormalizeDiskPath(raw, out, reason))
        out.clear();
    return out;
}

// Drives one tools/call body on an initialized session and returns the stable
// tool-result code ("" for a non-error result).
std::string ConfineCode(mcp::McpSession& session, const std::string& params, int id)
{
    TransportDouble t;
    std::string frame = std::string(R"({"jsonrpc":"2.0","id":)") + std::to_string(id) +
                        R"(,"method":"tools/call","params":)" + params + "}";
    session.Dispatch(frame, t);
    return ToolResultCode(t.frames.back());
}

} // namespace

ME_TEST(Path, normalizes_disk_paths_to_the_canonical_long_path_form)
{
    struct Ok
    {
        std::string raw;
        std::string expect;
    };
    const Ok okCases[] = {
        {"C:\\work", "\\\\?\\C:\\work"},
        {"c:\\work\\sub", "\\\\?\\C:\\work\\sub"},     // drive letter upper-cased
        {"C:/work/sub", "\\\\?\\C:\\work\\sub"},       // forward slashes folded
        {"C:\\work\\.\\sub", "\\\\?\\C:\\work\\sub"},  // '.' dropped
        {"C:\\work\\a\\..\\b", "\\\\?\\C:\\work\\b"},  // '..' resolved within root
        {"C:\\", "\\\\?\\C:\\"},                       // bare drive root keeps separator
        {"\\\\server\\share\\dir", "\\\\?\\UNC\\server\\share\\dir"},
        {"\\\\server\\share", "\\\\?\\UNC\\server\\share"},
    };
    for (const Ok& c : okCases)
    {
        std::string out;
        std::string reason;
        bool ok = mcp::NormalizeDiskPath(c.raw, out, reason);
        ME_CHECK(ok && out == c.expect && reason.empty());
    }
}

ME_TEST(Path, rejects_unconfinable_forms_with_stable_reasons)
{
    struct Bad
    {
        std::string raw;
        const char* reason;
    };
    const Bad badCases[] = {
        {"\\\\?\\C:\\work", "devicePath"},
        {"C:\\work\\file.txt:secret", "streamPath"},
        {"C:relative", "relativePath"},
        {"work\\sub", "relativePath"},
        {"\\\\server", "incompleteUnc"},
        {"C:\\..\\windows", "escapesRoot"},
        {"C:\\work\\PROGRA~1", "shortName8dot3"},
        {"C:\\work\\a*b", "invalidChar"},
    };
    for (const Bad& c : badCases)
    {
        std::string out;
        std::string reason;
        bool ok = mcp::NormalizeDiskPath(c.raw, out, reason);
        ME_CHECK(!ok && reason == c.reason);
    }
}

ME_TEST(Path, allowlist_predicate_is_component_bounded_and_honours_read_beyond_roots)
{
    mcp::RootAllowlist roots = mcp::ParseRootAllowlist("C:\\work\n\\\\server\\share", false);
    ME_CHECK(roots.roots.size() == 2);

    ME_CHECK(mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\work\\sub"), roots, mcp::PathAccess::Write));
    ME_CHECK(mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\work"), roots, mcp::PathAccess::Write));
    // A sibling sharing a name prefix is outside the root (component boundary).
    ME_CHECK(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\work-other\\x"), roots, mcp::PathAccess::Write));
    ME_CHECK(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\other"), roots, mcp::PathAccess::Write));
    ME_CHECK(mcp::IsDiskPathAllowed(NormalizedOrEmpty("\\\\server\\share\\pub"), roots, mcp::PathAccess::Write));
    ME_CHECK(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("\\\\server\\other\\pub"), roots, mcp::PathAccess::Write));
    ME_CHECK(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\other"), roots, mcp::PathAccess::Read));

    mcp::RootAllowlist readBeyond = mcp::ParseRootAllowlist("C:\\work", true);
    ME_CHECK(mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\elsewhere"), readBeyond, mcp::PathAccess::Read));
    // A write stays confined even with ReadBeyondRoots on.
    ME_CHECK(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\elsewhere"), readBeyond, mcp::PathAccess::Write));
}

ME_TEST(Path, a_resolved_reparse_target_outside_the_root_is_refused)
{
    // The lexical path "C:\\work\\link\\x" would pass, but the RESOLVED target the
    // operation layer (T2.1) computes, "C:\\other\\x", must be refused for both
    // read and write -- this predicate is exactly the re-check that catches it.
    mcp::RootAllowlist roots = mcp::ParseRootAllowlist("C:\\work\n\\\\server\\share", false);
    ME_CHECK(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\other\\x"), roots, mcp::PathAccess::Read));
    ME_CHECK(!mcp::IsDiskPathAllowed(NormalizedOrEmpty("C:\\other\\x"), roots, mcp::PathAccess::Write));
}

ME_TEST(Path, dispatcher_enforces_confinement_end_to_end)
{
    EngineHarness h("C:\\work\n\\\\server\\share");
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    int id = 400;
    // Disk reads: within a root reaches the backend; outside is refused.
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\work\\reports"}})", id++) == "");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\secrets"}})", id++) == "accessDenied");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"\\\\server\\share\\pub"}})", id++) == "");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"\\\\server\\other\\pub"}})", id++) ==
             "accessDenied");
    // '..' cannot tunnel out of a root, but one that stays inside is fine.
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\work\\..\\windows"}})", id++) ==
             "accessDenied");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\work\\a\\..\\b"}})", id++) == "");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\..\\windows"}})", id++) == "escapesRoot");
    // Un-confinable forms surface their normalization reason (or classification's).
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"\\\\?\\C:\\work"}})", id++) == "invalidPath");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\work\\f.txt:ads"}})", id++) ==
             "streamPath");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\work\\PROGRA~1"}})", id++) ==
             "shortName8dot3");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_list","arguments":{"path":"C:\\work\\a*b"}})", id++) == "invalidChar");
}

ME_TEST(Path, dispatcher_enforces_write_confinement_and_destructive_guards)
{
    EngineHarness h("C:\\work\n\\\\server\\share");
    mcp::McpSession s(h.context);
    CompleteHandshake(s);

    int id = 500;
    // fs_mkdir is a write: confined to the allowlist.
    ME_CHECK(ConfineCode(s, R"({"name":"fs_mkdir","arguments":{"path":"C:\\work\\new"}})", id++) == "");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_mkdir","arguments":{"path":"C:\\elsewhere\\new"}})", id++) ==
             "accessDenied");
    // fs_delete guard (D-07), then write confinement.
    ME_CHECK(ConfineCode(s, R"({"name":"fs_delete","arguments":{"path":"C:\\work\\x","allowDelete":false}})",
                         id++) == "allowDeleteRequired");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_delete","arguments":{"path":"C:\\work\\x","allowDelete":true}})",
                         id++) == "");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_delete","arguments":{"path":"C:\\elsewhere\\x","allowDelete":true}})",
                         id++) == "accessDenied");
    // fs_copy / fs_move: both endpoints confined (copy source is a read, move source
    // a write, both targets writes). A confinement-passing call reaches the backend.
    ME_CHECK(ConfineCode(s, R"({"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"}})",
                         id++) == "");
    ME_CHECK(
        ConfineCode(s, R"({"name":"fs_copy","arguments":{"source":"C:\\work\\a","target":"C:\\elsewhere\\b"}})",
                    id++) == "accessDenied");
    ME_CHECK(
        ConfineCode(s, R"({"name":"fs_copy","arguments":{"source":"C:\\elsewhere\\a","target":"C:\\work\\b"}})",
                    id++) == "accessDenied");
    ME_CHECK(ConfineCode(s, R"({"name":"fs_move","arguments":{"source":"C:\\work\\a","target":"C:\\work\\b"}})",
                         id++) == "");
    ME_CHECK(
        ConfineCode(s, R"({"name":"fs_move","arguments":{"source":"C:\\work\\a","target":"C:\\elsewhere\\b"}})",
                    id++) == "accessDenied");
}
