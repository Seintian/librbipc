/**
 * @file test_unit_abi_v3.c
 * @brief Unity test suite for SHM ABI v3 (12-cache-line header, Line 11
 *        dedicated fields, and SCQ Cache_Remap index permutation).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_abi.h"
#include "rbipc_audit.h"
#include "rbipc_internal.h"
#include "rbipc_reactor.h"
#include "rbipc_test.h"
#include "rbipc_waitfree.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void setUp(void) {}
void tearDown(void) {}

static void test_abi_v3_line11_field_isolation(void) {
    TEST_ASSERT_EQUAL_UINT32(3U, RBIPC_VERSION);
    TEST_ASSERT_EQUAL_UINT64(12U * RBIPC_CACHE_LINE,
                             sizeof(rbipc_shm_header_t));

    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(
        RBIPC_OK,
        rbipc_create_ex(nullptr, 32, 64, RBIPC_SHM_ANON | RBIPC_FLAG_WAIT_FREE,
                        RBIPC_DEFAULT_SHM_MODE, &r));
    TEST_ASSERT_NOT_NULL(r);

    /* Line 11 fields start at 0 */
    TEST_ASSERT_EQUAL_UINT32(0U, atomic_load_explicit(&r->hdr->eventfd_signaled,
                                                      memory_order_relaxed));
    TEST_ASSERT_EQUAL_UINT32(0U,
                             atomic_load_explicit(&r->hdr->active_help_requests,
                                                  memory_order_relaxed));
    TEST_ASSERT_EQUAL_UINT64(
        0ULL,
        atomic_load_explicit(&r->hdr->uintr_waiter_mask, memory_order_relaxed));
    TEST_ASSERT_EQUAL_UINT32(0U, atomic_load_explicit(&r->hdr->uintr_peer_count,
                                                      memory_order_relaxed));

    /* Reactor eventfd signaling must use dedicated eventfd_signaled without
     * polluting eventfd_waiters with legacy bit 30. */
    int efd = -1;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_enable_eventfd(r, &efd));
    TEST_ASSERT_TRUE(efd >= 0);
    int efd_check = -1;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_get_eventfd(r, &efd_check));
    TEST_ASSERT_EQUAL_INT(efd, efd_check);
    TEST_ASSERT_EQUAL_UINT32(1U, atomic_load_explicit(&r->hdr->eventfd_waiters,
                                                      memory_order_relaxed));
    rbipc_reactor_signal(r);
    TEST_ASSERT_EQUAL_UINT32(1U, atomic_load_explicit(&r->hdr->eventfd_waiters,
                                                      memory_order_relaxed));
    TEST_ASSERT_EQUAL_UINT32(1U, atomic_load_explicit(&r->hdr->eventfd_signaled,
                                                      memory_order_relaxed));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_eventfd_drain(r));
    TEST_ASSERT_EQUAL_UINT32(0U, atomic_load_explicit(&r->hdr->eventfd_signaled,
                                                      memory_order_relaxed));
    TEST_ASSERT_EQUAL_UINT32(1U, atomic_load_explicit(&r->hdr->eventfd_waiters,
                                                      memory_order_relaxed));

    /* Wait-free helping must use dedicated hdr->active_help_requests and
     * leave help_slots[0].reserved0 untouched. */
    rbipc_help_slot_t *hslots = r->help_slots;
    TEST_ASSERT_NOT_NULL(hslots);
    TEST_ASSERT_EQUAL_UINT32(0U, hslots[0].reserved0);
    uint64_t val = 0xCAFEBABEULL;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write(r, &val, sizeof(val)));
    uint64_t out = 0;
    uint32_t out_len = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_read(r, &out, sizeof(out), &out_len));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(val), out_len);
    TEST_ASSERT_EQUAL_UINT64(val, out);
    TEST_ASSERT_EQUAL_UINT32(0U, hslots[0].reserved0);

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_cache_remap_bijectivity_and_disjoint_cachelines(void) {
    /* Defensive NULL and non-remapped ring checks */
    TEST_ASSERT_FALSE(rbipc_ring_is_cache_remapped(nullptr));

    rbipc_ring_t *plain = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(32, 64, &plain));
    TEST_ASSERT_FALSE(rbipc_ring_is_cache_remapped(plain));
    TEST_ASSERT_EQUAL_UINT32(0U, plain->remap_shift_hi);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(plain));

    const uint32_t caps[] = {16U, 32U, 64U, 256U};
    const uint32_t entries_per_line =
        (uint32_t)(RBIPC_CACHE_LINE / sizeof(uint64_t));

    for (size_t c = 0; c < sizeof(caps) / sizeof(caps[0]); ++c) {
        uint32_t cap = caps[c];
        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_create_ex(nullptr, cap, 64,
                                       RBIPC_SHM_ANON | RBIPC_FLAG_SOA |
                                           RBIPC_FLAG_CACHE_REMAP,
                                       RBIPC_DEFAULT_SHM_MODE, &r));
        TEST_ASSERT_TRUE(rbipc_ring_is_cache_remapped(r));

        uint8_t seen[256];
        memset(seen, 0, sizeof(seen));
        for (uint32_t t = 0; t < cap; ++t) {
            uint32_t idx = rbipc_ring_slot_idx(r, (uint64_t)t);
            uint32_t hdr_idx = rbipc_hdr_slot_idx(r->hdr, (uint64_t)t);
            TEST_ASSERT_EQUAL_UINT32(idx, hdr_idx);
            TEST_ASSERT_TRUE(idx < cap);
            TEST_ASSERT_EQUAL_UINT8(0U, seen[idx]);
            seen[idx] = 1U;
        }

        /* When cap >= 2 * entries_per_line, consecutive tickets within a
         * group of `min(entries_per_line, cap / entries_per_line)` MUST land
         * on distinct cache lines in soa_seqs. */
        if (cap >= entries_per_line * 2U) {
            TEST_ASSERT_TRUE(r->remap_shift_hi > 0U);
            uint32_t group = cap / entries_per_line;
            if (group > entries_per_line) {
                group = entries_per_line;
            }
            for (uint32_t i = 0; i < group; ++i) {
                uint32_t cl_i =
                    rbipc_ring_slot_idx(r, (uint64_t)i) / entries_per_line;
                for (uint32_t j = i + 1U; j < group; ++j) {
                    uint32_t cl_j =
                        rbipc_ring_slot_idx(r, (uint64_t)j) / entries_per_line;
                    TEST_ASSERT_TRUE(cl_i != cl_j);
                }
            }
        }

        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }
}

static void run_single_and_batch_cycle(uint32_t extra_flags) {
    const uint32_t cap = 64U;
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(
        RBIPC_OK,
        rbipc_create_ex(nullptr, cap, 64,
                        RBIPC_SHM_ANON | RBIPC_FLAG_CACHE_REMAP | extra_flags,
                        RBIPC_DEFAULT_SHM_MODE, &r));
    TEST_ASSERT_TRUE(rbipc_ring_is_cache_remapped(r));

    /* Single-slot write/read across 3 full wrap-arounds */
    for (uint64_t i = 0; i < (uint64_t)cap * 3ULL; ++i) {
        uint64_t payload = 0xA5000000ULL + i;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_write(r, &payload, sizeof(payload)));
        uint64_t out = 0;
        uint32_t len = 0;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_read(r, &out, sizeof(out), &len));
        TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(payload), len);
        TEST_ASSERT_EQUAL_UINT64(payload, out);
    }

    /* Batch write/read across 3 full wrap-arounds */
    const uint32_t bsz = 16U;
    for (uint32_t round = 0; round < 12U; ++round) {
        rbipc_iovec_t iov[16];
        uint32_t reserved = 0;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_reserve_write_batch(r, bsz, iov, &reserved));
        TEST_ASSERT_EQUAL_UINT32(bsz, reserved);

        uint64_t tickets[16];
        uint32_t lens[16];
        for (uint32_t i = 0; i < bsz; ++i) {
            uint64_t v = ((uint64_t)round << 16U) | (uint64_t)i;
            memcpy(iov[i].buf, &v, sizeof(v));
            tickets[i] = iov[i].ticket;
            lens[i] = (uint32_t)sizeof(v);
        }
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_commit_write_batch(r, bsz, tickets, lens));

        rbipc_rovec_t rov[16];
        uint32_t acquired = 0;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_read_acquire_batch(r, bsz, rov, &acquired));
        TEST_ASSERT_EQUAL_UINT32(bsz, acquired);
        uint64_t rtickets[16];
        for (uint32_t i = 0; i < bsz; ++i) {
            uint64_t v = 0;
            memcpy(&v, rov[i].buf, sizeof(v));
            TEST_ASSERT_EQUAL_UINT64(((uint64_t)round << 16U) | (uint64_t)i, v);
            TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(v), rov[i].len);
            rtickets[i] = rov[i].ticket;
        }
        TEST_ASSERT_RC(RBIPC_OK, rbipc_read_release_batch(r, bsz, rtickets));
    }

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_cache_remap_single_and_batch_all_modes(void) {
    run_single_and_batch_cycle(0U);
    run_single_and_batch_cycle(RBIPC_FLAG_TRUSTED);
    run_single_and_batch_cycle(RBIPC_FLAG_PACKED);
    run_single_and_batch_cycle(RBIPC_FLAG_SOA | RBIPC_FLAG_PACKED |
                               RBIPC_FLAG_TRUSTED);
}

static void test_cache_remap_pubsub_waitfree_and_lease_revocation(void) {
    /* 1. PubSub on remapped ring */
    rbipc_ring_t *pub = nullptr;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(
                       nullptr, 64, 64,
                       RBIPC_SHM_ANON | RBIPC_FLAG_CACHE_REMAP | RBIPC_FLAG_SOA,
                       RBIPC_DEFAULT_SHM_MODE, &pub));
    rbipc_sub_t *sub = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_sub_create(pub, &sub));
    TEST_ASSERT_NOT_NULL(sub);
    for (uint64_t i = 0; i < 40ULL; ++i) {
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish(pub, &i, sizeof(i)));
        const void *ptr = nullptr;
        uint32_t len = 0;
        uint64_t seq = 0;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_sub_poll(sub, &ptr, &len, &seq));
        TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(i), len);
        uint64_t got = 0;
        memcpy(&got, ptr, sizeof(got));
        TEST_ASSERT_EQUAL_UINT64(i, got);
        TEST_ASSERT_EQUAL_UINT64(i, seq);
    }
    rbipc_sub_destroy(sub);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(pub));

    /* 2. Wait-Free + Cache_Remap + Lease Revocation */
    rbipc_ring_t *wf = nullptr;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(nullptr, 64, 64,
                                   RBIPC_SHM_ANON | RBIPC_FLAG_WAIT_FREE |
                                       RBIPC_FLAG_SOA | RBIPC_FLAG_CACHE_REMAP,
                                   RBIPC_DEFAULT_SHM_MODE, &wf));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(wf, 1000000ULL)); /* 1ms */

    uint64_t msg = 0x123456789ABCDEF0ULL;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write(wf, &msg, sizeof(msg)));

    const void *buf = nullptr;
    uint32_t len = 0;
    uint64_t ticket = 0;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_acquire_nonblock(wf, &buf, &len, &ticket));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(msg), len);

    /* Sleep 5ms so lease expires, then revoke */
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 5000000L};
    nanosleep(&ts, nullptr);
    int revoked = rbipc_revoke_expired_leases(wf);
    TEST_ASSERT_EQUAL_INT(1, revoked);

    /* Late release of revoked slot must report RBIPC_ERR_TIMEOUT */
    TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT, rbipc_read_release(wf, ticket));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(wf));
}

typedef struct {
    rbipc_ring_t *ring;
    uint64_t count;
    uint64_t id;
    RBIPC_ATOMIC(uint64_t) * sum;
    int failed;
} remap_mpmc_ctx_t;

static void *remap_mpmc_producer(void *arg) {
    remap_mpmc_ctx_t *ctx = (remap_mpmc_ctx_t *)arg;
    for (uint64_t i = 0; i < ctx->count; ++i) {
        uint64_t val = (ctx->id * ctx->count) + i + 1ULL;
        int rc = rbipc_write(ctx->ring, &val, sizeof(val));
        if (rc != RBIPC_OK) {
            ctx->failed = 1;
            return nullptr;
        }
    }
    return nullptr;
}

static void *remap_mpmc_consumer(void *arg) {
    remap_mpmc_ctx_t *ctx = (remap_mpmc_ctx_t *)arg;
    uint64_t local_sum = 0;
    for (uint64_t i = 0; i < ctx->count; ++i) {
        uint64_t val = 0;
        uint32_t len = 0;
        int rc = rbipc_read(ctx->ring, &val, sizeof(val), &len);
        if (rc != RBIPC_OK || len != sizeof(val)) {
            ctx->failed = 1;
            return nullptr;
        }
        local_sum += val;
    }
    atomic_fetch_add_explicit(ctx->sum, local_sum, memory_order_relaxed);
    return nullptr;
}

static void test_cache_remap_mpmc_stress(void) {
    const uint64_t per_thread = 10000ULL;
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(
        RBIPC_OK,
        rbipc_create_ex(nullptr, 256, 64,
                        RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_PACKED |
                            RBIPC_FLAG_TRUSTED | RBIPC_FLAG_CACHE_REMAP,
                        RBIPC_DEFAULT_SHM_MODE, &r));
    rbipc_set_wait_policy(r, RBIPC_WAIT_ADAPTIVE);

    RBIPC_ATOMIC(uint64_t) total_sum = 0;
    pthread_t prods[2];
    pthread_t cons[2];
    remap_mpmc_ctx_t pctx[2];
    remap_mpmc_ctx_t cctx[2];

    for (int i = 0; i < 2; ++i) {
        pctx[i] = (remap_mpmc_ctx_t){
            .ring = r, .count = per_thread, .id = (uint64_t)i, .sum = nullptr};
        cctx[i] = (remap_mpmc_ctx_t){.ring = r,
                                     .count = per_thread,
                                     .id = (uint64_t)i,
                                     .sum = &total_sum};
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&prods[i], nullptr,
                                                remap_mpmc_producer, &pctx[i]));
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&cons[i], nullptr,
                                                remap_mpmc_consumer, &cctx[i]));
    }

    for (int i = 0; i < 2; ++i) {
        void *pr = nullptr;
        void *cr = nullptr;
        TEST_ASSERT_EQUAL_INT(0, pthread_join(prods[i], &pr));
        TEST_ASSERT_EQUAL_INT(0, pthread_join(cons[i], &cr));
        TEST_ASSERT_NULL(pr);
        TEST_ASSERT_NULL(cr);
        TEST_ASSERT_FALSE(pctx[i].failed);
        TEST_ASSERT_FALSE(cctx[i].failed);
    }

    uint64_t n = 2ULL * per_thread;
    uint64_t expected_sum = (n * (n + 1ULL)) / 2ULL;
    TEST_ASSERT_EQUAL_UINT64(
        expected_sum, atomic_load_explicit(&total_sum, memory_order_relaxed));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_abi_v3_security_and_telemetry_invariants(void) {
    /* 1. BUG-01 proof: rbipc_get_slot_stats() on TRUSTED | SOA | CACHE_REMAP
     * (unpacked) must report exact empty_count and committed_count. */
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(nullptr, 64, 64,
                                   RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED |
                                       RBIPC_FLAG_SOA | RBIPC_FLAG_CACHE_REMAP,
                                   RBIPC_DEFAULT_SHM_MODE, &r));
    rbipc_slot_stats_t ss;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_get_slot_stats(r, &ss));
    TEST_ASSERT_EQUAL_UINT32(64U, ss.empty_count);
    TEST_ASSERT_EQUAL_UINT32(0U, ss.committed_count);

    for (uint64_t i = 0; i < 5ULL; ++i) {
        TEST_ASSERT_RC(RBIPC_OK, rbipc_write(r, &i, sizeof(i)));
    }
    TEST_ASSERT_RC(RBIPC_OK, rbipc_get_slot_stats(r, &ss));
    TEST_ASSERT_EQUAL_UINT32(59U, ss.empty_count);
    TEST_ASSERT_EQUAL_UINT32(5U, ss.committed_count);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));

    /* 2. SEC-01 proof: rbipc_header_is_valid() must reject unknown flag bits
     * and invalid PACKED + slot_size > 4096 even with a valid CRC32C. */
    rbipc_ring_t *base = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(32, 64, &base));
    rbipc_shm_header_t forged;
    memcpy(&forged, base->hdr, sizeof(forged));
    forged.flags = htole32(0x80000000U);
    forged.header_crc = htole32(rbipc_header_calc_crc(&forged));
    TEST_ASSERT_FALSE(rbipc_header_is_valid(&forged));

    memcpy(&forged, base->hdr, sizeof(forged));
    forged.flags = htole32(RBIPC_FLAG_PACKED);
    forged.slot_size = htole32(RBIPC_PACKED_MAX_LEN + 64U);
    forged.header_crc = htole32(rbipc_header_calc_crc(&forged));
    TEST_ASSERT_FALSE(rbipc_header_is_valid(&forged));

    /* 3. SEC-02 proof: rbipc_hdr_slot_idx() must handle corrupted SHM capacity
     * (0 or non-power-of-two) safely without UB. */
    forged.flags = htole32(RBIPC_FLAG_CACHE_REMAP);
    forged.capacity = htole32(0U);
    TEST_ASSERT_EQUAL_UINT32(0U, rbipc_hdr_slot_idx(&forged, 42ULL));
    forged.capacity = htole32(3U);
    TEST_ASSERT_EQUAL_UINT32(0U, rbipc_hdr_slot_idx(&forged, 42ULL));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(base));
}

/**
 * @brief SEC-04 proof: post-attach audit/stats paths must index slot arrays
 * with the attach-time validated cached capacity, never the live shared
 * hdr->capacity, which a Zero-Trust attached peer can inflate (with a
 * recomputed header CRC) to drive out-of-bounds slot/SoA reads and writes.
 */
static void test_abi_v3_sec04_forged_capacity_indexing(void) {
    const uint32_t modes[] = {
        0U, RBIPC_FLAG_PACKED, RBIPC_FLAG_SOA,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA | RBIPC_FLAG_CACHE_REMAP};

    for (size_t m = 0; m < RBIPC_COUNTOF(modes); ++m) {
        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_create_ex(nullptr, 32, 64,
                                                 RBIPC_SHM_ANON | modes[m],
                                                 RBIPC_DEFAULT_SHM_MODE, &r));
        TEST_ASSERT_EQUAL_UINT32(32U, r->cached_capacity);

        /* Zero-Trust attacker: inflate the live shared header capacity to a
         * larger power of two with a consistent mask and recomputed CRC32C. */
        rbipc_shm_header_t *hdr = r->hdr;
        hdr->capacity = htole32(256U);
        hdr->capacity_mask = htole32(255U);
        hdr->header_crc = htole32(rbipc_header_calc_crc(hdr));
        /* The forged header passes rbipc_header_is_valid(); the ring's
         * attach-time cached capacity is the only trusted bound left. */
        TEST_ASSERT_TRUE(rbipc_header_is_valid(hdr));

        /* 1. rbipc_get_slot_stats must stay within cached_capacity and
         * report the cached (not the forged) capacity. */
        rbipc_slot_stats_t ss;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_get_slot_stats(r, &ss));
        TEST_ASSERT_EQUAL_UINT32(32U, ss.capacity);
        if ((modes[m] & RBIPC_FLAG_PACKED) == 0U) {
            TEST_ASSERT_EQUAL_UINT32(32U, ss.empty_count);
            TEST_ASSERT_EQUAL_UINT32(0U, ss.committed_count);
        }

        /* 2. Expired-lease revocation must loop over cached_capacity only
         * (zero-trust modes only: trusted rings do not stamp leases). */
        if ((modes[m] & RBIPC_FLAG_TRUSTED) == 0U) {
            TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(r, 1000000ULL));
            uint64_t msg = 0xC0FFEEULL;
            TEST_ASSERT_RC(RBIPC_OK,
                           rbipc_write_nonblock(r, &msg, sizeof(msg)));
            const void *rbuf = nullptr;
            uint32_t rlen = 0;
            uint64_t rticket = 0;
            TEST_ASSERT_RC(RBIPC_OK, rbipc_read_acquire_nonblock(
                                         r, &rbuf, &rlen, &rticket));
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 5000000L};
            nanosleep(&ts, nullptr);
            TEST_ASSERT_EQUAL_INT(1, rbipc_revoke_expired_leases(r));
            TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT, rbipc_read_release(r, rticket));
            TEST_ASSERT_RC(RBIPC_OK, rbipc_get_slot_stats(r, &ss));
            TEST_ASSERT_EQUAL_UINT32(32U, ss.capacity);
        }

        /* 3. Range recovery helpers must honor the caller-passed cached
         * capacity: with the forged live capacity (256) they would otherwise
         * index slots/soa_seqs 0..255 (count 64 covers two wrap passes). */
        rbipc_audit_recover_dead_producer_range_ex(
            hdr, r->slots, r->is_soa ? r->soa_seqs : nullptr, 0U, 64U,
            r->cached_capacity);
        rbipc_audit_recover_dead_consumer_range_ex(
            hdr, r->slots, r->is_soa ? r->soa_seqs : nullptr, 0U, 64U,
            r->cached_capacity);

        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_abi_v3_line11_field_isolation);
    RUN_TEST(test_cache_remap_bijectivity_and_disjoint_cachelines);
    RUN_TEST(test_cache_remap_single_and_batch_all_modes);
    RUN_TEST(test_cache_remap_pubsub_waitfree_and_lease_revocation);
    RUN_TEST(test_cache_remap_mpmc_stress);
    RUN_TEST(test_abi_v3_security_and_telemetry_invariants);
    RUN_TEST(test_abi_v3_sec04_forged_capacity_indexing);
    return UNITY_END();
}
