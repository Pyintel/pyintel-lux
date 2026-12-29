#pragma once

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <vector>

namespace lux_test {

struct TestCase {
    const char* name;
    void (*fn)();
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

inline int& current_failures() {
    static int failures = 0;
    return failures;
}

inline int& total_assertions() {
    static int assertions = 0;
    return assertions;
}

struct Registrar {
    Registrar(const char* name, void (*fn)()) {
        registry().push_back({name, fn});
    }
};

inline int run_all() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : registry()) {
        int before = current_failures();
        tc.fn();
        if (current_failures() == before) {
            std::printf("[PASS] %s\n", tc.name);
            ++passed;
        } else {
            std::printf("[FAIL] %s\n", tc.name);
            ++failed;
        }
    }
    std::printf("\n========================================\n");
    std::printf("Tests: %d passed, %d failed, %d total (%d assertions)\n",
                passed, failed, passed + failed, total_assertions());
    std::printf("========================================\n");
    return (failed == 0) ? 0 : 1;
}

} // namespace lux_test

#define LUX_TEST_CONCAT_IMPL(a, b) a##b
#define LUX_TEST_CONCAT(a, b) LUX_TEST_CONCAT_IMPL(a, b)

#define TEST_CASE(name) \
    static void LUX_TEST_CONCAT(lux_test_fn_, __LINE__)(); \
    static ::lux_test::Registrar LUX_TEST_CONCAT(lux_test_reg_, __LINE__)( \
        name, &LUX_TEST_CONCAT(lux_test_fn_, __LINE__)); \
    static void LUX_TEST_CONCAT(lux_test_fn_, __LINE__)()

#define ASSERT_TRUE(cond) \
    do { \
        ++::lux_test::total_assertions(); \
        if (!(cond)) { \
            ++::lux_test::current_failures(); \
            std::printf("  Assertion failed at %s:%d: ASSERT_TRUE(%s)\n", __FILE__, __LINE__, #cond); \
            return; \
        } \
    } while (0)

#define ASSERT_FALSE(cond) \
    do { \
        ++::lux_test::total_assertions(); \
        if ((cond)) { \
            ++::lux_test::current_failures(); \
            std::printf("  Assertion failed at %s:%d: ASSERT_FALSE(%s)\n", __FILE__, __LINE__, #cond); \
            return; \
        } \
    } while (0)

#define ASSERT_EQ(actual, expected) \
    do { \
        ++::lux_test::total_assertions(); \
        auto _a = (actual); \
        auto _e = (expected); \
        if (!(_a == _e)) { \
            ++::lux_test::current_failures(); \
            std::printf("  Assertion failed at %s:%d: ASSERT_EQ(%s, %s) -> got %lld, expected %lld\n", \
                        __FILE__, __LINE__, #actual, #expected, \
                        static_cast<long long>(_a), static_cast<long long>(_e)); \
            return; \
        } \
    } while (0)

#define ASSERT_NE(actual, expected) \
    do { \
        ++::lux_test::total_assertions(); \
        auto _a = (actual); \
        auto _e = (expected); \
        if (!(_a != _e)) { \
            ++::lux_test::current_failures(); \
            std::printf("  Assertion failed at %s:%d: ASSERT_NE(%s, %s) -> both %lld\n", \
                        __FILE__, __LINE__, #actual, #expected, static_cast<long long>(_a)); \
            return; \
        } \
    } while (0)

#define ASSERT_MEM_EQ(actual, expected, len) \
    do { \
        ++::lux_test::total_assertions(); \
        if (std::memcmp((actual), (expected), (len)) != 0) { \
            ++::lux_test::current_failures(); \
            std::printf("  Assertion failed at %s:%d: ASSERT_MEM_EQ(%s, %s, %zu)\n", \
                        __FILE__, __LINE__, #actual, #expected, static_cast<size_t>(len)); \
            return; \
        } \
    } while (0)
