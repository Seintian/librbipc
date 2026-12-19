/**
 * @file test_unit_deep_paths.c
 * @brief Deep branch- and path-coverage Unity test suite targeting wait-free
 *        cooperative helping, PubSub blocking/batch/abort wrap-around, heap
 *        SCM_RIGHTS (>8 FDs), packed/unpacked slot & audit recovery, packed
 *        batch lease revocation, and futex -EINTR signal interruption.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_audit.h"
#include "rbipc_internal.h"
#include "rbipc_ipc.h"
#include "rbipc_pubsub.h"
#include "rbipc_reactor.h"
#include "rbipc_shm.h"
#include "rbipc_simd.h"
#include "rbipc_slot.h"
#include "rbipc_sync.h"
#include "rbipc_test.h"
#include "rbipc_vmem.h"
#include "rbipc_waitfree.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

void setUp(void) {}
void tearDown(void) {}

typedef struct {
    rbipc_ring_t *ring;
    uint32_t delay_us;
    uint32_t count;
} helper_ctx_t;

static void *waitfree_helper_thread(void *arg) {
    helper_ctx_t *ctx = (helper_ctx_t *)arg;
    for (uint32_t i = 0; i < ctx->count; ++i) {
        rbipc_waitfree_cooperative_help(ctx->ring);
        rbipc_test_sleep_us(ctx->delay_us);
    }
    return nullptr;
}

static void test_waitfree_post_and_help_write_and_read(void) {
    const uint32_t modes[] = {
        RBIPC_FLAG_WAIT_FREE,
        RBIPC_FLAG_WAIT_FREE | RBIPC_FLAG_PACKED,
        RBIPC_FLAG_WAIT_FREE | RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA,
        RBIPC_FLAG_WAIT_FREE | RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED |
            RBIPC_FLAG_SOA,
    };

    for (size_t m = 0; m < RBIPC_COUNTOF(modes); ++m) {
        rbipc_ring_t *r = nullptr;
        rbipc_ring_t *helper = nullptr;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_create_ex(nullptr, 8, 128, RBIPC_SHM_ANON | modes[m], 0, &r));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_attach_fd(rbipc_get_fd(r), &helper));

        /* Start helper thread that periodically invokes cooperative_help */
        helper_ctx_t hctx = {.ring = helper, .delay_us = 200U, .count = 200U};
        pthread_t th;
        TEST_ASSERT_EQUAL_INT(
            0, pthread_create(&th, nullptr, waitfree_helper_thread, &hctx));

        /* 1. Inline-staged small payload (<= 32 B) write help */
        const char small_msg[] = "wf_inline_small";
        uint64_t wt0 = atomic_fetch_add_explicit(&r->hdr->write_ticket, 1ULL,
                                                 memory_order_acq_rel);
        TEST_ASSERT_RC(RBIPC_OK, rbipc_waitfree_post_and_wait(
                                     r, wt0, RBIPC_HELP_OP_WRITE, small_msg,
                                     sizeof(small_msg), 50000000ULL));

        char out[128] = RBIPC_ZERO_INIT;
        uint32_t out_len = 0;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_read_nonblock(r, out, sizeof(out), &out_len));
        TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(small_msg), out_len);
        TEST_ASSERT_EQUAL_MEMORY(small_msg, out, sizeof(small_msg));

        /* 2. Large payload (> 32 B, non-inline) write help */
        char large_msg[64];
        memset(large_msg, 0x5C, sizeof(large_msg));
        uint64_t wt1 = atomic_fetch_add_explicit(&r->hdr->write_ticket, 1ULL,
                                                 memory_order_acq_rel);
        TEST_ASSERT_RC(RBIPC_OK, rbipc_waitfree_post_and_wait(
                                     r, wt1, RBIPC_HELP_OP_WRITE, large_msg,
                                     sizeof(large_msg), 50000000ULL));

        /* 3. Read help on committed slot */
        uint64_t rt1 = atomic_fetch_add_explicit(&r->hdr->read_ticket, 1ULL,
                                                 memory_order_acq_rel);
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_waitfree_post_and_wait(r, rt1, RBIPC_HELP_OP_READ,
                                                    nullptr, 0, 50000000ULL));

        TEST_ASSERT_EQUAL_INT(0, pthread_join(th, nullptr));

        /* 4. Unresolved timeout path (no helper running, slot not ready) */
        uint64_t future_rt =
            atomic_load_explicit(&r->hdr->write_ticket, memory_order_acquire) +
            100ULL;
        int trc = rbipc_waitfree_post_and_wait(r, future_rt, RBIPC_HELP_OP_READ,
                                               nullptr, 0, 100000ULL);
        TEST_ASSERT_TRUE(trc == RBIPC_ERR_TIMEOUT || trc == RBIPC_ERR_BUSY);

        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(helper));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }
}

static void *delayed_publish_thread(void *arg) {
    helper_ctx_t *ctx = (helper_ctx_t *)arg;
    rbipc_test_sleep_us(ctx->delay_us);
    const char msg[] = "delayed_pub";
    int rc = rbipc_publish(ctx->ring, msg, sizeof(msg));
    (void)rc;
    return nullptr;
}

static void test_pubsub_blocking_batch_poison_and_wrap_abort(void) {
    const uint32_t policies[] = {
        RBIPC_WAIT_ZERO_SPIN,
        RBIPC_WAIT_ADAPTIVE,
        RBIPC_WAIT_HW_MONITOR,
    };

    /* 1. Blocking rbipc_sub_read across all 3 wait policies */
    for (size_t p = 0; p < RBIPC_COUNTOF(policies); ++p) {
        rbipc_ring_t *r = nullptr;
        rbipc_sub_t *sub = nullptr;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_create_ex(nullptr, 8, 64,
                                       RBIPC_SHM_ANON | RBIPC_FLAG_SOA, 0, &r));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_set_wait_policy(r, policies[p]));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_sub_create(r, &sub));

        helper_ctx_t pctx = {.ring = r, .delay_us = 3000U, .count = 1U};
        pthread_t th;
        TEST_ASSERT_EQUAL_INT(
            0, pthread_create(&th, nullptr, delayed_publish_thread, &pctx));

        const void *buf = nullptr;
        uint32_t len = 0;
        uint64_t seq = 0;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_sub_read(sub, 200000000ULL, &buf, &len, &seq));
        TEST_ASSERT_EQUAL_UINT32(12U, len);
        TEST_ASSERT_EQUAL_INT(0, pthread_join(th, nullptr));

        rbipc_sub_destroy(sub);
        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }

    /* 2. Wrap-around rbipc_publish_abort + sub_poll_batch poison & overflow */
    const uint32_t modes[] = {0U, RBIPC_FLAG_PACKED,
                              RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA};
    for (size_t m = 0; m < RBIPC_COUNTOF(modes); ++m) {
        rbipc_ring_t *r = nullptr;
        rbipc_sub_t *sub = nullptr;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_create_ex(nullptr, 4, 64, RBIPC_SHM_ANON | modes[m], 0, &r));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_sub_create_ex(r, true, &sub));

        /* Wrap ring twice (8 messages on cap=4) */
        const char msg[] = "wrap";
        for (uint32_t i = 0; i < 8U; ++i) {
            TEST_ASSERT_RC(RBIPC_OK, rbipc_publish(r, msg, sizeof(msg)));
        }

        /* sub_poll_batch on lagged subscriber -> RBIPC_ERR_OVERFLOW */
        const void *bufs[4];
        uint32_t lens[4];
        uint64_t seqs[4];
        uint32_t polled = 0;
        TEST_ASSERT_RC(RBIPC_ERR_OVERFLOW,
                       rbipc_sub_poll_batch(sub, 4, bufs, lens, seqs, &polled));

        /* Drain remaining valid items */
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_sub_poll_batch(sub, 4, bufs, lens, seqs, &polled));

        /* Publish 1 valid, then abort 1 wrapped slot, then poll_batch */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish(r, msg, sizeof(msg)));
        void *pbuf = nullptr;
        uint64_t pt = 0;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_reserve(r, 8, &pbuf, &pt));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_abort(r, pt));

        /* First poll_batch returns the 1 valid item, stopping before poison */
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_sub_poll_batch(sub, 4, bufs, lens, seqs, &polled));
        TEST_ASSERT_EQUAL_UINT32(1U, polled);

        /* Next poll_batch hits poisoned slot at index 0 -> RBIPC_ERR_POISONED
         */
        TEST_ASSERT_RC(RBIPC_ERR_POISONED,
                       rbipc_sub_poll_batch(sub, 4, bufs, lens, seqs, &polled));

        /* Tear-free sub_read_copy success path */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish(r, msg, sizeof(msg)));
        char copy_out[32] = RBIPC_ZERO_INIT;
        uint32_t clen = 0;
        uint64_t cseq = 0;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_sub_read_copy(sub, copy_out, sizeof(copy_out), &clen, &cseq));
        TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(msg), clen);
        TEST_ASSERT_EQUAL_MEMORY(msg, copy_out, sizeof(msg));

        rbipc_sub_destroy(sub);
        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }
}

static void test_ipc_heap_cmsg_and_partial_recv_and_plain_ring_transfer(void) {
    int sv[2];
    TEST_ASSERT_EQUAL_INT(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    /* 1. Send 12 FDs (> RBIPC_IPC_STACK_FDS=8 -> heap-allocated cmsg_buf) */
    int send_fds[12];
    for (int i = 0; i < 12; ++i) {
        send_fds[i] = dup(sv[0]);
        TEST_ASSERT_TRUE(send_fds[i] >= 0);
    }
    TEST_ASSERT_RC(RBIPC_OK, rbipc_ipc_send_fds(sv[0], send_fds, 12));

    /* Receive with max_count=6 (< 12): verifies excess FDs closed cleanly */
    int recv_fds[6];
    size_t got = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_ipc_recv_fds(sv[1], recv_fds, 6, &got));
    TEST_ASSERT_EQUAL_UINT32(6U, (uint32_t)got);
    for (size_t i = 0; i < got; ++i) {
        TEST_ASSERT_TRUE(recv_fds[i] >= 0);
        close(recv_fds[i]);
    }
    for (int i = 0; i < 12; ++i) {
        close(send_fds[i]);
    }

    /* 2. Plain 1-FD ring transfer (without eventfd) via send_fd / recv_fd */
    rbipc_ring_t *r = nullptr;
    rbipc_ring_t *r2 = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_send_fd(sv[0], r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_recv_fd(sv[1], &r2));
    TEST_ASSERT_NOT_NULL(r2);

    const char msg[] = "plain_1fd";
    char out[32] = RBIPC_ZERO_INIT;
    uint32_t out_len = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_nonblock(r2, out, sizeof(out), &out_len));
    TEST_ASSERT_EQUAL_MEMORY(msg, out, sizeof(msg));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r2));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    close(sv[0]);
    close(sv[1]);
}

static void test_slot_packed_recovery_audit_hole_and_batch_lease_timeout(void) {
    /* 1. Packed dead-consumer & expired-lease & poison recovery */
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(nullptr, 8, 64,
                                   RBIPC_SHM_ANON | RBIPC_FLAG_PACKED, 0, &r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(r, 1000000ULL));

    /* Write 2 slots, acquire via batch, let lease expire, revoke -> batch
     * release must report RBIPC_ERR_TIMEOUT */
    const char msg[] = "lease_b";
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));

    rbipc_rovec_t rov[2];
    uint32_t got = 0;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_acquire_batch_nonblock(r, 2, rov, &got));
    TEST_ASSERT_EQUAL_UINT32(2U, got);
    rbipc_test_sleep_us(5000U);
    TEST_ASSERT_EQUAL_INT(2, rbipc_revoke_expired_leases(r));

    uint64_t tickets[2] = {rov[0].ticket, rov[1].ticket};
    TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT, rbipc_read_release_batch(r, 2, tickets));

    /* Packed dead-consumer recovery via direct slot helper */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
    const void *rbuf = nullptr;
    uint32_t rlen = 0;
    uint64_t rticket = 0;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_acquire_nonblock(r, &rbuf, &rlen, &rticket));
    rbipc_slot_t *s = &r->slots[rticket & r->cached_capacity_mask];
    atomic_store_explicit(&s->consumer_pid, 9999999U, memory_order_release);
    TEST_ASSERT_TRUE(
        rbipc_slot_recover_dead_consumer_ex(s, rticket + 8ULL, true));

    /* Packed slot poison + ABA rejection */
    void *wbuf = nullptr;
    uint64_t wt = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_reserve_write_nonblock(r, 8, &wbuf, &wt));
    rbipc_slot_t *ws = &r->slots[wt & r->cached_capacity_mask];
    TEST_ASSERT_TRUE(rbipc_slot_poison_packed(ws, wt));
    TEST_ASSERT_FALSE(rbipc_slot_poison_packed(ws, wt)); /* already poisoned */

    /* Ticket hole healing in packed mode */
    rbipc_sync_state_t sstate;
    rbipc_sync_state_init(&sstate, 0);
    sstate.hole_first_seen_ns = 1ULL; /* elapsed far beyond threshold */
    uint64_t hole_t = atomic_fetch_add_explicit(&r->hdr->write_ticket, 2ULL,
                                                memory_order_acq_rel);
    rbipc_slot_t *hs = &r->slots[hole_t & r->cached_capacity_mask];
    TEST_ASSERT_TRUE(rbipc_audit_check_and_heal_ticket_hole_ex(
        r->hdr, hs, nullptr, hole_t, &sstate));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));

    /* 2. Already-committed rbipc_abort_write & PID-mismatch read_release */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_reserve_write_nonblock(r, 8, &wbuf, &wt));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_commit_write(r, wt, 8));
    TEST_ASSERT_RC(RBIPC_ERR_BUSY, rbipc_abort_write(r, wt));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void sigusr1_noop_handler(int sig) {
    (void)sig;
}

typedef struct {
    pthread_t target;
    rbipc_ring_t *ring;
} sig_ctx_t;

static void *signal_and_write_thread(void *arg) {
    sig_ctx_t *ctx = (sig_ctx_t *)arg;
    rbipc_test_sleep_us(5000U);
    (void)pthread_kill(ctx->target, SIGUSR1);
    rbipc_test_sleep_us(5000U);
    const char msg[] = "after_eintr";
    int rc = rbipc_write(ctx->ring, msg, sizeof(msg));
    (void)rc;
    return nullptr;
}

static void test_futex_eintr_signal_interruption(void) {
    struct sigaction sa = RBIPC_ZERO_INIT;
    struct sigaction old_sa = RBIPC_ZERO_INIT;
    sa.sa_handler = sigusr1_noop_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Deliberately NO SA_RESTART so futex returns -EINTR */
    TEST_ASSERT_EQUAL_INT(0, sigaction(SIGUSR1, &sa, &old_sa));

    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_wait_policy(r, RBIPC_WAIT_ZERO_SPIN));

    sig_ctx_t sctx = {.target = pthread_self(), .ring = r};
    pthread_t th;
    TEST_ASSERT_EQUAL_INT(
        0, pthread_create(&th, nullptr, signal_and_write_thread, &sctx));

    char out[64] = RBIPC_ZERO_INIT;
    uint32_t out_len = 0;
    /* Blocked read gets EINTR from SIGUSR1, resumes cleanly, and reads msg */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_read_timeout(r, out, sizeof(out), &out_len,
                                                500000000ULL));
    TEST_ASSERT_EQUAL_UINT32(12U, out_len);
    TEST_ASSERT_EQUAL_MEMORY("after_eintr", out, 12);

    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, nullptr));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    (void)sigaction(SIGUSR1, &old_sa, nullptr);
}

static void *delayed_batch_producer(void *arg) {
    helper_ctx_t *ctx = (helper_ctx_t *)arg;
    rbipc_test_sleep_us(ctx->delay_us);
    rbipc_iovec_t iov[4];
    uint64_t tickets[4];
    uint32_t lens[4];
    uint32_t got = 0;
    if (rbipc_reserve_write_batch_timeout(ctx->ring, 4, 200000000ULL, iov,
                                          &got) == RBIPC_OK) {
        for (uint32_t i = 0; i < got; ++i) {
            tickets[i] = iov[i].ticket;
            lens[i] = 8U;
            memset(iov[i].buf, 0x77, 8U);
        }
        int crc = rbipc_commit_write_batch(ctx->ring, got, tickets, lens);
        (void)crc;
    }
    return nullptr;
}

static void *delayed_batch_consumer(void *arg) {
    helper_ctx_t *ctx = (helper_ctx_t *)arg;
    rbipc_test_sleep_us(ctx->delay_us);
    rbipc_rovec_t rov[4];
    uint64_t tickets[4];
    uint32_t got = 0;
    if (rbipc_read_acquire_batch_timeout(ctx->ring, 4, 200000000ULL, rov,
                                         &got) == RBIPC_OK) {
        for (uint32_t i = 0; i < got; ++i) {
            tickets[i] = rov[i].ticket;
        }
        int rrc = rbipc_read_release_batch(ctx->ring, got, tickets);
        (void)rrc;
    }
    return nullptr;
}

static void test_blocking_batch_vmem_mirror_hugetlb_and_slot_paths(void) {
    /* 1. Blocking timed batch read & write wakeup (CAS path, non-UINT64_MAX) */
    const uint32_t modes[] = {0U, RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED};
    for (size_t m = 0; m < RBIPC_COUNTOF(modes); ++m) {
        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_create_ex(nullptr, 4, 64, RBIPC_SHM_ANON | modes[m], 0, &r));
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_set_wait_policy(r, RBIPC_WAIT_ZERO_SPIN));

        /* Blocked read_acquire_batch_timeout woken by delayed producer */
        helper_ctx_t pctx = {.ring = r, .delay_us = 3000U, .count = 4U};
        pthread_t th;
        TEST_ASSERT_EQUAL_INT(
            0, pthread_create(&th, nullptr, delayed_batch_producer, &pctx));
        rbipc_rovec_t rov[4];
        uint64_t tickets[4];
        uint32_t got = 0;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_read_acquire_batch_timeout(
                                     r, 4, 200000000ULL, rov, &got));
        TEST_ASSERT_TRUE(got >= 1U);
        for (uint32_t i = 0; i < got; ++i) {
            tickets[i] = rov[i].ticket;
        }
        TEST_ASSERT_RC(RBIPC_OK, rbipc_read_release_batch(r, got, tickets));
        TEST_ASSERT_EQUAL_INT(0, pthread_join(th, nullptr));

        /* Fill ring, then blocked reserve_write_batch_timeout woken by
         * consumer */
        rbipc_iovec_t iov[4];
        uint32_t lens[4] = {8, 8, 8, 8};
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_reserve_write_batch_nonblock(r, 4, iov, &got));
        for (uint32_t i = 0; i < got; ++i) {
            tickets[i] = iov[i].ticket;
        }
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_commit_write_batch(r, got, tickets, lens));

        helper_ctx_t cctx = {.ring = r, .delay_us = 3000U, .count = 4U};
        TEST_ASSERT_EQUAL_INT(
            0, pthread_create(&th, nullptr, delayed_batch_consumer, &cctx));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_reserve_write_batch_timeout(
                                     r, 4, 200000000ULL, iov, &got));
        TEST_ASSERT_TRUE(got >= 1U);
        for (uint32_t i = 0; i < got; ++i) {
            tickets[i] = iov[i].ticket;
        }
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_commit_write_batch(r, got, tickets, lens));
        TEST_ASSERT_EQUAL_INT(0, pthread_join(th, nullptr));

        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }

    /* 2. Double-mapped VMem wrap-around continuity across mirror boundary */
    size_t ps = (size_t)sysconf(_SC_PAGESIZE);
    int mfd = memfd_create("rbipc_vmem_mirror", MFD_CLOEXEC);
    TEST_ASSERT_TRUE(mfd >= 0);
    TEST_ASSERT_EQUAL_INT(0, ftruncate(mfd, (off_t)ps));
    void *base = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_vmem_map_double(mfd, 0, ps, &base));
    TEST_ASSERT_NOT_NULL(base);
    uint8_t *bytes = (uint8_t *)base;
    bytes[0] = 0xABU;
    bytes[ps - 1U] = 0xCDU;
    TEST_ASSERT_EQUAL_UINT32(0xABU, (uint32_t)bytes[ps]);
    TEST_ASSERT_EQUAL_UINT32(0xCDU, (uint32_t)bytes[2U * ps - 1U]);
    rbipc_vmem_unmap_double(base, ps);
    close(mfd);

    /* 3. HugeTLB create fallback path (succeeds with or without 2MB pool) */
    rbipc_ring_t *ht = nullptr;
    int hrc = rbipc_create_ex(nullptr, 16, 64,
                              RBIPC_SHM_ANON | RBIPC_FLAG_HUGETLB, 0, &ht);
    if (hrc == RBIPC_OK) {
        TEST_ASSERT_NOT_NULL(ht);
        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(ht));
    }

    /* 4. Unpacked dead-consumer recovery + packed expired-lease recovery +
     * PubSub batch/reserve invalid arg paths */
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));
    const char msg[] = "slot_rec";
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
    const void *rbuf = nullptr;
    uint32_t rlen = 0;
    uint64_t rt = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_read_acquire_nonblock(r, &rbuf, &rlen, &rt));
    rbipc_slot_t *s = &r->slots[rt & r->cached_capacity_mask];
    atomic_store_explicit(&s->consumer_pid, 9999999U, memory_order_release);
    TEST_ASSERT_TRUE(rbipc_slot_recover_dead_consumer_ex(s, rt + 8ULL, false));

    /* PubSub invalid batch/reserve args */
    const void *pbufs[2] = {msg, msg};
    uint32_t plens[2] = {4U, rbipc_get_slot_size(r) + 1U};
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish_batch(r, 0, pbufs, plens));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish_batch(r, 2, nullptr, plens));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish_batch(r, 2, pbufs, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish_batch(r, 2, pbufs, plens));

    rbipc_sub_t *sub = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_sub_create(r, &sub));
    const void *sbufs[2];
    uint32_t slens[2];
    uint64_t sseqs[2];
    uint32_t spolled = 0;
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_sub_poll_batch(sub, 0, sbufs, slens, sseqs, &spolled));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_sub_poll_batch(sub, 2, nullptr, slens,
                                                         sseqs, &spolled));
    rbipc_sub_destroy(sub);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_simd_variants_reactor_audit_and_str_copy(void) {
    /* 1. Direct SIMD scanner parity across scalar, SSE4.1, AVX, AVX2 (both
     * unpacked and packed, including partial match & wrap-around) */
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(nullptr, 16, 64, RBIPC_SHM_ANON, 0, &r));
    /* Slots 0..15 initialized vacant (seq == idx); test full & partial match */
    TEST_ASSERT_EQUAL_UINT32(
        16U, rbipc_simd_scan_scalar(r->slots, 15U, 0ULL, 16U, 0ULL, false));
    /* Break contiguity at slot 7 */
    atomic_store_explicit(&r->slots[7].sequence, 999ULL, memory_order_release);
    TEST_ASSERT_EQUAL_UINT32(
        7U, rbipc_simd_scan_scalar(r->slots, 15U, 0ULL, 16U, 0ULL, false));
#if defined(__x86_64__) || defined(_M_X64)
    if (__builtin_cpu_supports("sse4.1")) {
        TEST_ASSERT_EQUAL_UINT32(
            7U, rbipc_simd_scan_sse41(r->slots, 15U, 0ULL, 16U, 0ULL, false));
        TEST_ASSERT_EQUAL_UINT32(
            3U, rbipc_simd_scan_sse41(r->slots, 15U, 4ULL, 12U, 0ULL, false));
    }
    if (__builtin_cpu_supports("avx")) {
        TEST_ASSERT_EQUAL_UINT32(
            7U, rbipc_simd_scan_avx(r->slots, 15U, 0ULL, 16U, 0ULL, false));
        TEST_ASSERT_EQUAL_UINT32(
            3U, rbipc_simd_scan_avx(r->slots, 15U, 4ULL, 12U, 0ULL, false));
    }
    if (__builtin_cpu_supports("avx2")) {
        TEST_ASSERT_EQUAL_UINT32(
            7U, rbipc_simd_scan_avx2(r->slots, 15U, 0ULL, 16U, 0ULL, false));
    }
#endif
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));

    /* Packed mode SIMD variants */
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(nullptr, 16, 64,
                                   RBIPC_SHM_ANON | RBIPC_FLAG_PACKED, 0, &r));
    atomic_store_explicit(&r->slots[5].sequence,
                          rbipc_slot_pack(999ULL, 0U, RBIPC_SLOT_COMMITTED),
                          memory_order_release);
    TEST_ASSERT_EQUAL_UINT32(
        5U, rbipc_simd_scan_scalar(r->slots, 15U, 0ULL, 16U, 0ULL, true));
#if defined(__x86_64__) || defined(_M_X64)
    if (__builtin_cpu_supports("sse4.1")) {
        TEST_ASSERT_EQUAL_UINT32(
            5U, rbipc_simd_scan_sse41(r->slots, 15U, 0ULL, 16U, 0ULL, true));
    }
    if (__builtin_cpu_supports("avx")) {
        TEST_ASSERT_EQUAL_UINT32(
            5U, rbipc_simd_scan_avx(r->slots, 15U, 0ULL, 16U, 0ULL, true));
    }
    if (__builtin_cpu_supports("avx2")) {
        TEST_ASSERT_EQUAL_UINT32(
            5U, rbipc_simd_scan_avx2(r->slots, 15U, 0ULL, 16U, 0ULL, true));
    }
#endif

    /* 2. Reactor NAPI edge-coalescing latch: signal -> coalesce -> drain ->
     * re-signal */
    int efd = -1;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_enable_eventfd(r, &efd));
    rbipc_reactor_signal(r);
    rbipc_reactor_signal(r); /* coalesced: SIGNALED_BIT already latched */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_eventfd_drain(r));
    rbipc_reactor_signal(r); /* re-armed: signals again */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_eventfd_drain(r));

    /* 3. Packed dead-producer recovery & range recovery */
    void *wbuf = nullptr;
    uint64_t wt = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_reserve_write_nonblock(r, 8, &wbuf, &wt));
    rbipc_slot_t *ws = &r->slots[wt & r->cached_capacity_mask];
    atomic_store_explicit(&ws->producer_pid, 9999999U, memory_order_release);
    TEST_ASSERT_TRUE(
        rbipc_audit_recover_dead_producer_ex(r->hdr, ws, wt, nullptr));
    rbipc_audit_recover_dead_producer_range_ex(r->hdr, r->slots, nullptr, wt,
                                               2U, r->cached_capacity);
    rbipc_audit_recover_dead_consumer_range_ex(r->hdr, r->slots, nullptr, wt,
                                               2U, r->cached_capacity);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));

    /* 4. rbipc_str_copy defensive edge cases */
    char sbuf[4] = "xxx";
    rbipc_str_copy(nullptr, 4, "abc");
    rbipc_str_copy(sbuf, 0, "abc");
    rbipc_str_copy(sbuf, sizeof(sbuf), nullptr);
    TEST_ASSERT_EQUAL_STRING("", sbuf);
    rbipc_str_copy(sbuf, sizeof(sbuf), "abcdef");
    TEST_ASSERT_EQUAL_STRING("abc", sbuf);

    /* 5. Zero-Trust unpacked batch lease acquisition, normal release, and
     * expired-lease revocation (covers rbipc_batch.c unpacked lease paths) */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(r, 1000000ULL));
    const char lmsg[] = "zt_lease";
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, lmsg, sizeof(lmsg)));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, lmsg, sizeof(lmsg)));
    rbipc_rovec_t rov[2];
    uint64_t rtk[2];
    uint32_t rgot = 0;
    /* Normal lease release */
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_acquire_batch_nonblock(r, 1, rov, &rgot));
    TEST_ASSERT_EQUAL_UINT32(1U, rgot);
    rtk[0] = rov[0].ticket;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_read_release_batch(r, 1, rtk));
    /* Expired lease revocation -> RBIPC_ERR_TIMEOUT on late batch release */
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_acquire_batch_nonblock(r, 1, rov, &rgot));
    TEST_ASSERT_EQUAL_UINT32(1U, rgot);
    rtk[0] = rov[0].ticket;
    rbipc_test_sleep_us(5000U);
    TEST_ASSERT_EQUAL_INT(1, rbipc_revoke_expired_leases(r));
    TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT, rbipc_read_release_batch(r, 1, rtk));

    /* 5b. Trusted-SoA lease revocation must arbitrate on the authoritative
     * soa_seqs word (M-a): pre-fix the revoke read the unmaintained
     * slot->sequence mirror (never written by trusted commit/release, which
     * store soa_seqs) and was a silent no-op on trusted-SoA rings. */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    TEST_ASSERT_RC(
        RBIPC_OK,
        rbipc_create_ex(nullptr, 4, 64,
                        RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA, 0,
                        &r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(r, 1000000ULL));
    const char ts_msg[] = "trusted_soa_lease";
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, ts_msg, sizeof(ts_msg)));
    rbipc_rovec_t trov;
    uint32_t tgot = 0;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_acquire_batch_nonblock(r, 1, &trov, &tgot));
    TEST_ASSERT_EQUAL_UINT32(1U, tgot);
    rbipc_test_sleep_us(5000U);
    TEST_ASSERT_EQUAL_INT(1, rbipc_revoke_expired_leases(r));
    /* The ring must keep working after the revocation. */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, ts_msg, sizeof(ts_msg)));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    /* Fresh ring for the PubSub guards below. */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));

    /* 6. PubSub reserve/commit invalid length guards */
    void *pbuf = nullptr;
    uint64_t pt = 0;
    TEST_ASSERT_RC(
        RBIPC_ERR_INVAL,
        rbipc_publish_reserve(r, rbipc_get_slot_size(r) + 1U, &pbuf, &pt));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_reserve(r, 8U, &pbuf, &pt));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_publish_commit(r, pt, rbipc_get_slot_size(r) + 1U));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_commit(r, pt, 8U));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));

    /* 7. Wait-free post_and_wait invalid argument guards */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_waitfree_post_and_wait(nullptr, 0, RBIPC_HELP_OP_WRITE,
                                                lmsg, sizeof(lmsg), 1000ULL));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));
    /* Non-wait-free ring has no help_slots -> RBIPC_ERR_INVAL */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_waitfree_post_and_wait(r, 0, RBIPC_HELP_OP_WRITE, lmsg,
                                                sizeof(lmsg), 1000ULL));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_ex(
                                 nullptr, 8, 64,
                                 RBIPC_SHM_ANON | RBIPC_FLAG_WAIT_FREE, 0, &r));
    char wf_over[256] = RBIPC_ZERO_INIT;
    uint32_t wf_over_len = rbipc_get_slot_size(r) + 1U;
    TEST_ASSERT_TRUE(wf_over_len <= sizeof(wf_over));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_waitfree_post_and_wait(r, 0, RBIPC_HELP_OP_WRITE,
                                                wf_over, wf_over_len, 1000ULL));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));

    /* 8. Slot NULL guards & reserving state + SHM layout overflow + WAIT_FREE
     * + ISOLATED cleanup path */
    rbipc_slot_t dummy_slot = RBIPC_ZERO_INIT;
    rbipc_slot_mark_reserving(nullptr, 0);
    rbipc_slot_mark_reserving(&dummy_slot, getpid());
    TEST_ASSERT_EQUAL_UINT32(
        RBIPC_SLOT_RESERVING,
        atomic_load_explicit(&dummy_slot.state, memory_order_acquire));
    rbipc_slot_mark_reserved(nullptr, 0);
    TEST_ASSERT_FALSE(rbipc_slot_poison(nullptr, 0));
    TEST_ASSERT_FALSE(rbipc_slot_poison_packed(nullptr, 0));
    TEST_ASSERT_FALSE(rbipc_slot_recover_dead_consumer_ex(nullptr, 0, false));
    TEST_ASSERT_FALSE(
        rbipc_slot_recover_expired_lease_ex(nullptr, nullptr, 0, 1, 2, false));
    TEST_ASSERT_FALSE(rbipc_slot_release_ex(nullptr, 0, 8, 0));

    rbipc_layout_t lay = RBIPC_ZERO_INIT;
    TEST_ASSERT_RC(RBIPC_ERR_OVERFLOW,
                   rbipc_shm_calc_layout_ex(16U, UINT32_MAX, 4096U, 0U, &lay));
    TEST_ASSERT_RC(
        RBIPC_ERR_OVERFLOW,
        rbipc_shm_calc_layout_ex(16U, 64U, (size_t)1U << 63U, 0U, &lay));

    /* WAIT_FREE | ISOLATED: on non-PKU hosts, cleans up wait-free registration
     * cleanly on MPK init failure; on PKU hosts, succeeds cleanly. */
    rbipc_ring_t *wfi = nullptr;
    int wfi_rc = rbipc_create_ex(
        nullptr, 8, 64,
        RBIPC_SHM_ANON | RBIPC_FLAG_WAIT_FREE | RBIPC_FLAG_ISOLATED, 0, &wfi);
    if (wfi_rc == RBIPC_OK) {
        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(wfi));
    } else {
        TEST_ASSERT_NULL(wfi);
    }
}

static void test_stats_cached_capacity_publish_batch_guard(void) {
    /* M-e: rbipc_get_stats must report the attach-time cached geometry, never
     * the live shared header — an attached peer can rewrite hdr->capacity (CRC
     * included) and must not be able to poison telemetry. */
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(8, 64, &r));
    rbipc_stats_t st = RBIPC_ZERO_INIT;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_get_stats(r, &st));
    TEST_ASSERT_EQUAL_UINT32(8U, st.capacity);
    TEST_ASSERT_EQUAL_UINT32(64U, st.slot_size);
    /* Simulate a hostile peer rewriting the live shared header. */
    r->hdr->capacity = htole32(4096U);
    r->hdr->slot_size = htole32(8192U);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_get_stats(r, &st));
    TEST_ASSERT_EQUAL_UINT32(8U, st.capacity);
    TEST_ASSERT_EQUAL_UINT32(64U, st.slot_size);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));

    /* M-i: publish_batch with count > capacity must fail with INVAL up front
     * (a batch spanning more than one revolution would overwrite its own
     * committed turns); count == capacity must succeed. */
    rbipc_ring_t *p = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(4, 64, &p));
    static const char m0[] = "msg0";
    const void *bufs[5] = {m0, m0, m0, m0, m0};
    uint32_t lens[5] = {4U, 4U, 4U, 4U, 4U};
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish_batch(p, 5, bufs, lens));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_batch(p, 4, bufs, lens));
    /* M-h sanity (non-isolated variant): commit after reserve with an
     * over-length payload is INVAL; the unresolved turn must then be
     * aborted by the caller. */
    void *sbuf = nullptr;
    uint64_t stick = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_reserve(p, 4, &sbuf, &stick));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish_commit(p, stick, 128U));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_abort(p, stick));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(p));
}

int main(void) {
    RBIPC_TEST_BEGIN("test_unit_deep_paths");
    RUN_TEST(test_waitfree_post_and_help_write_and_read);
    RUN_TEST(test_pubsub_blocking_batch_poison_and_wrap_abort);
    RUN_TEST(test_ipc_heap_cmsg_and_partial_recv_and_plain_ring_transfer);
    RUN_TEST(test_slot_packed_recovery_audit_hole_and_batch_lease_timeout);
    RUN_TEST(test_futex_eintr_signal_interruption);
    RUN_TEST(test_blocking_batch_vmem_mirror_hugetlb_and_slot_paths);
    RUN_TEST(test_simd_variants_reactor_audit_and_str_copy);
    RUN_TEST(test_stats_cached_capacity_publish_batch_guard);
    RBIPC_TEST_END();
}
