#pragma once

// Minimal standalone shim for upstream `../../tests/test_openmetrics_format.cpp`
// so all upstream OpenMetrics format unit tests compile and run without Qt or
// legacy logos-module-builder test headers.

#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace logos_test_detail {

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) {
        registry().push_back({name, std::move(fn)});
    }
};

inline int run_all() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : registry()) {
        try {
            tc.fn();
            ++passed;
            std::cout << "[PASS] " << tc.name << "\n";
        } catch (const std::exception& e) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}

}  // namespace logos_test_detail

#define LOGOS_TEST(name)                                                           \
    static void logos_test_fn_##name();                                            \
    static ::logos_test_detail::Registrar logos_test_reg_##name(#name, logos_test_fn_##name); \
    static void logos_test_fn_##name()

#define LOGOS_ASSERT_TRUE(cond)                                                    \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::ostringstream _oss;                                               \
            _oss << __FILE__ << ":" << __LINE__ << ": assertion failed: " #cond;   \
            throw std::runtime_error(_oss.str());                                  \
        }                                                                          \
    } while (0)

#define LOGOS_ASSERT_EQ(a, b)                                                      \
    do {                                                                           \
        const auto& _va = (a);                                                     \
        const auto& _vb = (b);                                                     \
        if (!(_va == _vb)) {                                                       \
            std::ostringstream _oss;                                               \
            _oss << __FILE__ << ":" << __LINE__ << ": expected equality (" #a " == " #b ")"; \
            throw std::runtime_error(_oss.str());                                  \
        }                                                                          \
    } while (0)

#define LOGOS_ASSERT_CONTAINS(hay, needle)                                         \
    do {                                                                           \
        const std::string _h(hay);                                                 \
        const std::string _n(needle);                                              \
        if (_h.find(_n) == std::string::npos) {                                    \
            std::ostringstream _oss;                                               \
            _oss << __FILE__ << ":" << __LINE__ << ": expected substring [" << _n  \
                 << "] in:\n" << _h;                                              \
            throw std::runtime_error(_oss.str());                                  \
        }                                                                          \
    } while (0)
