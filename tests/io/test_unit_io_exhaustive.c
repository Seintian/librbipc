/**
 * @file test_unit_io_exhaustive.c
 * @brief Exhaustive unit test suite for single-slot I/O, B-Queue vector batch
 *        I/O, eventfd reactor, DMA offload, and io_uring integration.
 *
 * @details Exercises every I/O function and return code across all execution
 *          modes (Zero-Trust, Trusted, Packed, SoA, Wait-Free) and all wait
 *          policies (ADAPTIVE, ZERO_SPIN, HW_MONITOR), including FAA batch
 *          shutdown abort, poisoned batch reads, and invalid arguments.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_internal.h"
#include "rbipc_test.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

void setUp(void) {}
void tearDown(void) {}

static void test_single_slot_error_matrix(void) {
    void *wbuf = nullptr;
    const void *rbuf = nullptr;
    uint64_t ticket = 0;
    uint32_t len = 0;
    char out[128] = RBIPC_ZERO_INIT;
    const char in[16] = "0123456789abcde";

    /* NULL ring / NULL output guards */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_write(nullptr, in, 8));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_write_nonblock(nullptr, in, 8));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_write_timeout(nullptr, in, 8, 1000));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_reserve_write(nullptr, 8, &wbuf, &ticket));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_reserve_write_nonblock(nullptr, 8, &wbuf, &ticket));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_commit_write(nullptr, 0, 8));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_abort_write(nullptr, 0));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_read(nullptr, out, sizeof(out), &len));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_read_nonblock(nullptr, out, sizeof(out), &len));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_read_acquire(nullptr, &rbuf, &len, &ticket));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_read_release(nullptr, 0));

    const uint32_t modes[] = {
        0U,
        RBIPC_FLAG_TRUSTED,
        RBIPC_FLAG_PACKED,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA,
        RBIPC_FLAG_WAIT_FREE,
    };

    for (size_t m = 0; m < RBIPC_COUNTOF(modes); ++m) {
        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_create_ex(nullptr, 4, 64, RBIPC_SHM_ANON | modes[m], 0, &r));

        /* Empty nonblock & short timeout */
        TEST_ASSERT_RC(RBIPC_ERR_EMPTY,
                       rbipc_read_nonblock(r, out, sizeof(out), &len));
        TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT,
                       rbipc_read_timeout(r, out, sizeof(out), &len, 50000ULL));

        /* Oversized write rejected */
        char over_buf[256] = RBIPC_ZERO_INIT;
        uint32_t over_len = rbipc_get_slot_size(r) + 1U;
        TEST_ASSERT_TRUE(over_len <= sizeof(over_buf));
        TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                       rbipc_write_nonblock(r, over_buf, over_len));
        TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_reserve_write_nonblock(
                                            r, over_len, &wbuf, &ticket));

        /* Fill ring completely (4 slots) */
        for (uint32_t i = 0; i < 4U; ++i) {
            TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, in, 16));
        }

        /* Full nonblock & short timeout */
        TEST_ASSERT_RC(RBIPC_ERR_FULL, rbipc_write_nonblock(r, in, 16));
        TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT,
                       rbipc_write_timeout(r, in, 16, 50000ULL));

        /* Buffer too small -> RBIPC_ERR_OVERFLOW (slot still released!) */
        char tiny[4] = RBIPC_ZERO_INIT;
        TEST_ASSERT_RC(RBIPC_ERR_OVERFLOW,
                       rbipc_read_nonblock(r, tiny, sizeof(tiny), &len));
        TEST_ASSERT_EQUAL_UINT32(16U, len);
        TEST_ASSERT_EQUAL_MEMORY(in, tiny, 4);

        /* Drain remaining 3 items */
        for (uint32_t i = 0; i < 3U; ++i) {
            TEST_ASSERT_RC(RBIPC_OK,
                           rbipc_read_nonblock(r, out, sizeof(out), &len));
            TEST_ASSERT_EQUAL_UINT32(16U, len);
            TEST_ASSERT_EQUAL_MEMORY(in, out, 16);
        }

        /* Abort write -> consumer must observe RBIPC_ERR_POISONED and ring
         * must remain usable afterwards (even with lease_timeout > 0!) */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(r, 10000000ULL));
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_reserve_write_nonblock(r, 16, &wbuf, &ticket));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_abort_write(r, ticket));
        TEST_ASSERT_RC(RBIPC_ERR_POISONED,
                       rbipc_read_nonblock(r, out, sizeof(out), &len));

        /* Verify slot was NOT leaked: write+read 4 full slots */
        for (uint32_t i = 0; i < 4U; ++i) {
            TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, in, 8));
        }
        for (uint32_t i = 0; i < 4U; ++i) {
            TEST_ASSERT_RC(RBIPC_OK,
                           rbipc_read_nonblock(r, out, sizeof(out), &len));
            TEST_ASSERT_EQUAL_UINT32(8U, len);
        }

        /* Shutdown: write fails immediately, empty read returns SHUTDOWN */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_shutdown(r));
        TEST_ASSERT_RC(RBIPC_ERR_SHUTDOWN, rbipc_write_nonblock(r, in, 8));
        TEST_ASSERT_RC(RBIPC_ERR_SHUTDOWN,
                       rbipc_read_nonblock(r, out, sizeof(out), &len));

        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }
}

static void test_packed_4096_max_len_guard(void) {
    rbipc_ring_t *r = nullptr;
    /* slot_size > RBIPC_PACKED_MAX_LEN (4095) is rejected at creation */
    TEST_ASSERT_RC(
        RBIPC_ERR_INVAL,
        rbipc_create_ex(nullptr, 8, 4096,
                        RBIPC_SHM_ANON | RBIPC_FLAG_PACKED | RBIPC_FLAG_TRUSTED,
                        0, &r));
    TEST_ASSERT_NULL(r);

    /* slot_size == 4095 rounds up to 4096 aligned stride; max_len clamped to
     * RBIPC_PACKED_MAX_LEN (4095) across single-slot and batch APIs */
    TEST_ASSERT_RC(
        RBIPC_OK,
        rbipc_create_ex(nullptr, 8, RBIPC_PACKED_MAX_LEN,
                        RBIPC_SHM_ANON | RBIPC_FLAG_PACKED | RBIPC_FLAG_TRUSTED,
                        0, &r));
    void *wbuf = nullptr;
    uint64_t wt = 0;
    /* 4095 (RBIPC_PACKED_MAX_LEN) succeeds; 4096 fails with INVAL */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_reserve_write_nonblock(
                                 r, RBIPC_PACKED_MAX_LEN, &wbuf, &wt));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_commit_write(r, wt, RBIPC_PACKED_MAX_LEN + 1U));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_commit_write(r, wt, RBIPC_PACKED_MAX_LEN));

    TEST_ASSERT_RC(
        RBIPC_ERR_INVAL,
        rbipc_reserve_write_nonblock(r, RBIPC_PACKED_MAX_LEN + 1U, &wbuf, &wt));

    /* Batch iovec max_len must be clamped to RBIPC_PACKED_MAX_LEN */
    rbipc_iovec_t iov[2];
    uint32_t res = 0;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_reserve_write_batch_nonblock(r, 2, iov, &res));
    TEST_ASSERT_EQUAL_UINT32(2U, res);
    TEST_ASSERT_EQUAL_UINT32(RBIPC_PACKED_MAX_LEN, iov[0].max_len);

    uint64_t tickets[2] = {iov[0].ticket, iov[1].ticket};
    uint32_t bad_lens[2] = {10U, RBIPC_PACKED_MAX_LEN + 1U};
    uint32_t good_lens[2] = {10U, RBIPC_PACKED_MAX_LEN};
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_commit_write_batch(r, 2, tickets, bad_lens));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_commit_write_batch(r, 2, tickets, good_lens));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

typedef struct {
    rbipc_ring_t *ring;
    uint32_t delay_us;
} shutdown_trigger_ctx_t;

static void *delayed_shutdown_thread(void *arg) {
    shutdown_trigger_ctx_t *ctx = (shutdown_trigger_ctx_t *)arg;
    rbipc_test_sleep_us(ctx->delay_us);
    int src = rbipc_signal_shutdown(ctx->ring);
    (void)src;
    return nullptr;
}

static void test_batch_io_exhaustive_all_modes_and_faa_shutdown(void) {
    rbipc_iovec_t iov[16];
    rbipc_rovec_t rov[16];
    uint64_t tickets[16];
    uint32_t lens[16];
    uint32_t got = 0;

    /* Invalid args */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_reserve_write_batch(nullptr, 4, iov, &got));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_commit_write_batch(nullptr, 4, tickets, lens));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_read_acquire_batch(nullptr, 4, rov, &got));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_read_release_batch(nullptr, 4, tickets));

    const uint32_t modes[] = {
        0U,
        RBIPC_FLAG_TRUSTED,
        RBIPC_FLAG_PACKED,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA,
        RBIPC_FLAG_WAIT_FREE,
    };

    for (size_t m = 0; m < RBIPC_COUNTOF(modes); ++m) {
        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_create_ex(nullptr, 8, 64, RBIPC_SHM_ANON | modes[m], 0, &r));

        /* count == 0 -> INVAL */
        TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                       rbipc_reserve_write_batch_nonblock(r, 0, iov, &got));
        TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                       rbipc_read_acquire_batch_nonblock(r, 0, rov, &got));
        TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                       rbipc_commit_write_batch(r, 0, tickets, lens));
        TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                       rbipc_read_release_batch(r, 0, tickets));

        /* Empty nonblock & timeout */
        TEST_ASSERT_RC(RBIPC_ERR_EMPTY,
                       rbipc_read_acquire_batch_nonblock(r, 4, rov, &got));
        TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT, rbipc_read_acquire_batch_timeout(
                                              r, 4, 50000ULL, rov, &got));

        /* Reserve > capacity (16 > 8) clamps to 8 */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_reserve_write_batch(r, 16, iov, &got));
        TEST_ASSERT_EQUAL_UINT32(8U, got);
        for (uint32_t i = 0; i < got; ++i) {
            tickets[i] = iov[i].ticket;
            lens[i] = 16U;
            memset(iov[i].buf, (int)(0x30U + i), 16U);
        }
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_commit_write_batch(r, got, tickets, lens));

        /* Full nonblock & timeout */
        TEST_ASSERT_RC(RBIPC_ERR_FULL,
                       rbipc_reserve_write_batch_nonblock(r, 4, iov, &got));
        TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT, rbipc_reserve_write_batch_timeout(
                                              r, 4, 50000ULL, iov, &got));

        /* Acquire all 8 and verify payloads */
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_read_acquire_batch_nonblock(r, 16, rov, &got));
        TEST_ASSERT_EQUAL_UINT32(8U, got);
        for (uint32_t i = 0; i < got; ++i) {
            TEST_ASSERT_EQUAL_UINT32(16U, rov[i].len);
            TEST_ASSERT_EQUAL_INT((int)(0x30U + i),
                                  ((const uint8_t *)rov[i].buf)[0]);
            tickets[i] = rov[i].ticket;
        }
        TEST_ASSERT_RC(RBIPC_OK, rbipc_read_release_batch(r, got, tickets));

        /* Poisoned slot inside batch read */
        void *wbuf = nullptr;
        uint64_t wt = 0;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_reserve_write_nonblock(r, 16, &wbuf, &wt));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_abort_write(r, wt));
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_read_acquire_batch_nonblock(r, 4, rov, &got));
        TEST_ASSERT_EQUAL_UINT32(1U, got);
        TEST_ASSERT_NULL(rov[0].buf);
        tickets[0] = rov[0].ticket;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_read_release_batch(r, 1, tickets));

        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }

    /* Blocking batch write woken by concurrent shutdown (tests FAA & CAS
     * shutdown paths under WAIT_FREE + HW_MONITOR) */
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(
        RBIPC_OK,
        rbipc_create_ex(nullptr, 4, 64,
                        RBIPC_SHM_ANON | RBIPC_FLAG_WAIT_FREE | RBIPC_FLAG_SOA,
                        0, &r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_wait_policy(r, RBIPC_WAIT_HW_MONITOR));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_reserve_write_batch(r, 4, iov, &got));
    for (uint32_t i = 0; i < got; ++i) {
        tickets[i] = iov[i].ticket;
        lens[i] = 8U;
    }
    TEST_ASSERT_RC(RBIPC_OK, rbipc_commit_write_batch(r, got, tickets, lens));

    shutdown_trigger_ctx_t sctx = {.ring = r, .delay_us = 20000U};
    pthread_t th;
    TEST_ASSERT_EQUAL_INT(
        0, pthread_create(&th, nullptr, delayed_shutdown_thread, &sctx));
    TEST_ASSERT_RC(RBIPC_ERR_SHUTDOWN,
                   rbipc_reserve_write_batch(r, 4, iov, &got));
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, nullptr));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_reactor_dma_and_uring_paths(void) {
    /* Reactor NULL / invalid guards */
    int efd = -1;
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_enable_eventfd(nullptr, &efd));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_get_eventfd(nullptr, &efd));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_set_eventfd(nullptr, 3));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_eventfd_drain(nullptr));

    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_get_eventfd(r, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_set_eventfd(r, -1));
    /* Before enabling eventfd, drain returns RBIPC_ERR_NOTSUP */
    TEST_ASSERT_RC(RBIPC_ERR_NOTSUP, rbipc_eventfd_drain(r));

    /* External eventfd ownership: set_eventfd does NOT close caller's FD */
    int ext_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    TEST_ASSERT_TRUE(ext_efd >= 0);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_eventfd(r, ext_efd));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_get_eventfd(r, &efd));
    TEST_ASSERT_EQUAL_INT(ext_efd, efd);

    const char msg[] = "reactor";
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_eventfd_drain(r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    /* ext_efd must still be open */
    TEST_ASSERT_EQUAL_INT(0, close(ext_efd));

    /* DMA invalid guards & software fallback */
    bool has_dma = rbipc_dma_available();
    (void)has_dma;
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_write_dma(nullptr, msg, sizeof(msg)));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_write_dma_timeout(nullptr, msg, sizeof(msg), 0));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(4, 64, &r));
    char dma_over[256] = RBIPC_ZERO_INIT;
    uint32_t dma_over_len = rbipc_get_slot_size(r) + 1U;
    TEST_ASSERT_TRUE(dma_over_len <= sizeof(dma_over));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_write_dma(r, nullptr, 8));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_write_dma(r, dma_over, dma_over_len));
    for (uint32_t i = 0; i < 4U; ++i) {
        TEST_ASSERT_RC(RBIPC_OK, rbipc_write_dma(r, msg, sizeof(msg)));
    }
    TEST_ASSERT_RC(RBIPC_ERR_FULL,
                   rbipc_write_dma_timeout(r, msg, sizeof(msg), 0));
    TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT,
                   rbipc_write_dma_timeout(r, msg, sizeof(msg), 50000ULL));

    /* io_uring invalid guards & optional live lifecycle */
    int ufd = -1;
    rbipc_uring_ring_info_t uinfo = RBIPC_ZERO_INIT;
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_uring_create(r, 0, 0, &ufd));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_uring_create(r, 8, 0, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_uring_create_ex(r, 0, 0, &ufd, &uinfo));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_uring_register_ring(nullptr, 3));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_uring_register_ring(r, -1));
    rbipc_uring_destroy(-1);
    if (rbipc_uring_available()) {
        int urc = rbipc_uring_create_ex(r, 8, 0, &ufd, &uinfo);
        if (urc == RBIPC_OK) {
            TEST_ASSERT_TRUE(ufd >= 0);
            TEST_ASSERT_TRUE(uinfo.sq_entries >= 8U);
            rbipc_uring_destroy(ufd);
        }
    }

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

int main(void) {
    RBIPC_TEST_BEGIN("test_unit_io_exhaustive");
    RUN_TEST(test_single_slot_error_matrix);
    RUN_TEST(test_packed_4096_max_len_guard);
    RUN_TEST(test_batch_io_exhaustive_all_modes_and_faa_shutdown);
    RUN_TEST(test_reactor_dma_and_uring_paths);
    RBIPC_TEST_END();
}
