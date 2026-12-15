/**
 * @file rbipc_test.h
 * @brief Lightweight, zero-dependency, Unity-compatible C99-C2y test framework
 *        for librbipc unit, integration, and end-to-end test suites.
 *
 * @details Provides structured test case isolation (via setjmp/longjmp so
 *          teardown hooks always execute and /dev/shm objects never leak on
 *          assertion failure), rich expected-vs-actual diagnostics (including
 *          human-readable @ref rbipc_strerror() decoding via TEST_ASSERT_RC),
 *          and reusable SHM/timing helpers. Strictly adheres to layered ISO
 *          C99-C2y with zero external dependencies.
 *
 * @author Seintian
 * @date 2026
 * @copyright Apache License 2.0
 */

#ifndef RBIPC_TEST_H
#define RBIPC_TEST_H

#include "rbipc.h"
#include "rbipc_cstd.h"

#include <inttypes.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char *suite_name;
    const char *current_test;
    uint32_t total;
    uint32_t passed;
    uint32_t failed;
    int test_failed;
    jmp_buf abort_frame;
} rbipc_test_runner_t;

static rbipc_test_runner_t g_rbipc_test_runner = RBIPC_ZERO_INIT;

static inline void rbipc_test_fail_now(const char *file, int line,
                                       const char *detail) {
    fprintf(stderr, "  [FAIL] %s (%s:%d): %s\n",
            g_rbipc_test_runner.current_test ? g_rbipc_test_runner.current_test
                                             : "<unnamed>",
            file, line, detail);
    g_rbipc_test_runner.test_failed = 1;
    longjmp(g_rbipc_test_runner.abort_frame, 1);
}

static inline void rbipc_test_fail_rc(const char *file, int line,
                                      const char *expr, int expected,
                                      int actual) {
    fprintf(stderr, "  [FAIL] %s (%s:%d): %s: expected %d (%s), got %d (%s)\n",
            g_rbipc_test_runner.current_test ? g_rbipc_test_runner.current_test
                                             : "<unnamed>",
            file, line, expr, expected, rbipc_strerror(expected), actual,
            rbipc_strerror(actual));
    g_rbipc_test_runner.test_failed = 1;
    longjmp(g_rbipc_test_runner.abort_frame, 1);
}

static inline void rbipc_test_fail_i64(const char *file, int line,
                                       const char *expr, int64_t expected,
                                       int64_t actual) {
    fprintf(stderr,
            "  [FAIL] %s (%s:%d): %s: expected %" PRId64 ", got %" PRId64 "\n",
            g_rbipc_test_runner.current_test ? g_rbipc_test_runner.current_test
                                             : "<unnamed>",
            file, line, expr, expected, actual);
    g_rbipc_test_runner.test_failed = 1;
    longjmp(g_rbipc_test_runner.abort_frame, 1);
}

static inline void rbipc_test_fail_u64(const char *file, int line,
                                       const char *expr, uint64_t expected,
                                       uint64_t actual) {
    fprintf(stderr,
            "  [FAIL] %s (%s:%d): %s: expected %" PRIu64 ", got %" PRIu64 "\n",
            g_rbipc_test_runner.current_test ? g_rbipc_test_runner.current_test
                                             : "<unnamed>",
            file, line, expr, expected, actual);
    g_rbipc_test_runner.test_failed = 1;
    longjmp(g_rbipc_test_runner.abort_frame, 1);
}

static inline void rbipc_test_fail_str(const char *file, int line,
                                       const char *expr, const char *expected,
                                       const char *actual) {
    fprintf(stderr, "  [FAIL] %s (%s:%d): %s: expected \"%s\", got \"%s\"\n",
            g_rbipc_test_runner.current_test ? g_rbipc_test_runner.current_test
                                             : "<unnamed>",
            file, line, expr, expected ? expected : "(null)",
            actual ? actual : "(null)");
    g_rbipc_test_runner.test_failed = 1;
    longjmp(g_rbipc_test_runner.abort_frame, 1);
}

static inline void rbipc_test_run_one(const char *name, void (*setup_fn)(void),
                                      void (*test_fn)(void),
                                      void (*teardown_fn)(void)) {
    g_rbipc_test_runner.current_test = name;
    g_rbipc_test_runner.test_failed = 0;
    g_rbipc_test_runner.total++;

    if (setup_fn) {
        setup_fn();
    }
    if (setjmp(g_rbipc_test_runner.abort_frame) == 0) {
        test_fn();
    }
    if (teardown_fn) {
        teardown_fn();
    }

    if (g_rbipc_test_runner.test_failed) {
        g_rbipc_test_runner.failed++;
    } else {
        g_rbipc_test_runner.passed++;
    }
    g_rbipc_test_runner.current_test = nullptr;
}

static inline void rbipc_test_unique_name(char *buf, size_t cap,
                                          const char *tag) {
    static uint32_t seq = 0;
    seq++;
    (void)snprintf(buf, cap, "/rbipc_t_%s_%ld_%u", tag ? tag : "ring",
                   (long)getpid(), (unsigned)seq);
}

static inline void rbipc_test_sleep_us(uint64_t us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000ULL);
    ts.tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
    (void)nanosleep(&ts, nullptr);
}

#define RBIPC_TEST_BEGIN(name)                                                 \
    do {                                                                       \
        memset(&g_rbipc_test_runner, 0, sizeof(g_rbipc_test_runner));          \
        g_rbipc_test_runner.suite_name = (name);                               \
        printf("[%s] Running test suite...\n", (name));                        \
    } while (0)

#define RBIPC_TEST_END()                                                       \
    do {                                                                       \
        printf("[%s] %u/%u tests passed (%u failed).\n",                       \
               g_rbipc_test_runner.suite_name ? g_rbipc_test_runner.suite_name \
                                              : "suite",                       \
               (unsigned)g_rbipc_test_runner.passed,                           \
               (unsigned)g_rbipc_test_runner.total,                            \
               (unsigned)g_rbipc_test_runner.failed);                          \
        return (g_rbipc_test_runner.failed == 0U) ? 0 : 1;                     \
    } while (0)

#define RUN_TEST(fn) rbipc_test_run_one(#fn, nullptr, (fn), nullptr)

#define RUN_TEST_FIXTURE(setup_fn, fn, teardown_fn)                            \
    rbipc_test_run_one(#fn, (setup_fn), (fn), (teardown_fn))

#define TEST_FAIL_MESSAGE(msg) rbipc_test_fail_now(__FILE__, __LINE__, (msg))

#define TEST_ASSERT(cond)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            rbipc_test_fail_now(__FILE__, __LINE__, "expected true: " #cond);  \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_TRUE(cond) TEST_ASSERT(cond)

#define TEST_ASSERT_FALSE(cond)                                                \
    do {                                                                       \
        if (cond) {                                                            \
            rbipc_test_fail_now(__FILE__, __LINE__, "expected false: " #cond); \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_NULL(ptr)                                                  \
    do {                                                                       \
        if ((ptr) != nullptr) {                                                \
            rbipc_test_fail_now(__FILE__, __LINE__, "expected NULL: " #ptr);   \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_NOT_NULL(ptr)                                              \
    do {                                                                       \
        if ((ptr) == nullptr) {                                                \
            rbipc_test_fail_now(__FILE__, __LINE__,                            \
                                "expected non-NULL: " #ptr);                   \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_RC(expected_rc, actual_expr)                               \
    do {                                                                       \
        int rbipc_exp_ = (int)(expected_rc);                                   \
        int rbipc_act_ = (int)(actual_expr);                                   \
        if (rbipc_exp_ != rbipc_act_) {                                        \
            rbipc_test_fail_rc(__FILE__, __LINE__, #actual_expr, rbipc_exp_,   \
                               rbipc_act_);                                    \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_EQUAL_INT(expected, actual)                                \
    do {                                                                       \
        int64_t rbipc_exp_ = (int64_t)(expected);                              \
        int64_t rbipc_act_ = (int64_t)(actual);                                \
        if (rbipc_exp_ != rbipc_act_) {                                        \
            rbipc_test_fail_i64(__FILE__, __LINE__, #actual, rbipc_exp_,       \
                                rbipc_act_);                                   \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_EQUAL_UINT32(expected, actual)                             \
    do {                                                                       \
        uint64_t rbipc_exp_ = (uint64_t)(uint32_t)(expected);                  \
        uint64_t rbipc_act_ = (uint64_t)(uint32_t)(actual);                    \
        if (rbipc_exp_ != rbipc_act_) {                                        \
            rbipc_test_fail_u64(__FILE__, __LINE__, #actual, rbipc_exp_,       \
                                rbipc_act_);                                   \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_EQUAL_UINT64(expected, actual)                             \
    do {                                                                       \
        uint64_t rbipc_exp_ = (uint64_t)(expected);                            \
        uint64_t rbipc_act_ = (uint64_t)(actual);                              \
        if (rbipc_exp_ != rbipc_act_) {                                        \
            rbipc_test_fail_u64(__FILE__, __LINE__, #actual, rbipc_exp_,       \
                                rbipc_act_);                                   \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_EQUAL_SIZE(expected, actual)                               \
    do {                                                                       \
        uint64_t rbipc_exp_ = (uint64_t)(size_t)(expected);                    \
        uint64_t rbipc_act_ = (uint64_t)(size_t)(actual);                      \
        if (rbipc_exp_ != rbipc_act_) {                                        \
            rbipc_test_fail_u64(__FILE__, __LINE__, #actual, rbipc_exp_,       \
                                rbipc_act_);                                   \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_EQUAL_STRING(expected, actual)                             \
    do {                                                                       \
        const char *rbipc_exp_ = (expected);                                   \
        const char *rbipc_act_ = (actual);                                     \
        if (!rbipc_exp_ || !rbipc_act_ ||                                      \
            strcmp(rbipc_exp_, rbipc_act_) != 0) {                             \
            rbipc_test_fail_str(__FILE__, __LINE__, #actual, rbipc_exp_,       \
                                rbipc_act_);                                   \
        }                                                                      \
    } while (0)

#define TEST_ASSERT_EQUAL_MEMORY(expected, actual, len)                        \
    do {                                                                       \
        const void *rbipc_exp_ = (expected);                                   \
        const void *rbipc_act_ = (actual);                                     \
        size_t rbipc_len_ = (size_t)(len);                                     \
        if (!rbipc_exp_ || !rbipc_act_ ||                                      \
            memcmp(rbipc_exp_, rbipc_act_, rbipc_len_) != 0) {                 \
            rbipc_test_fail_now(__FILE__, __LINE__,                            \
                                "memory mismatch: " #actual);                  \
        }                                                                      \
    } while (0)

#endif /* RBIPC_TEST_H */
