/**
 * @file rbipc_test.h
 * @brief librbipc test helper layer built directly on top of the ThrowTheSwitch
 *        Unity v2.6.1 C unit testing framework (tests/vendor/unity).
 *
 * @details librbipc itself (librbipc.so / librbipc.a) remains strictly
 *          zero-dependency; Unity is a dev/test-only vendored dependency linked
 *          solely into test binaries. This header provides librbipc-specific
 *          assertion helpers (such as TEST_ASSERT_RC with rbipc_strerror()
 *          decoding), unique SHM naming, and portable sleep utilities on top of
 *          official Unity.
 */

#ifndef RBIPC_TEST_H
#define RBIPC_TEST_H

#include "rbipc.h"
#include "rbipc_cstd.h"
#include "unity.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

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

/**
 * @brief Portable C99 substring search returning non-zero when @p needle
 *        occurs within @p haystack.
 *
 * @details glibc >= 2.44 expands `strstr(3)` into a C23 `_Generic`
 *          const-detection macro whenever `_GNU_SOURCE` is defined — even
 *          under `-std=c99` — which Clang rejects as `-Wc11-extensions` at
 *          the user-code expansion site under `-Werror`. Test code therefore
 *          must not depend on the platform `strstr` implementation; this
 *          helper performs a plain `strncmp` scan that is valid ISO C99.
 *
 * @param haystack NUL-terminated string to search (may be nullptr).
 * @param needle NUL-terminated substring to locate (may be nullptr).
 * @return Non-zero when @p needle occurs in @p haystack; zero otherwise. An
 *         empty @p needle always matches; nullptr arguments never match.
 */
static inline int rbipc_test_contains(const char *haystack,
                                      const char *needle) {
    size_t needle_len;
    if (haystack == nullptr || needle == nullptr) {
        return 0;
    }
    needle_len = strlen(needle);
    if (needle_len == 0) {
        return 1;
    }
    for (; *haystack != '\0'; haystack++) {
        if (strncmp(haystack, needle, needle_len) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * @brief Assert that an librbipc return code matches @p expected_rc, printing
 *        both numeric codes and human-readable rbipc_strerror() diagnostics
 *        through Unity on failure.
 */
#define TEST_ASSERT_RC(expected_rc, actual_expr)                               \
    do {                                                                       \
        int rbipc_exp_ = (int)(expected_rc);                                   \
        int rbipc_act_ = (int)(actual_expr);                                   \
        if (rbipc_exp_ != rbipc_act_) {                                        \
            char rbipc_msg_[256];                                              \
            (void)snprintf(rbipc_msg_, sizeof(rbipc_msg_),                     \
                           "%s: expected %d (%s), got %d (%s)", #actual_expr,  \
                           rbipc_exp_, rbipc_strerror(rbipc_exp_), rbipc_act_, \
                           rbipc_strerror(rbipc_act_));                        \
            TEST_FAIL_MESSAGE(rbipc_msg_);                                     \
        }                                                                      \
    } while (0)

#define RBIPC_TEST_BEGIN(name)                                                 \
    do {                                                                       \
        (void)(name);                                                          \
        UNITY_BEGIN();                                                         \
    } while (0)

#define RBIPC_TEST_END() return UNITY_END()

#endif /* RBIPC_TEST_H */
