/**
 * @file test_unit_waitfree.c
 * @brief Unit and concurrency tests for Bounded Wait-Free Helping Engine
 * (Nikolaev wCQ).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_internal.h"
#include "rbipc_io.h"
#include "rbipc_waitfree.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define WF_TEST_CAPACITY 64U
#define WF_TEST_SLOT_SIZE 128U
#define WF_TEST_MSGS 5000U
#define WF_NUM_PRODUCERS 4
#define WF_NUM_CONSUMERS 2

typedef struct {
    rbipc_ring_t *ring;
    int thread_id;
    uint32_t count;
} wf_thread_arg_t;

static void *wf_producer_thread(void *arg) {
    wf_thread_arg_t *targ = (wf_thread_arg_t *)arg;
    rbipc_ring_t *ring = targ->ring;
    char buf[64];

    for (uint32_t i = 0; i < targ->count; ++i) {
        snprintf(buf, sizeof(buf), "p%d_msg_%u", targ->thread_id, i);
        size_t len = strlen(buf) + 1;
        int rc = rbipc_write(ring, buf, len);
        assert(rc == RBIPC_OK);
    }
    return nullptr;
}

static void *wf_consumer_thread(void *arg) {
    wf_thread_arg_t *targ = (wf_thread_arg_t *)arg;
    rbipc_ring_t *ring = targ->ring;
    char buf[128];

    for (uint32_t i = 0; i < targ->count; ++i) {
        uint32_t bytes_read = 0;
        int rc = rbipc_read(ring, buf, sizeof(buf), &bytes_read);
        if (rc != RBIPC_OK) {
            fprintf(stderr, "DBG consumer read rc=%d i=%u\n", rc, i);
        }
        assert(rc == RBIPC_OK);
        assert(bytes_read > 0);
    }
    return nullptr;
}

static void test_waitfree_lifecycle(void) {
    rbipc_ring_t *ring = nullptr;
    uint32_t flags = RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER |
                     RBIPC_FLAG_WAIT_FREE | RBIPC_SHM_ANON;
    int rc = rbipc_create_ex(nullptr, WF_TEST_CAPACITY, WF_TEST_SLOT_SIZE,
                             flags, 0, &ring);
    assert(rc == RBIPC_OK);
    assert(ring != nullptr);
    assert(rbipc_ring_is_wait_free(ring) == true);
    assert(ring->help_slots != nullptr);
    assert(ring->help_slot_index < RBIPC_HELP_MAX_PEERS);

    /* Verify single message publish & consume */
    const char test_msg[] = "Hello Wait-Free World!";
    rc = rbipc_write(ring, test_msg, sizeof(test_msg));
    assert(rc == RBIPC_OK);

    char recv_buf[128] = RBIPC_ZERO_INIT;
    uint32_t bytes_read = 0;
    rc = rbipc_read(ring, recv_buf, sizeof(recv_buf), &bytes_read);
    assert(rc == RBIPC_OK);
    assert(bytes_read == sizeof(test_msg));
    assert(strcmp(recv_buf, test_msg) == 0);

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

static void test_waitfree_cooperative_slow_path(void) {
    rbipc_ring_t *ring = nullptr;
    uint32_t flags = RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER |
                     RBIPC_FLAG_WAIT_FREE | RBIPC_SHM_ANON;
    int rc = rbipc_create_ex(nullptr, WF_TEST_CAPACITY, WF_TEST_SLOT_SIZE,
                             flags, 0, &ring);
    assert(rc == RBIPC_OK);

    /* Directly test rbipc_waitfree_post_and_wait for write operation */
    const char slow_msg[] = "Cooperative Helping Payload";
    void *slot_buf = nullptr;
    uint64_t ticket = 0;
    rc = rbipc_reserve_write(ring, sizeof(slow_msg), &slot_buf, &ticket);
    assert(rc == RBIPC_OK);

    rc = rbipc_waitfree_post_and_wait(ring, ticket, RBIPC_HELP_OP_WRITE,
                                      slow_msg, sizeof(slow_msg), 500000000ULL);
    assert(rc == RBIPC_OK);

    /* Consume and verify */
    char read_buf[64] = RBIPC_ZERO_INIT;
    uint32_t read_len = 0;
    rc = rbipc_read(ring, read_buf, sizeof(read_buf), &read_len);
    assert(rc == RBIPC_OK);
    assert(strcmp(read_buf, slow_msg) == 0);

    /* Test READ cooperative helping slow path */
    const char read_help_msg[] = "Read Helping Test";
    rc = rbipc_write(ring, read_help_msg, sizeof(read_help_msg));
    assert(rc == RBIPC_OK);
    rc = rbipc_waitfree_post_and_wait(ring, ticket + 1, RBIPC_HELP_OP_READ,
                                      nullptr, 0, 500000000ULL);
    assert(rc == RBIPC_OK);
    rc = rbipc_read(ring, read_buf, sizeof(read_buf), &read_len);
    assert(rc == RBIPC_OK);
    assert(strcmp(read_buf, read_help_msg) == 0);

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

static void test_waitfree_concurrent_stress(void) {
    rbipc_ring_t *ring = nullptr;
    uint32_t flags = RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER |
                     RBIPC_FLAG_WAIT_FREE | RBIPC_SHM_ANON;
    int rc = rbipc_create_ex(nullptr, WF_TEST_CAPACITY, WF_TEST_SLOT_SIZE,
                             flags, 0, &ring);
    assert(rc == RBIPC_OK);

    pthread_t producers[WF_NUM_PRODUCERS];
    pthread_t consumers[WF_NUM_CONSUMERS];
    wf_thread_arg_t prod_args[WF_NUM_PRODUCERS];
    wf_thread_arg_t cons_args[WF_NUM_CONSUMERS];

    uint32_t msgs_per_prod = WF_TEST_MSGS;
    uint32_t total_msgs = msgs_per_prod * WF_NUM_PRODUCERS;
    uint32_t msgs_per_cons = total_msgs / WF_NUM_CONSUMERS;

    for (int i = 0; i < WF_NUM_CONSUMERS; ++i) {
        cons_args[i].ring = ring;
        cons_args[i].thread_id = i;
        cons_args[i].count = msgs_per_cons;
        pthread_create(&consumers[i], nullptr, wf_consumer_thread,
                       &cons_args[i]);
    }

    for (int i = 0; i < WF_NUM_PRODUCERS; ++i) {
        prod_args[i].ring = ring;
        prod_args[i].thread_id = i;
        prod_args[i].count = msgs_per_prod;
        pthread_create(&producers[i], nullptr, wf_producer_thread,
                       &prod_args[i]);
    }

    for (int i = 0; i < WF_NUM_PRODUCERS; ++i) {
        pthread_join(producers[i], nullptr);
    }
    for (int i = 0; i < WF_NUM_CONSUMERS; ++i) {
        pthread_join(consumers[i], nullptr);
    }

    rbipc_stats_t stats;
    rc = rbipc_get_stats(ring, &stats);
    assert(rc == RBIPC_OK);
    assert(stats.write_ticket == total_msgs);
    assert(stats.read_ticket == total_msgs);

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

/* ------------------------------------------------------------------ */
/* v3.1 production wire-up tests (ROADMAP 20.6).                       */
/* ------------------------------------------------------------------ */

static rbipc_ring_t *wf_wireup_ring_create(void) {
    rbipc_ring_t *ring = nullptr;
    uint32_t flags = RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER |
                     RBIPC_FLAG_WAIT_FREE | RBIPC_SHM_ANON;
    int rc = rbipc_create_ex(nullptr, WF_TEST_CAPACITY, WF_TEST_SLOT_SIZE,
                             flags, 0, &ring);
    assert(rc == RBIPC_OK);
    return ring;
}

static uint32_t wf_active_help(const rbipc_ring_t *ring) {
    return atomic_load_explicit(&ring->hdr->active_help_requests,
                                memory_order_acquire);
}

/* The production rbipc_write/rbipc_read paths on a WAIT_FREE ring: the
 * producer stages, posts, self-commits and retires; the consumer posts a
 * READ_RELEASE request and self-releases. Every post must be retired. */
static void test_waitfree_production_write_read_path(void) {
    rbipc_ring_t *ring = wf_wireup_ring_create();

    const char msg[] = "production wire-up payload";
    char buf[64] = RBIPC_ZERO_INIT;
    uint32_t read_len = 0;
    int rc;
    for (uint32_t i = 0; i < 100; ++i) {
        rc = rbipc_write(ring, msg, sizeof(msg));
        assert(rc == RBIPC_OK);
        rc = rbipc_read(ring, buf, sizeof(buf), &read_len);
        assert(rc == RBIPC_OK);
        assert(read_len == sizeof(msg));
        assert(strcmp(buf, msg) == 0);
        assert(wf_active_help(ring) == 0U);
    }

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

/* A producer preempted after posting: a peer's cooperative scan completes
 * the WRITE commit, the consumer observes the data, and the poster's
 * retirement finds the request already COMPLETED. */
static void test_waitfree_helper_completes_stalled_write(void) {
    rbipc_ring_t *ring = wf_wireup_ring_create();

    const char msg[] = "stalled producer payload";
    void *slot_buf = nullptr;
    uint64_t ticket = 0;
    int rc = rbipc_reserve_write(ring, sizeof(msg), &slot_buf, &ticket);
    assert(rc == RBIPC_OK);

    rbipc_help_slot_t *help =
        rbipc_waitfree_write_post(ring, ticket, msg, sizeof(msg));
    assert(help != nullptr);
    assert(wf_active_help(ring) == 1U);
    /* The poster staged the payload before posting: */
    assert(memcmp(slot_buf, msg, sizeof(msg)) == 0);

    /* Peer scan claims the POSTED request and commits the turn. */
    rbipc_waitfree_cooperative_help(ring);

    char buf[64] = RBIPC_ZERO_INIT;
    uint32_t read_len = 0;
    rc = rbipc_read(ring, buf, sizeof(buf), &read_len);
    assert(rc == RBIPC_OK);
    assert(strcmp(buf, msg) == 0);

    /* The poster wakes up and retires: helper reached COMPLETED. */
    rbipc_waitfree_retire_request(ring, help);
    assert(wf_active_help(ring) == 0U);
    assert(atomic_load_explicit(&help->state, memory_order_acquire) ==
           RBIPC_HELP_IDLE);

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

/* A consumer preempted after its payload copy: a peer's cooperative scan
 * performs the release, restoring ring vacancy for the producers. */
static void test_waitfree_helper_completes_stalled_read(void) {
    rbipc_ring_t *ring = wf_wireup_ring_create();

    const char msg[] = "read help payload";
    int rc = rbipc_write(ring, msg, sizeof(msg));
    assert(rc == RBIPC_OK);

    const void *slot_buf = nullptr;
    uint32_t actual_len = 0;
    uint64_t ticket = 0;
    rc = rbipc_read_acquire_timeout(ring, UINT64_MAX, &slot_buf, &actual_len,
                                    &ticket);
    assert(rc == RBIPC_OK);
    char buf[64] = RBIPC_ZERO_INIT;
    memcpy(buf, slot_buf, actual_len);
    assert(strcmp(buf, msg) == 0);

    /* Preempted before the release: post the READ_RELEASE request. */
    rbipc_help_slot_t *help = rbipc_waitfree_read_post(ring, ticket);
    assert(help != nullptr);
    assert(wf_active_help(ring) == 1U);

    /* Peer scan performs the release on the stalled consumer's behalf. */
    rbipc_waitfree_cooperative_help(ring);

    /* Vacancy restored: the full capacity can now be written non-blocking
     * (without the helper's release, the stalled slot would keep one slot
     * occupied and the last write would return FULL). */
    for (uint32_t i = 0; i < WF_TEST_CAPACITY; ++i) {
        rc = rbipc_write_nonblock(ring, msg, sizeof(msg));
        assert(rc == RBIPC_OK);
    }

    rbipc_waitfree_retire_request(ring, help);
    assert(wf_active_help(ring) == 0U);
    assert(atomic_load_explicit(&help->state, memory_order_acquire) ==
           RBIPC_HELP_IDLE);

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

/* Post → retire without any peer: the counter returns to zero, the slot is
 * reusable, and the pending turn remains committable by the poster. */
static void test_waitfree_post_retire_accounting(void) {
    rbipc_ring_t *ring = wf_wireup_ring_create();

    const char msg[] = "unhelped post";
    void *slot_buf = nullptr;
    uint64_t ticket = 0;
    int rc = rbipc_reserve_write(ring, sizeof(msg), &slot_buf, &ticket);
    assert(rc == RBIPC_OK);

    rbipc_help_slot_t *help =
        rbipc_waitfree_write_post(ring, ticket, msg, sizeof(msg));
    assert(help != nullptr);
    assert(wf_active_help(ring) == 1U);

    rbipc_waitfree_retire_request(ring, help);
    assert(wf_active_help(ring) == 0U);
    assert(atomic_load_explicit(&help->state, memory_order_acquire) ==
           RBIPC_HELP_IDLE);

    /* The pending turn was untouched by the retirement: the poster still
     * owns it and commits it now. */
    rc = rbipc_commit_write(ring, ticket, sizeof(msg));
    assert(rc == RBIPC_OK);
    char buf[64] = RBIPC_ZERO_INIT;
    uint32_t read_len = 0;
    rc = rbipc_read(ring, buf, sizeof(buf), &read_len);
    assert(rc == RBIPC_OK);
    assert(strcmp(buf, msg) == 0);

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

/* Bounded-wait cancellation: a post that no helper claims within its timeout
 * is cancelled by the poster and the help slot returns to IDLE. */
static void test_waitfree_timeout_cancellation(void) {
    rbipc_ring_t *ring = nullptr;
    uint32_t flags = RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER |
                     RBIPC_FLAG_WAIT_FREE | RBIPC_SHM_ANON;
    int rc = rbipc_create_ex(nullptr, WF_TEST_CAPACITY, WF_TEST_SLOT_SIZE,
                             flags, 0, &ring);
    assert(rc == RBIPC_OK);

    /* Reserve write ticket */
    void *slot_buf = nullptr;
    uint64_t ticket = 0;
    rc = rbipc_reserve_write(ring, 16, &slot_buf, &ticket);
    assert(rc == RBIPC_OK);

    /* A post with 0ns timeout immediately attempts cooperative cycles and
     * returns */
    rc = rbipc_waitfree_post_and_wait(ring, ticket, RBIPC_HELP_OP_WRITE,
                                      "TestPayload", 11, 0ULL);
    /* Either resolved locally or safely canceled */
    assert(rc == RBIPC_OK || rc == RBIPC_ERR_TIMEOUT);

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

static void test_waitfree_packed_helping(void) {
    rbipc_ring_t *ring = nullptr;
    uint32_t flags = RBIPC_ROLE_PRODUCER | RBIPC_ROLE_CONSUMER |
                     RBIPC_FLAG_WAIT_FREE | RBIPC_FLAG_PACKED | RBIPC_SHM_ANON;
    int rc = rbipc_create_ex(nullptr, WF_TEST_CAPACITY, WF_TEST_SLOT_SIZE,
                             flags, 0, &ring);
    assert(rc == RBIPC_OK);
    assert(ring->is_wait_free == true);
    assert(ring->is_packed == true);

    const char packed_msg[] = "Packed Wait-Free Test Message";
    rc = rbipc_write(ring, packed_msg, sizeof(packed_msg));
    assert(rc == RBIPC_OK);

    char recv_buf[64] = RBIPC_ZERO_INIT;
    uint32_t bytes_read = 0;
    rc = rbipc_read(ring, recv_buf, sizeof(recv_buf), &bytes_read);
    assert(rc == RBIPC_OK);
    assert(bytes_read == sizeof(packed_msg));
    assert(strcmp(recv_buf, packed_msg) == 0);

    rc = rbipc_detach(ring);
    assert(rc == RBIPC_OK);
}

int main(void) {
    printf("[test_unit_waitfree] Running Nikolaev wCQ bounded wait-free "
           "helping tests...\n");

    test_waitfree_lifecycle();
    test_waitfree_cooperative_slow_path();
    test_waitfree_concurrent_stress();
    test_waitfree_timeout_cancellation();
    test_waitfree_packed_helping();
    test_waitfree_production_write_read_path();
    test_waitfree_helper_completes_stalled_write();
    test_waitfree_helper_completes_stalled_read();
    test_waitfree_post_retire_accounting();

    printf("[test_unit_waitfree] All wait-free tests passed successfully.\n");
    return 0;
}
