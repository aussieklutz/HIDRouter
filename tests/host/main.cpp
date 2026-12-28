#include <cstdio>

#include "check.hpp"

int main() {
    int failed_tests = 0;
    for (const auto& test : check::registry()) {
        const int before = check::failures();
        test.body();
        const bool ok = check::failures() == before;
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", test.name);
        if (!ok) {
            ++failed_tests;
        }
    }
    std::printf("\n%zu tests, %d failed\n", check::registry().size(), failed_tests);
    return failed_tests == 0 ? 0 : 1;
}
