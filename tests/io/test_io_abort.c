/**
 * @file test_io_abort.c
 * @brief Test write abort behavior and recovery
 */

#include "rbipc.h"
#include "rbipc_cstd.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    rbipc_ring_t *ring;
    int rc;
    uint64_t ticket;
} abort_waiter_t;

static void *abort_waiter_worker(void *arg) {
    abort_waiter_t *w = (abort_waiter_t *)arg;
    const void *buf = nullptr;
    uint32_t len = 0;
    w->rc = rbipc_read_acquire_timeout(w->ring, 2000000000ULL, &buf, &len,
                                       &w->ticket);
    return nullptr;
}

int main(void) {
    printf("[test_io_abort] Running tests...\n");

    rbipc_ring_t *ring = nullptr;
    int rc = rbipc_create(nullptr, 8, 128, &ring);
    assert(rc == RBIPC_OK);

    /* Negative argument check */
    assert(rbipc_abort_write(nullptr, 0) == RBIPC_ERR_INVAL);

    /* 1. Normal write */
    void *w_buf = nullptr;
    uint64_t ticket0 = 0;
    rc = rbipc_reserve_write(ring, 32, &w_buf, &ticket0);
    assert(rc == RBIPC_OK);
    memcpy(w_buf, "MSG_0", sizeof("MSG_0"));
    rc = rbipc_commit_write(ring, ticket0, 32);
    assert(rc == RBIPC_OK);

    /* Aborting already committed ticket must fail with RBIPC_ERR_BUSY */
    assert(rbipc_abort_write(ring, ticket0) == RBIPC_ERR_BUSY);

    /* 2. Aborted write */
    uint64_t ticket1 = 0;
    rc = rbipc_reserve_write(ring, 32, &w_buf, &ticket1);
    assert(rc == RBIPC_OK);
    /* Decide to abort */
    rc = rbipc_abort_write(ring, ticket1);
    assert(rc == RBIPC_OK);

    /* 3. Normal write again */
    uint64_t ticket2 = 0;
    rc = rbipc_reserve_write(ring, 32, &w_buf, &ticket2);
    assert(rc == RBIPC_OK);
    memcpy(w_buf, "MSG_2", sizeof("MSG_2"));
    rc = rbipc_commit_write(ring, ticket2, 32);
    assert(rc == RBIPC_OK);

    /* Consumer side */
    const void *r_buf = nullptr;
    uint32_t r_len = 0;
    uint64_t r_ticket = 0;

    /* Read MSG_0 */
    rc = rbipc_read_acquire(ring, &r_buf, &r_len, &r_ticket);
    assert(rc == RBIPC_OK);
    assert(r_ticket == ticket0);
    assert(strcmp((const char *)r_buf, "MSG_0") == 0);
    rbipc_read_release(ring, r_ticket);

    /* Read ticket 1: should return RBIPC_ERR_POISONED */
    rc = rbipc_read_acquire(ring, &r_buf, &r_len, &r_ticket);
    assert(rc == RBIPC_ERR_POISONED);
    assert(r_ticket == ticket1);
    /* No release: the acquire self-released the poisoned claim (Phase 20.7);
     * an explicit release here would fail closed with RBIPC_ERR_TIMEOUT. */

    /* Read MSG_2 */
    rc = rbipc_read_acquire(ring, &r_buf, &r_len, &r_ticket);
    assert(rc == RBIPC_OK);
    assert(r_ticket == ticket2);
    assert(strcmp((const char *)r_buf, "MSG_2") == 0);
    rbipc_read_release(ring, r_ticket);

    /* 4. Concurrent reader awakened by abort */
    abort_waiter_t waiter = {.ring = ring, .rc = -999, .ticket = 0};
    pthread_t th;
    assert(pthread_create(&th, nullptr, abort_waiter_worker, &waiter) == 0);

    /* Allow reader to enter futex wait on slot */
    struct timespec wait_ts = {.tv_sec = 0, .tv_nsec = 20000000L}; /* 20ms */
    nanosleep(&wait_ts, nullptr);

    uint64_t ticket3 = 0;
    rc = rbipc_reserve_write(ring, 32, &w_buf, &ticket3);
    assert(rc == RBIPC_OK);

    /* Abort while reader is waiting */
    assert(rbipc_abort_write(ring, ticket3) == RBIPC_OK);

    pthread_join(th, nullptr);
    assert(waiter.rc == RBIPC_ERR_POISONED);
    assert(waiter.ticket == ticket3);
    /* No release: the acquire self-released the poisoned claim (Phase 20.7). */

    /* 5. Convenience read (rbipc_read) encountering aborted write & wrap-around
     * recycling */
    rbipc_ring_t *wrap_ring = nullptr;
    assert(rbipc_create(nullptr, 4, 64, &wrap_ring) == RBIPC_OK);

    /* Write slot 0 */
    assert(rbipc_write(wrap_ring, "M0", 3) == RBIPC_OK);
    /* Write slot 1 then abort */
    uint64_t abort_t = 0;
    void *abort_buf = nullptr;
    assert(rbipc_reserve_write(wrap_ring, 32, &abort_buf, &abort_t) ==
           RBIPC_OK);
    assert(rbipc_abort_write(wrap_ring, abort_t) == RBIPC_OK);
    /* Write slot 2 */
    assert(rbipc_write(wrap_ring, "M2", 3) == RBIPC_OK);

    /* Read slot 0 via rbipc_read */
    char r_msg[64];
    uint32_t r_len2 = 0;
    assert(rbipc_read(wrap_ring, r_msg, sizeof(r_msg), &r_len2) == RBIPC_OK);
    assert(strcmp(r_msg, "M0") == 0);

    /* Read slot 1 via rbipc_read: must return RBIPC_ERR_POISONED and
     * auto-release */
    assert(rbipc_read(wrap_ring, r_msg, sizeof(r_msg), &r_len2) ==
           RBIPC_ERR_POISONED);

    /* Read slot 2 via rbipc_read */
    assert(rbipc_read(wrap_ring, r_msg, sizeof(r_msg), &r_len2) == RBIPC_OK);
    assert(strcmp(r_msg, "M2") == 0);

    /* Now wrap around full capacity (cap=4): write slots 3, 4, 5.
     * Slot 5 maps to slot index 1 (the aborted slot).
     * If rbipc_read did not release the poisoned slot, writing slot 5 would
     * deadlock. */
    assert(rbipc_write(wrap_ring, "M3", 3) == RBIPC_OK);
    assert(rbipc_write(wrap_ring, "M4", 3) == RBIPC_OK);
    assert(rbipc_write(wrap_ring, "M5_RECYCLED", 12) == RBIPC_OK);

    assert(rbipc_read(wrap_ring, r_msg, sizeof(r_msg), &r_len2) == RBIPC_OK);
    assert(strcmp(r_msg, "M3") == 0);
    assert(rbipc_read(wrap_ring, r_msg, sizeof(r_msg), &r_len2) == RBIPC_OK);
    assert(strcmp(r_msg, "M4") == 0);
    assert(rbipc_read(wrap_ring, r_msg, sizeof(r_msg), &r_len2) == RBIPC_OK);
    assert(strcmp(r_msg, "M5_RECYCLED") == 0);

    rbipc_detach(wrap_ring);

    /* 6. Raw acquire POISONED self-release recycles the slot across a wrap
     * (Phase 20.7 regression: the isolated-bench untrusted 8P/8C wedge). The
     * caller must NOT release: rbipc_read_acquire[_timeout] releases a claimed
     * ticket internally when the turn was poisoned. */
    rbipc_ring_t *selfrel_ring = nullptr;
    assert(rbipc_create(nullptr, 4, 64, &selfrel_ring) == RBIPC_OK);

    /* Poison turn 0 via owner abort — the same slot fingerprint the audit
     * hole healer leaves: sequence = ticket + 1, state POISONED. */
    uint64_t poison_t = 0;
    void *poison_buf = nullptr;
    assert(rbipc_reserve_write(selfrel_ring, 32, &poison_buf, &poison_t) ==
           RBIPC_OK);
    assert(rbipc_abort_write(selfrel_ring, poison_t) == RBIPC_OK);

    const void *sr_buf = nullptr;
    uint32_t sr_len = 0;
    uint64_t sr_ticket = 0;
    assert(rbipc_read_acquire(selfrel_ring, &sr_buf, &sr_len, &sr_ticket) ==
           RBIPC_ERR_POISONED);
    assert(sr_ticket == poison_t);
    /* No rbipc_read_release here — the acquire self-released the claim. */

    /* Turns 1..3, then drain so turn 4 can reserve (cap = 4). */
    for (unsigned i = 1; i <= 3; i++) {
        char name[8];
        snprintf(name, sizeof(name), "S%u", i);
        assert(rbipc_write(selfrel_ring, name, (uint32_t)(strlen(name) + 1)) ==
               RBIPC_OK);
    }
    for (unsigned i = 1; i <= 3; i++) {
        char expect[8];
        snprintf(expect, sizeof(expect), "S%u", i);
        assert(rbipc_read_acquire_timeout(selfrel_ring, 2000000000ULL, &sr_buf,
                                          &sr_len, &sr_ticket) == RBIPC_OK);
        assert(sr_len == (uint32_t)(strlen(expect) + 1));
        assert(strcmp((const char *)sr_buf, expect) == 0);
        assert(rbipc_read_release(selfrel_ring, sr_ticket) == RBIPC_OK);
    }

    /* Turn 4 lands on slot 0 — the poisoned, self-released slot. Pre-fix the
     * unreleased poison kept slot 0's sequence frozen at 1: the turn-4
     * reservation failed its ownership mark and the turn-4 acquisition below
     * waited for a sequence that could never advance (timeout). */
    assert(rbipc_write(selfrel_ring, "S4", 3) == RBIPC_OK);
    assert(rbipc_read_acquire_timeout(selfrel_ring, 2000000000ULL, &sr_buf,
                                      &sr_len, &sr_ticket) == RBIPC_OK);
    assert(sr_len == 3);
    assert(strcmp((const char *)sr_buf, "S4") == 0);
    assert(rbipc_read_release(selfrel_ring, sr_ticket) == RBIPC_OK);

    rbipc_detach(selfrel_ring);

    rbipc_detach(ring);
    printf("[test_io_abort] All tests passed successfully.\n");
    return 0;
}
