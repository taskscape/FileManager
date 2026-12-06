// SPDX-FileCopyrightText: 2026 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Minimal self-registering test harness for the host-independent MCP engine
// (mcp-spec.md T7.1). The engine is pure protocol/logic over abstract host
// seams, so -- unlike the Handoff engine host -- these tests need no COM
// apartment and no filesystem fixtures: every case runs against in-memory
// doubles (Doubles.h). The harness mirrors tests/HandoffEngineTests so the two
// native suites read and build the same way.

#include <stdio.h>
#include <string>
#include <vector>

namespace tests
{

struct TestCase
{
    const char* Group;
    const char* Name;
    void (*Run)();
};

std::vector<TestCase>& Registry();
int& FailureCount();
const char*& CurrentTest();

struct Registrar
{
    Registrar(const char* group, const char* name, void (*run)()) { Registry().push_back(TestCase{group, name, run}); }
};

bool Check(bool condition, const char* expression, const char* file, int line);

} // namespace tests

// Each test is a free function auto-registered into the shared registry; the
// group lets the runner filter one category (e.g. "Protocol") from the command line.
#define ME_TEST(group, name)                                                                  \
    static void Test_##group##_##name();                                                      \
    static tests::Registrar Register_##group##_##name(#group, #name, Test_##group##_##name);  \
    static void Test_##group##_##name()

#define ME_CHECK(condition) tests::Check((condition), #condition, __FILE__, __LINE__)
