#pragma once

// Minimal test harness for the host-side unit tests of router_core.

#include <cstdio>
#include <functional>
#include <vector>

namespace check {

struct Test {
    const char* name;
    std::function<void()> body;
};

inline std::vector<Test>& registry() {
    static std::vector<Test> tests;
    return tests;
}

inline int& failures() {
    static int count = 0;
    return count;
}

struct Register {
    Register(const char* name, std::function<void()> body) { registry().push_back({name, std::move(body)}); }
};

}  // namespace check

#define CHECK_CAT2(a, b) a##b
#define CHECK_CAT(a, b) CHECK_CAT2(a, b)

#define TEST(name)                                                        \
    static void name();                                                   \
    static check::Register CHECK_CAT(register_, name)(#name, &name);      \
    static void name()

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("    %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
            ++check::failures();                                                     \
        }                                                                            \
    } while (0)

#define CHECK_EQ(a, b)                                                                              \
    do {                                                                                            \
        const auto check_a = (a);                                                                   \
        const auto check_b = (b);                                                                   \
        if (!(check_a == check_b)) {                                                                \
            std::printf("    %s:%d: CHECK_EQ(%s, %s) failed: %lld vs %lld\n", __FILE__, __LINE__, #a, #b, \
                        static_cast<long long>(check_a), static_cast<long long>(check_b));          \
            ++check::failures();                                                                    \
        }                                                                                           \
    } while (0)
