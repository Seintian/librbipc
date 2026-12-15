/**
 * @file test_unit_abi_geometry.c
 * @brief Multi-ABI-geometry & false-sharing invariant verification suite.
 *
 * @details Validates not only functional correctness across cache-line
 *          geometries (@c RBIPC_CACHE_LINE = 64 B and 128 B), but also the
 *          hardware-coherency symptoms that silently degrade latency and
 *          throughput:
 *          1. Zero false sharing across all 9 contention domains in
 *             @c rbipc_shm_header_t (compile-time and live mmap addresses).
 *          2. >= 2x @c RBIPC_CACHE_LINE L2 spatial-prefetcher guard separation
 *             between @c write_ticket, @c read_ticket, and @c futex_seq.
 *          3. Zero cache-line straddling and strict natural alignment on every
 *             atomic field in @c rbipc_shm_header_t and @c rbipc_slot_t.
 *          4. Per-thread FastForward shadow ticket isolation
 *             (@c rbipc_io_tls_shadow keyed by monotonic @c handle_id) across
 *             handle lifecycle reuse and sibling threads.
 *          5. Control-region boundary isolation between @c header, @c slots,
 *             @c help_slots, @c soa_seqs, @c soa_lens, and @c data_map.
 *          6. Cross-geometry ABI mismatch rejection (64 B vs 128 B CRC fold).
 *          7. Concurrent multi-thread ping-pong & adjacent-slot stress across
 *             AoS, Packed, SoA, and Wait-Free modes under the active geometry.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_abi.h"
#include "rbipc_arch.h"
#include "rbipc_cstd.h"
#include "rbipc_internal.h"
#include "rbipc_io.h"
#include "rbipc_waitfree.h"

#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GEOM_RING_NAME "/test_abi_geometry_ring"
#define GEOM_CAPACITY 64U
#define GEOM_SLOT_SIZE 64U
#define GEOM_STRESS_ITERS 20000U

static uintptr_t cache_line_of(const void *ptr) {
    return (uintptr_t)ptr / (uintptr_t)RBIPC_CACHE_LINE;
}

static void assert_no_straddle(const void *ptr, size_t sz, size_t align) {
    uintptr_t addr = (uintptr_t)ptr;
    assert((addr % align) == 0U);
    assert(((addr % (uintptr_t)RBIPC_CACHE_LINE) + sz) <=
           (uintptr_t)RBIPC_CACHE_LINE);
}

/**
 * @brief Verify all 9 contention domains in rbipc_shm_header_t occupy distinct
 *        cache lines at runtime and respect 2x spatial-prefetcher guards.
 */
static void test_header_false_sharing_isolation(const rbipc_shm_header_t *hdr) {
    assert(((uintptr_t)hdr % (uintptr_t)RBIPC_CACHE_LINE) == 0U);
    assert(sizeof(*hdr) == (12U * (size_t)RBIPC_CACHE_LINE));

    const void *domains[] = {
        (const void *)&hdr->magic,
        (const void *)&hdr->write_ticket,
        (const void *)&hdr->read_ticket,
        (const void *)&hdr->futex_seq,
        (const void *)&hdr->futex_waiters,
        (const void *)&hdr->write_futex_seq,
        (const void *)&hdr->write_waiters,
        (const void *)&hdr->shutdown_flag,
        (const void *)&hdr->poisoned_slots_count,
        (const void *)&hdr->eventfd_signaled,
    };

    const size_t n = RBIPC_COUNTOF(domains);
    for (size_t i = 0; i < n; ++i) {
        for (size_t j = i + 1; j < n; ++j) {
            assert(cache_line_of(domains[i]) != cache_line_of(domains[j]));
        }
    }

    /* 2x cache-line guard against L2 adjacent-line spatial prefetchers. */
    uintptr_t wt_line = cache_line_of(&hdr->write_ticket);
    uintptr_t rt_line = cache_line_of(&hdr->read_ticket);
    uintptr_t fs_line = cache_line_of(&hdr->futex_seq);
    assert(rt_line >= wt_line + 2U);
    assert(fs_line >= rt_line + 2U);

    /* Zero cache-line straddling & natural alignment on all hot atomics. */
    assert_no_straddle(&hdr->write_ticket, sizeof(uint64_t), sizeof(uint64_t));
    assert_no_straddle(&hdr->read_ticket, sizeof(uint64_t), sizeof(uint64_t));
    assert_no_straddle(&hdr->futex_seq, sizeof(uint32_t), sizeof(uint32_t));
    assert_no_straddle(&hdr->futex_waiters, sizeof(uint32_t), sizeof(uint32_t));
    assert_no_straddle(&hdr->write_futex_seq, sizeof(uint32_t),
                       sizeof(uint32_t));
    assert_no_straddle(&hdr->write_waiters, sizeof(uint32_t), sizeof(uint32_t));
    assert_no_straddle(&hdr->shutdown_flag, sizeof(uint32_t), sizeof(uint32_t));
    assert_no_straddle(&hdr->eventfd_waiters, sizeof(uint32_t),
                       sizeof(uint32_t));
    assert_no_straddle(&hdr->lease_timeout_ns, sizeof(uint64_t),
                       sizeof(uint64_t));
    assert_no_straddle(&hdr->eventfd_signaled, sizeof(uint32_t),
                       sizeof(uint32_t));
    assert_no_straddle(&hdr->active_help_requests, sizeof(uint32_t),
                       sizeof(uint32_t));
    assert_no_straddle(&hdr->uintr_waiter_mask, sizeof(uint64_t),
                       sizeof(uint64_t));
    assert_no_straddle(&hdr->uintr_peer_count, sizeof(uint32_t),
                       sizeof(uint32_t));
}

/**
 * @brief Verify slot, handle, help-slot, SoA, and data-map cache-line
 *        boundaries across AoS + SoA + Wait-Free control layouts.
 */
static void test_region_and_handle_isolation(void) {
    rbipc_ring_t *ring = nullptr;
    uint32_t flags = RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA |
                     RBIPC_FLAG_WAIT_FREE;
    assert(rbipc_create_ex(nullptr, GEOM_CAPACITY, GEOM_SLOT_SIZE, flags, 0,
                           &ring) == RBIPC_OK);

    /* 1. Handle alignment and monotonic handle_id + TLS shadow isolation. */
    assert(((uintptr_t)ring % (uintptr_t)RBIPC_CACHE_LINE) == 0U);
    assert(ring->handle_id > 0ULL);
    rbipc_tls_shadow_t *tls = rbipc_io_tls_shadow(ring);
    assert(tls->handle_id == ring->handle_id);
    assert(tls->cached_read_ticket == 0ULL);
    assert(tls->cached_write_ticket == 0ULL);
    tls->cached_read_ticket = 42ULL;
    tls->cached_write_ticket = 99ULL;
    assert(rbipc_io_tls_shadow(ring)->cached_read_ticket == 42ULL);
    assert(rbipc_io_tls_shadow(ring)->cached_write_ticket == 99ULL);

    /* Verify monotonic handle_id prevents ABA shadow pollution across handles
     * (including 4-slot TLS cache eviction). */
    rbipc_ring_t *extra[5] = RBIPC_ZERO_INIT;
    uint64_t prev_id = ring->handle_id;
    for (size_t i = 0; i < RBIPC_COUNTOF(extra); ++i) {
        assert(rbipc_create_ex(nullptr, 16, 64, RBIPC_SHM_ANON, 0, &extra[i]) ==
               RBIPC_OK);
        assert(extra[i]->handle_id > prev_id);
        prev_id = extra[i]->handle_id;
        rbipc_tls_shadow_t *es = rbipc_io_tls_shadow(extra[i]);
        assert(es->handle_id == extra[i]->handle_id);
        assert(es->cached_read_ticket == 0ULL);
        assert(es->cached_write_ticket == 0ULL);
        es->cached_read_ticket = 100ULL + (uint64_t)i;
    }
    /* After 5 extra handles, ring's TLS slot was evicted and must reset
     * cleanly. */
    rbipc_tls_shadow_t *tls_re = rbipc_io_tls_shadow(ring);
    assert(tls_re->handle_id == ring->handle_id);
    assert(tls_re->cached_read_ticket == 0ULL);
    assert(tls_re->cached_write_ticket == 0ULL);
    for (size_t i = 0; i < RBIPC_COUNTOF(extra); ++i) {
        assert(rbipc_detach(extra[i]) == RBIPC_OK);
    }

    /* 2. Header false-sharing & spatial-prefetcher checks. */
    test_header_false_sharing_isolation(ring->hdr);

    /* 3. Adjacent AoS slots occupy disjoint cache lines without straddling. */
    assert(sizeof(rbipc_slot_t) == (size_t)RBIPC_CACHE_LINE);
    assert(((uintptr_t)ring->slots % (uintptr_t)RBIPC_CACHE_LINE) == 0U);
    for (uint32_t i = 0; i < GEOM_CAPACITY; ++i) {
        rbipc_slot_t *s = &ring->slots[i];
        assert(((uintptr_t)s % (uintptr_t)RBIPC_CACHE_LINE) == 0U);
        assert_no_straddle(&s->sequence, sizeof(uint64_t), sizeof(uint64_t));
        assert_no_straddle(&s->len, sizeof(uint32_t), sizeof(uint32_t));
        assert_no_straddle(&s->state, sizeof(uint32_t), sizeof(uint32_t));
        assert_no_straddle(&s->producer_pid, sizeof(uint32_t),
                           sizeof(uint32_t));
        assert_no_straddle(&s->consumer_pid, sizeof(uint32_t),
                           sizeof(uint32_t));
        assert_no_straddle(&s->acquire_timestamp_ns, sizeof(uint64_t),
                           sizeof(uint64_t));
        if (i + 1U < GEOM_CAPACITY) {
            assert(cache_line_of(&ring->slots[i]) !=
                   cache_line_of(&ring->slots[i + 1U]));
        }
    }

    /* 4. Control sub-regions (help_slots, soa_seqs, soa_lens, data_map)
     *    start on distinct cache-line boundaries with zero overlap. */
    assert(ring->help_slots != nullptr);
    assert(ring->soa_seqs != nullptr);
    assert(ring->soa_lens != nullptr);
    assert(((uintptr_t)ring->help_slots % (uintptr_t)RBIPC_CACHE_LINE) == 0U);
    assert(((uintptr_t)ring->soa_seqs % (uintptr_t)RBIPC_CACHE_LINE) == 0U);
    assert(((uintptr_t)ring->soa_lens % (uintptr_t)RBIPC_CACHE_LINE) == 0U);
    assert(((uintptr_t)ring->data_map % rbipc_page_size()) == 0U);
    assert(((uintptr_t)ring->data_map % (uintptr_t)RBIPC_CACHE_LINE) == 0U);

    uintptr_t last_slot_line = cache_line_of(&ring->slots[GEOM_CAPACITY - 1U]);
    uintptr_t help_line = cache_line_of(ring->help_slots);
    uintptr_t soa_seq_line = cache_line_of(ring->soa_seqs);
    uintptr_t soa_len_line = cache_line_of(ring->soa_lens);
    uintptr_t data_line = cache_line_of(ring->data_map);
    assert(help_line > last_slot_line);
    assert(soa_seq_line > help_line);
    assert(soa_len_line > soa_seq_line);
    assert(data_line != soa_len_line);

    assert(rbipc_detach(ring) == RBIPC_OK);
}

/**
 * @brief Verify that a shared-memory ring stamped with an incompatible
 *        RBIPC_CACHE_LINE CRC fold (64 B vs 128 B) is rejected on attach.
 */
static void test_cross_geometry_mismatch_rejected(void) {
    rbipc_destroy(GEOM_RING_NAME);
    rbipc_ring_t *creator = nullptr;
    assert(rbipc_create(GEOM_RING_NAME, GEOM_CAPACITY, GEOM_SLOT_SIZE,
                        &creator) == RBIPC_OK);

    /* Forge header_crc using the alternate cache-line geometry (64 <-> 128). */
    uint32_t alt_cl = (RBIPC_CACHE_LINE == 64U) ? 128U : 64U;
    uint32_t crc = rbipc_crc32c_update(
        0xFFFFFFFFU, creator->hdr, offsetof(rbipc_shm_header_t, header_crc));
    uint32_t alt_cl_le = htole32(alt_cl);
    uint32_t forged_crc =
        ~rbipc_crc32c_update(crc, &alt_cl_le, sizeof(uint32_t));
    assert(forged_crc != le32toh(creator->hdr->header_crc));
    creator->hdr->header_crc = htole32(forged_crc);

    rbipc_ring_t *peer = nullptr;
    int rc = rbipc_attach(GEOM_RING_NAME, &peer);
    assert(rc == RBIPC_ERR_INVAL);
    assert(peer == nullptr);

    assert(rbipc_detach(creator) == RBIPC_OK);
    rbipc_destroy(GEOM_RING_NAME);
}

typedef struct {
    rbipc_ring_t *ring;
    uint32_t iters;
} geom_worker_arg_t;

static void *geom_producer_fn(void *raw) {
    geom_worker_arg_t *arg = (geom_worker_arg_t *)raw;
    for (uint32_t i = 0; i < arg->iters; ++i) {
        uint64_t payload[2] = {(uint64_t)i, ~((uint64_t)i)};
        int rc = rbipc_write(arg->ring, payload, sizeof(payload));
        assert(rc == RBIPC_OK);
    }
    return nullptr;
}

/**
 * @brief Concurrent adjacent-slot & shared-handle stress under active geometry.
 */
static void test_concurrent_geometry_stress(uint32_t flags) {
    rbipc_ring_t *ring = nullptr;
    assert(rbipc_create_ex(nullptr, GEOM_CAPACITY, GEOM_SLOT_SIZE,
                           RBIPC_SHM_ANON | flags, 0, &ring) == RBIPC_OK);

    geom_worker_arg_t parg = {.ring = ring, .iters = GEOM_STRESS_ITERS};
    pthread_t prod;
    assert(pthread_create(&prod, nullptr, geom_producer_fn, &parg) == 0);

    for (uint32_t i = 0; i < GEOM_STRESS_ITERS; ++i) {
        uint64_t out[2] = {0, 0};
        uint32_t len = 0;
        int rc = rbipc_read(ring, out, sizeof(out), &len);
        assert(rc == RBIPC_OK);
        assert(len == sizeof(out));
        assert(out[0] == (uint64_t)i);
        assert(out[1] == ~((uint64_t)i));
    }

    assert(pthread_join(prod, nullptr) == 0);
    assert(rbipc_detach(ring) == RBIPC_OK);
}

/**
 * @brief Security hardening checks (SEC-01, SEC-03, SEC-04, SEC-06):
 *        untrusted slot->len OOB guard, forged capacity_mask rejection,
 *        immutable cached_slot_size enforcement, and shm_name traversal guard.
 */
static void test_shm_security_hardening(void) {
    /* SEC-06: Reject "/." and "/.." SHM names */
    assert(!rbipc_is_valid_shm_name("/."));
    assert(!rbipc_is_valid_shm_name("/.."));
    rbipc_ring_t *bad_ring = nullptr;
    assert(rbipc_create("/..", 16, 64, &bad_ring) == RBIPC_ERR_INVAL);

    /* SEC-01 & SEC-04: Forged slot->len and mutated hdr->slot_size */
    rbipc_ring_t *ring = nullptr;
    assert(rbipc_create_ex(nullptr, 16, 64, RBIPC_SHM_ANON, 0, &ring) ==
           RBIPC_OK);
    uint64_t msg = 0xCAFEBABEULL;
    assert(rbipc_write(ring, &msg, sizeof(msg)) == RBIPC_OK);
    /* Forge an out-of-bounds slot->len in SHM */
    atomic_store_explicit(&ring->slots[0].len, ring->cached_slot_size + 4096U,
                          memory_order_release);
    char big_buf[4096];
    uint32_t out_len = 0;
    assert(rbipc_read_nonblock(ring, big_buf, sizeof(big_buf), &out_len) ==
           RBIPC_ERR_POISONED);

    /* Mutate hdr->slot_size in SHM: reserve_write must still enforce cached */
    uint32_t orig_slot_size = ring->hdr->slot_size;
    ring->hdr->slot_size = htole32(orig_slot_size + 4096U);
    void *wbuf = nullptr;
    uint64_t wticket = 0;
    assert(rbipc_reserve_write_nonblock(ring, ring->cached_slot_size + 1U,
                                        &wbuf, &wticket) == RBIPC_ERR_INVAL);
    ring->hdr->slot_size = orig_slot_size;

    /* SEC-03: Forged capacity_mask with valid CRC must be rejected on attach */
    uint32_t orig_mask = ring->hdr->capacity_mask;
    uint32_t orig_crc = ring->hdr->header_crc;
    ring->hdr->capacity_mask = htole32(0xFFFFFFFFU);
    ring->hdr->header_crc = htole32(rbipc_header_calc_crc(ring->hdr));
    rbipc_ring_t *attached = nullptr;
    assert(rbipc_attach_fd_ex(ring->fd, RBIPC_ROLE_CONSUMER, &attached) ==
           RBIPC_ERR_INVAL);
    assert(attached == nullptr);
    ring->hdr->capacity_mask = orig_mask;
    ring->hdr->header_crc = orig_crc;

    assert(rbipc_detach(ring) == RBIPC_OK);
}

/**
 * @brief Regression tests for BUG-01..BUG-05 (packed 4095 max_len clamp,
 *        untrusted packed batch lease/PID tracking, untrusted packed poison
 *        release under lease timeout, trusted unpacked abort poison sentinel,
 *        and CXL incompatible-flag rejection).
 */
static void test_functional_regressions(void) {
    /* BUG-01: packed 4095 aligns stride to 4096, but iovecs.max_len <= 4095 */
    rbipc_ring_t *p4095 = nullptr;
    assert(rbipc_create_ex(nullptr, 16, RBIPC_PACKED_MAX_LEN,
                           RBIPC_SHM_ANON | RBIPC_FLAG_PACKED, 0,
                           &p4095) == RBIPC_OK);
    rbipc_iovec_t iov[1];
    uint32_t res = 0;
    assert(rbipc_reserve_write_batch_nonblock(p4095, 1, iov, &res) ==
               RBIPC_OK &&
           res == 1);
    assert(iov[0].max_len == RBIPC_PACKED_MAX_LEN);
    uint32_t len_ok = RBIPC_PACKED_MAX_LEN;
    assert(rbipc_commit_write_batch(p4095, 1, &iov[0].ticket, &len_ok) ==
           RBIPC_OK);
    assert(rbipc_detach(p4095) == RBIPC_OK);

    /* BUG-02 & BUG-03: untrusted packed lease tracking (batch & poisoned) */
    rbipc_ring_t *upack = nullptr;
    assert(rbipc_create_ex(nullptr, 16, 64, RBIPC_SHM_ANON | RBIPC_FLAG_PACKED,
                           0, &upack) == RBIPC_OK);
    assert(rbipc_set_lease_timeout(upack, 1000000000ULL) == RBIPC_OK);
    /* Poisoned slot under lease_timeout_ns > 0 must release cleanly */
    void *wbuf = nullptr;
    uint64_t wt = 0;
    assert(rbipc_reserve_write_nonblock(upack, 16, &wbuf, &wt) == RBIPC_OK);
    assert(rbipc_abort_write(upack, wt) == RBIPC_OK);
    char rbuf[64];
    uint32_t rlen = 0;
    assert(rbipc_read_nonblock(upack, rbuf, sizeof(rbuf), &rlen) ==
           RBIPC_ERR_POISONED);
    /* Batch acquire must stamp consumer_pid & release cleanly */
    uint64_t v = 42;
    assert(rbipc_write(upack, &v, sizeof(v)) == RBIPC_OK);
    rbipc_rovec_t rov[1];
    uint32_t acq = 0;
    assert(rbipc_read_acquire_batch_nonblock(upack, 1, rov, &acq) == RBIPC_OK &&
           acq == 1);
    uint32_t idx = (uint32_t)(rov[0].ticket & upack->cached_capacity_mask);
    assert(atomic_load_explicit(&upack->slots[idx].consumer_pid,
                                memory_order_acquire) ==
           (uint32_t)upack->cached_pid);
    assert(rbipc_read_release_batch(upack, 1, &rov[0].ticket) == RBIPC_OK);
    assert(rbipc_detach(upack) == RBIPC_OK);

    /* BUG-04: trusted unpacked rbipc_abort_write delivers RBIPC_ERR_POISONED */
    uint32_t trusted_modes[2] = {RBIPC_FLAG_TRUSTED,
                                 RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA};
    for (size_t m = 0; m < 2; ++m) {
        rbipc_ring_t *tr = nullptr;
        assert(rbipc_create_ex(nullptr, 16, 64,
                               RBIPC_SHM_ANON | trusted_modes[m], 0,
                               &tr) == RBIPC_OK);
        void *tb = nullptr;
        uint64_t tt = 0;
        assert(rbipc_reserve_write_nonblock(tr, 16, &tb, &tt) == RBIPC_OK);
        assert(rbipc_abort_write(tr, tt) == RBIPC_OK);
        assert(rbipc_read_nonblock(tr, rbuf, sizeof(rbuf), &rlen) ==
               RBIPC_ERR_POISONED);
        assert(rbipc_detach(tr) == RBIPC_OK);
    }

    /* BUG-05: rbipc_create_cxl rejects RBIPC_FLAG_HUGETLB / SHM_ANON */
    rbipc_ring_t *cxl_bad = nullptr;
    assert(rbipc_create_cxl("/tmp/rbipc_cxl_bad_flag", 16, 64,
                            RBIPC_FLAG_HUGETLB, &cxl_bad) == RBIPC_ERR_INVAL);
    assert(rbipc_create_cxl("/tmp/rbipc_cxl_bad_flag", 16, 64, RBIPC_SHM_ANON,
                            &cxl_bad) == RBIPC_ERR_INVAL);
}

int main(void) {
    printf("[test_unit_abi_geometry] Testing ABI v3 geometry & false-sharing "
           "invariants (RBIPC_CACHE_LINE=%u B)...\n",
           (unsigned)RBIPC_CACHE_LINE);

    test_region_and_handle_isolation();
    test_cross_geometry_mismatch_rejected();
    test_shm_security_hardening();
    test_functional_regressions();
    test_concurrent_geometry_stress(0U);
    test_concurrent_geometry_stress(RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED);
    test_concurrent_geometry_stress(RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED |
                                    RBIPC_FLAG_SOA);
    test_concurrent_geometry_stress(RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA);

    printf("[test_unit_abi_geometry] All geometry & false-sharing checks "
           "passed (RBIPC_CACHE_LINE=%u B).\n",
           (unsigned)RBIPC_CACHE_LINE);
    return 0;
}
