/**
 * @file test_unit_reactor.c
 * @brief Unit tests for asynchronous eventfd and epoll reactor integration
 * (Point 3.2).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_cstd.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>

#define REACTOR_RING_NAME "/test_reactor_ring"
#define REACTOR_CAPACITY 64
#define REACTOR_SLOT_SIZE 128

static void test_reactor_eventfd_lifecycle(void) {
    rbipc_destroy(REACTOR_RING_NAME);

    rbipc_ring_t *ring = nullptr;
    int rc = rbipc_create(REACTOR_RING_NAME, REACTOR_CAPACITY,
                          REACTOR_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    int out_fd = -1;
    assert(rbipc_get_eventfd(ring, &out_fd) == RBIPC_ERR_NOTSUP);

    rc = rbipc_enable_eventfd(ring, &out_fd);
    assert(rc == RBIPC_OK);
    assert(out_fd >= 0);

    int out_fd2 = -1;
    rc = rbipc_get_eventfd(ring, &out_fd2);
    assert(rc == RBIPC_OK);
    assert(out_fd2 == out_fd);

    /* Idempotent enable */
    int out_fd3 = -1;
    rc = rbipc_enable_eventfd(ring, &out_fd3);
    assert(rc == RBIPC_OK);
    assert(out_fd3 == out_fd);

    /* Drain on empty should succeed */
    rc = rbipc_eventfd_drain(ring);
    assert(rc == RBIPC_OK);

    /* Verify eventfd_waiters is tracked in shared memory via public telemetry
     */
    rbipc_ring_t *peer = nullptr;
    rc = rbipc_attach(REACTOR_RING_NAME, &peer);
    assert(rc == RBIPC_OK);

    rbipc_stats_t stats_before;
    assert(rbipc_get_stats(peer, &stats_before) == RBIPC_OK);
    assert(stats_before.eventfd_waiters == 1);

    /* Detaching the ring with the enabled eventfd should clean up fd and
     * decrement waiters */
    rbipc_detach(ring);

    rbipc_stats_t stats_after;
    assert(rbipc_get_stats(peer, &stats_after) == RBIPC_OK);
    assert(stats_after.eventfd_waiters == 0);

    rbipc_detach(peer);
    rbipc_destroy(REACTOR_RING_NAME);
}

static void test_reactor_epoll_integration(void) {
    rbipc_destroy(REACTOR_RING_NAME);

    rbipc_ring_t *ring = nullptr;
    int rc = rbipc_create(REACTOR_RING_NAME, REACTOR_CAPACITY,
                          REACTOR_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    int event_fd = -1;
    rc = rbipc_enable_eventfd(ring, &event_fd);
    assert(rc == RBIPC_OK);
    assert(event_fd >= 0);

    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    assert(epoll_fd >= 0);

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = event_fd;
    assert(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, event_fd, &ev) == 0);

    struct epoll_event events[4];
    /* 1. epoll_wait should return 0 before any commits */
    int n = epoll_wait(epoll_fd, events, 4, 0);
    assert(n == 0);

    /* 2. Write and commit a message */
    void *buf = nullptr;
    uint64_t ticket = 0;
    rc = rbipc_reserve_write(ring, 14, &buf, &ticket);
    assert(rc == RBIPC_OK);
    memcpy(buf, "rbipc_reactor_payload", 14);
    rc = rbipc_commit_write(ring, ticket, 14);
    assert(rc == RBIPC_OK);

    /* 3. epoll_wait should return 1 event */
    n = epoll_wait(epoll_fd, events, 4, 50);
    assert(n == 1);
    assert(events[0].data.fd == event_fd);

    /* 4. Drain eventfd */
    assert(rbipc_eventfd_drain(ring) == RBIPC_OK);
    n = epoll_wait(epoll_fd, events, 4, 0);
    assert(n == 0);

    /* 5. Acquire and release */
    const void *rbuf = nullptr;
    uint32_t rlen = 0;
    uint64_t rticket = 0;
    rc = rbipc_read_acquire(ring, &rbuf, &rlen, &rticket);
    assert(rc == RBIPC_OK);
    assert(rlen == 14);
    rc = rbipc_read_release(ring, rticket);
    assert(rc == RBIPC_OK);

    /* 6. Release slot should trigger eventfd */
    n = epoll_wait(epoll_fd, events, 4, 50);
    assert(n == 1);
    assert(rbipc_eventfd_drain(ring) == RBIPC_OK);

    /* 7. Batch commit triggers eventfd */
    rbipc_iovec_t iovecs[4];
    uint32_t reserved = 0;
    rc = rbipc_reserve_write_batch(ring, 4, iovecs, &reserved);
    assert(rc == RBIPC_OK && reserved == 4);
    uint64_t tickets[4] = {iovecs[0].ticket, iovecs[1].ticket, iovecs[2].ticket,
                           iovecs[3].ticket};
    uint32_t lens[4] = {8, 8, 8, 8};
    rc = rbipc_commit_write_batch(ring, 4, tickets, lens);
    assert(rc == RBIPC_OK);

    n = epoll_wait(epoll_fd, events, 4, 50);
    assert(n == 1);
    assert(rbipc_eventfd_drain(ring) == RBIPC_OK);

    /* Batch release triggers eventfd */
    rbipc_rovec_t rovecs[4];
    uint32_t acquired = 0;
    rc = rbipc_read_acquire_batch(ring, 4, rovecs, &acquired);
    assert(rc == RBIPC_OK && acquired == 4);
    uint64_t rel_tickets[4] = {rovecs[0].ticket, rovecs[1].ticket,
                               rovecs[2].ticket, rovecs[3].ticket};
    rc = rbipc_read_release_batch(ring, 4, rel_tickets);
    assert(rc == RBIPC_OK);

    n = epoll_wait(epoll_fd, events, 4, 50);
    assert(n == 1);
    assert(rbipc_eventfd_drain(ring) == RBIPC_OK);

    /* 8. Shutdown triggers eventfd */
    rc = rbipc_signal_shutdown(ring);
    assert(rc == RBIPC_OK);
    n = epoll_wait(epoll_fd, events, 4, 50);
    assert(n == 1);

    close(epoll_fd);
    rbipc_detach(ring);
    rbipc_destroy(REACTOR_RING_NAME);
}

static void test_reactor_external_eventfd_and_negative_paths(void) {
    rbipc_destroy(REACTOR_RING_NAME);
    rbipc_ring_t *ring = nullptr;
    int rc = rbipc_create(REACTOR_RING_NAME, REACTOR_CAPACITY,
                          REACTOR_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    int fd = -1;
    /* Parameter validations */
    assert(rbipc_enable_eventfd(nullptr, &fd) == RBIPC_ERR_INVAL);
    assert(rbipc_enable_eventfd(ring, nullptr) == RBIPC_ERR_INVAL);
    assert(rbipc_set_eventfd(nullptr, 3) == RBIPC_ERR_INVAL);
    assert(rbipc_set_eventfd(ring, -1) == RBIPC_ERR_INVAL);

    /* Regression (BUG-10): only kernel eventfd objects may be bound — the
     * reactor's signal path writes 8 bytes into the bound descriptor, so a
     * non-eventfd fd (here: a memfd) must be rejected with RBIPC_ERR_INVAL
     * instead of being corrupted on the first producer wakeup. */
    int bogus = memfd_create("not-an-eventfd", 0);
    assert(bogus >= 0);
    assert(rbipc_set_eventfd(ring, bogus) == RBIPC_ERR_INVAL);
    assert(rbipc_get_eventfd(ring, &fd) == RBIPC_ERR_NOTSUP && fd == -1);
    close(bogus);

    assert(rbipc_get_eventfd(nullptr, &fd) == RBIPC_ERR_INVAL);
    assert(rbipc_get_eventfd(ring, nullptr) == RBIPC_ERR_INVAL);
    assert(rbipc_eventfd_drain(nullptr) == RBIPC_ERR_INVAL);
    assert(rbipc_eventfd_drain(ring) == RBIPC_ERR_NOTSUP);

    /* External eventfd binding */
    int ext_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(ext_fd >= 0);

    assert(rbipc_set_eventfd(ring, ext_fd) == RBIPC_OK);
    int check_fd = -1;
    assert(rbipc_get_eventfd(ring, &check_fd) == RBIPC_OK &&
           check_fd == ext_fd);

    rbipc_stats_t stats;
    assert(rbipc_get_stats(ring, &stats) == RBIPC_OK);
    assert(stats.eventfd_waiters == 1);

    /* Signal via commit_write */
    void *wbuf = nullptr;
    uint64_t ticket = 0;
    assert(rbipc_reserve_write(ring, 8, &wbuf, &ticket) == RBIPC_OK);
    memcpy(wbuf, "12345678", 8);
    assert(rbipc_commit_write(ring, ticket, 8) == RBIPC_OK);

    /* Verify notification on external fd */
    uint64_t counter = 0;
    ssize_t n = read(ext_fd, &counter, sizeof(counter));
    assert(n == sizeof(counter) && counter >= 1);

    /* Drain via API */
    assert(rbipc_eventfd_drain(ring) == RBIPC_OK);

    /* Replace external eventfd with internally owned eventfd */
    int owned_fd = -1;
    assert(rbipc_enable_eventfd(ring, &owned_fd) == RBIPC_OK);
    /* Note: when already has eventfd (external), enable returns existing fd */
    assert(owned_fd == ext_fd);

    /* Detach ring; external fd must NOT be closed */
    rbipc_detach(ring);
    assert(fcntl(ext_fd, F_GETFD) != -1);
    close(ext_fd);

    /* Now test replacing owned eventfd with external eventfd */
    assert(rbipc_attach(REACTOR_RING_NAME, &ring) == RBIPC_OK);
    assert(rbipc_enable_eventfd(ring, &owned_fd) == RBIPC_OK);
    assert(owned_fd >= 0);

    int ext_fd2 = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(ext_fd2 >= 0);
    assert(rbipc_set_eventfd(ring, ext_fd2) == RBIPC_OK);
    /* Previous owned fd should have been closed */
    assert(fcntl(owned_fd, F_GETFD) == -1 && errno == EBADF);

    rbipc_detach(ring);
    /* ext_fd2 must remain open after detach */
    assert(fcntl(ext_fd2, F_GETFD) != -1);
    close(ext_fd2);

    rbipc_destroy(REACTOR_RING_NAME);
}

static void test_reactor_napi_coalescing(void) {
    rbipc_destroy(REACTOR_RING_NAME);
    rbipc_ring_t *ring = nullptr;
    int rc = rbipc_create(REACTOR_RING_NAME, REACTOR_CAPACITY,
                          REACTOR_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    int efd = -1;
    assert(rbipc_enable_eventfd(ring, &efd) == RBIPC_OK);

    /* Commit a burst of 16 messages without draining: NAPI edge-coalescing
     * must issue only ONE write(eventfd, &1, 8) syscall for the entire burst.
     */
    for (int i = 0; i < 16; ++i) {
        uint64_t payload = (uint64_t)i;
        assert(rbipc_write(ring, &payload, sizeof(payload)) == RBIPC_OK);
    }

    /* Telemetry must still report the exact waiter count (masking latch bit).
     */
    rbipc_stats_t stats;
    assert(rbipc_get_stats(ring, &stats) == RBIPC_OK);
    assert(stats.eventfd_waiters == 1);

    /* Raw read of eventfd must observe coalesced counter == 1, not 16. */
    uint64_t count = 0;
    ssize_t n = read(efd, &count, sizeof(count));
    assert(n == (ssize_t)sizeof(count) && count == 1);

    /* Re-arm via rbipc_eventfd_drain() and verify the next commit signals
     * again. */
    assert(rbipc_eventfd_drain(ring) == RBIPC_OK);
    uint64_t next_val = 99;
    assert(rbipc_write(ring, &next_val, sizeof(next_val)) == RBIPC_OK);
    count = 0;
    n = read(efd, &count, sizeof(count));
    assert(n == (ssize_t)sizeof(count) && count == 1);

    rbipc_detach(ring);
    rbipc_destroy(REACTOR_RING_NAME);
}

int main(void) {
    printf(
        "[test_unit_reactor] Running asynchronous eventfd reactor tests...\n");
    test_reactor_eventfd_lifecycle();
    test_reactor_epoll_integration();
    test_reactor_external_eventfd_and_negative_paths();
    test_reactor_napi_coalescing();
    printf("[test_unit_reactor] All tests passed successfully.\n");
    return 0;
}
