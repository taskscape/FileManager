// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

// Runner for the host-independent MCP engine tests (mcp-spec.md T7.1). Unlike
// tests/HandoffEngineTests, this engine touches neither COM nor the filesystem --
// every case runs against the in-memory doubles in Doubles.h -- so the runner
// needs no apartment and no fixture root: it just walks the self-registered
// registry, optionally filtered to one group (argv[1]), and returns nonzero if
// any check failed or no test ran. A plain narrow main() matches the engine's
// UTF-8/std::string world (no wide entry point, no Win32).

#include "TestFramework.h"

#include <stdio.h>
#include <string.h>
#include <string>

namespace tests
{

std::vector<TestCase>& Registry()
{
    static std::vector<TestCase> registry;
    return registry;
}

int& FailureCount()
{
    static int failures = 0;
    return failures;
}

const char*& CurrentTest()
{
    static const char* current = "";
    return current;
}

bool Check(bool condition, const char* expression, const char* file, int line)
{
    if (!condition)
    {
        fprintf(stderr, "McpEngineTests: FAILED %s: %s (%s:%d)\n", CurrentTest(), expression, file, line);
        FailureCount()++;
    }
    return condition;
}

} // namespace tests

int main(int argc, char** argv)
{
    // Optional single-group filter (e.g. "Framing"), mirroring the handoff runner
    // so scripts/runtests.ps1 can narrow a run the same way for both suites.
    const char* filter = (argc > 1) ? argv[1] : nullptr;

    int run = 0;
    for (const tests::TestCase& test : tests::Registry())
    {
        if (filter != nullptr && strcmp(filter, test.Group) != 0)
            continue;
        std::string name = std::string(test.Group) + "." + test.Name;
        tests::CurrentTest() = name.c_str();
        int before = tests::FailureCount();
        test.Run();
        run++;
        printf("%s %s\n", tests::FailureCount() == before ? "PASS" : "FAIL", name.c_str());
        fflush(stdout);
    }

    printf("McpEngineTests: %d tests, %d failures\n", run, tests::FailureCount());
    return (tests::FailureCount() == 0 && run > 0) ? 0 : 1;
}
