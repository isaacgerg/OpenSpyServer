// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// A very small test harness: TEST(name) { ... } with CHECK(...), run by main() in this header. No dependencies.
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace check {
struct Case { const char* name; std::function<void()> run; };
inline std::vector<Case>& cases() { static std::vector<Case> c; return c; }
inline int& failures() { static int f = 0; return f; }
struct Add { Add(const char* n, std::function<void()> f) { cases().push_back({n, std::move(f)}); } };
}

#define TEST(name) static void name(); static check::Add add_##name(#name, name); static void name()
#define CHECK(cond) do { if (!(cond)) { std::printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); check::failures()++; } } while (0)
#define CHECK_MSG(cond, ...) do { if (!(cond)) { std::printf("    FAILED %s:%d: %s: ", __FILE__, __LINE__, #cond); std::printf(__VA_ARGS__); std::printf("\n"); check::failures()++; } } while (0)

int main(int argc, char** argv)
{
    int ran = 0, failedCases = 0;
    for (auto& c : check::cases()) {
        if (argc > 1 && !std::strstr(c.name, argv[1])) continue;
        const int before = check::failures();
        c.run();
        ran++;
        const bool ok = check::failures() == before;
        if (!ok) failedCases++;
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", c.name);
    }
    std::printf("%d tests, %d failed\n", ran, failedCases);
    return failedCases ? 1 : 0;
}
