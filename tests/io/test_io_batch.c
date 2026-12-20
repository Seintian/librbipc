/**
 * @file test_io_batch.c
 * @brief Unit and integration tests for B-Queue batching operations
 */

#include "rbipc.h"
#include "rbipc_cstd.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BATCH_RING_NAME "/rbipc_test_batch"
#define BATCH_CAPACITY 64
#define BATCH_SLOT_SIZE 128

static void test_batch_validation(void) {
    rbipc_destroy(BATCH_RING_NAME);
    rbipc_ring_t *ring = nullptr;
    int rc =
        rbipc_create(BATCH_RING_NAME, BATCH_CAPACITY, BATCH_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    rbipc_iovec_t iovecs[16];
    uint32_t reserved = 0;
    rbipc_rovec_t rovecs[BATCH_CAPACITY];
    uint32_t acquired = 0;
    uint64_t tickets[16] = RBIPC_ZERO_INIT;
    uint32_t lens[16] = RBIPC_ZERO_INIT;

    /* NULL / invalid argument tests */
    assert(rbipc_reserve_write_batch(nullptr, 4, iovecs, &reserved) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_reserve_write_batch(ring, 0, iovecs, &reserved) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_reserve_write_batch(ring, 4, nullptr, &reserved) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_reserve_write_batch(ring, 4, iovecs, nullptr) ==
           RBIPC_ERR_INVAL);

    assert(rbipc_commit_write_batch(nullptr, 4, tickets, lens) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_commit_write_batch(ring, 0, tickets, lens) == RBIPC_ERR_INVAL);
    assert(rbipc_commit_write_batch(ring, 4, nullptr, lens) == RBIPC_ERR_INVAL);
    assert(rbipc_commit_write_batch(ring, 4, tickets, nullptr) ==
           RBIPC_ERR_INVAL);

    assert(rbipc_read_acquire_batch(nullptr, 4, rovecs, &acquired) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_read_acquire_batch(ring, 0, rovecs, &acquired) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_read_acquire_batch(ring, 4, nullptr, &acquired) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_read_acquire_batch(ring, 4, rovecs, nullptr) ==
           RBIPC_ERR_INVAL);

    assert(rbipc_read_release_batch(nullptr, 4, tickets) == RBIPC_ERR_INVAL);
    assert(rbipc_read_release_batch(ring, 0, tickets) == RBIPC_ERR_INVAL);
    assert(rbipc_read_release_batch(ring, 4, nullptr) == RBIPC_ERR_INVAL);

    /* Commit with invalid length exceeding slot size */
    lens[0] = rbipc_get_slot_size(ring) + 100;
    assert(rbipc_commit_write_batch(ring, 1, tickets, lens) == RBIPC_ERR_INVAL);

    rbipc_detach(ring);
    rbipc_destroy(BATCH_RING_NAME);
}

static void test_batch_roundtrip(void) {
    rbipc_ring_t *ring = nullptr;
    int rc =
        rbipc_create(BATCH_RING_NAME, BATCH_CAPACITY, BATCH_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    const uint32_t batch_size = 16;
    rbipc_iovec_t iovecs[16];
    uint32_t reserved = 0;

    /* Reserve a batch of 16 slots */
    rc = rbipc_reserve_write_batch(ring, batch_size, iovecs, &reserved);
    assert(rc == RBIPC_OK);
    assert(reserved == batch_size);

    uint64_t tickets[16];
    uint32_t lens[16];

    for (uint32_t i = 0; i < batch_size; ++i) {
        assert(iovecs[i].buf != nullptr);
        assert(iovecs[i].ticket == i);
        assert(iovecs[i].max_len >= BATCH_SLOT_SIZE);

        char msg[64];
        snprintf(msg, sizeof(msg), "BATCH_MESSAGE_%u", i);
        memcpy(iovecs[i].buf, msg, strlen(msg) + 1);

        tickets[i] = iovecs[i].ticket;
        lens[i] = (uint32_t)strlen(msg) + 1;
    }

    /* Commit the batch */
    rc = rbipc_commit_write_batch(ring, batch_size, tickets, lens);
    assert(rc == RBIPC_OK);

    /* Acquire the batch in 2 chunks of 8 */
    rbipc_rovec_t rovecs[8];
    uint32_t acquired = 0;

    rc = rbipc_read_acquire_batch(ring, 8, rovecs, &acquired);
    assert(rc == RBIPC_OK);
    assert(acquired == 8);

    for (uint32_t i = 0; i < 8; ++i) {
        char expected[64];
        snprintf(expected, sizeof(expected), "BATCH_MESSAGE_%u", i);
        assert(rovecs[i].buf != nullptr);
        assert(rovecs[i].len == strlen(expected) + 1);
        assert(strcmp((const char *)rovecs[i].buf, expected) == 0);
        assert(rovecs[i].ticket == i);
        tickets[i] = rovecs[i].ticket;
    }

    /* Release first 8 */
    rc = rbipc_read_release_batch(ring, 8, tickets);
    assert(rc == RBIPC_OK);

    /* Acquire next 8 */
    rc = rbipc_read_acquire_batch(ring, 8, rovecs, &acquired);
    assert(rc == RBIPC_OK);
    assert(acquired == 8);

    for (uint32_t i = 0; i < 8; ++i) {
        char expected[64];
        snprintf(expected, sizeof(expected), "BATCH_MESSAGE_%u", i + 8);
        assert(rovecs[i].buf != nullptr);
        assert(rovecs[i].len == strlen(expected) + 1);
        assert(strcmp((const char *)rovecs[i].buf, expected) == 0);
        assert(rovecs[i].ticket == i + 8);
        tickets[i] = rovecs[i].ticket;
    }

    /* Release next 8 */
    rc = rbipc_read_release_batch(ring, 8, tickets);
    assert(rc == RBIPC_OK);

    /* Test poison handling in batch read */
    rc = rbipc_reserve_write_batch(ring, 2, iovecs, &reserved);
    assert(rc == RBIPC_OK);
    assert(reserved == 2);

    /* Commit first slot, abort second slot */
    memcpy(iovecs[0].buf, "COMMITTED_SLOT", 15);
    uint64_t t_commit = iovecs[0].ticket;
    uint32_t l_commit = 15;
    assert(rbipc_commit_write_batch(ring, 1, &t_commit, &l_commit) == RBIPC_OK);
    assert(rbipc_abort_write(ring, iovecs[1].ticket) == RBIPC_OK);

    rc = rbipc_read_acquire_batch(ring, 2, rovecs, &acquired);
    assert(rc == RBIPC_OK);
    assert(acquired == 2);
    assert(rovecs[0].buf != nullptr);
    assert(rovecs[0].len == 15);
    assert(rovecs[1].buf == nullptr); /* Poisoned slot */
    assert(rovecs[1].len == 0);

    uint64_t rel_tickets[2] = {rovecs[0].ticket, rovecs[1].ticket};
    assert(rbipc_read_release_batch(ring, 2, rel_tickets) == RBIPC_OK);

    rbipc_detach(ring);
    rbipc_destroy(BATCH_RING_NAME);
}

static void test_batch_nonblock_and_timeout(void) {
    rbipc_destroy(BATCH_RING_NAME);

    rbipc_ring_t *ring = nullptr;
    int rc =
        rbipc_create(BATCH_RING_NAME, BATCH_CAPACITY, BATCH_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    rbipc_rovec_t rovecs[BATCH_CAPACITY];
    uint32_t acquired = 0;
    rbipc_iovec_t iovecs[BATCH_CAPACITY];
    uint32_t reserved = 0;

    /* 1. On empty ring, nonblock acquire must return RBIPC_ERR_EMPTY */
    assert(rbipc_read_acquire_batch_nonblock(ring, 4, rovecs, &acquired) ==
           RBIPC_ERR_EMPTY);

    /* 2. On empty ring, timeout acquire with 1ms timeout must return
     * RBIPC_ERR_TIMEOUT */
    assert(rbipc_read_acquire_batch_timeout(ring, 4, 1000000ULL, rovecs,
                                            &acquired) == RBIPC_ERR_TIMEOUT);

    /* 3. Reserve entire buffer using batch nonblock */
    rc = rbipc_reserve_write_batch_nonblock(ring, BATCH_CAPACITY, iovecs,
                                            &reserved);
    assert(rc == RBIPC_OK);
    assert(reserved == BATCH_CAPACITY);

    /* 4. When full, nonblock write must return RBIPC_ERR_FULL */
    assert(rbipc_reserve_write_batch_nonblock(ring, 1, iovecs, &reserved) ==
           RBIPC_ERR_FULL);

    /* 5. When full, timeout write with 1ms timeout must return
     * RBIPC_ERR_TIMEOUT */
    assert(rbipc_reserve_write_batch_timeout(ring, 1, 1000000ULL, iovecs,
                                             &reserved) == RBIPC_ERR_TIMEOUT);

    /* 6. Commit all reserved slots */
    uint64_t tickets[BATCH_CAPACITY];
    uint32_t lens[BATCH_CAPACITY];
    for (uint32_t i = 0; i < BATCH_CAPACITY; ++i) {
        tickets[i] = iovecs[i].ticket;
        lens[i] = 16;
    }
    assert(rbipc_commit_write_batch(ring, BATCH_CAPACITY, tickets, lens) ==
           RBIPC_OK);

    /* 7. Acquire using batch timeout */
    rc = rbipc_read_acquire_batch_timeout(ring, 16, 1000000ULL, rovecs,
                                          &acquired);
    assert(rc == RBIPC_OK);
    assert(acquired == 16);

    uint64_t rel_tickets[BATCH_CAPACITY];
    for (uint32_t i = 0; i < 16; ++i) {
        rel_tickets[i] = rovecs[i].ticket;
    }
    assert(rbipc_read_release_batch(ring, 16, rel_tickets) == RBIPC_OK);

    /* Clean up remaining unread */
    rc = rbipc_read_acquire_batch_nonblock(ring, BATCH_CAPACITY, rovecs,
                                           &acquired);
    assert(rc == RBIPC_OK);
    for (uint32_t i = 0; i < acquired; ++i) {
        rel_tickets[i] = rovecs[i].ticket;
    }
    assert(rbipc_read_release_batch(ring, acquired, rel_tickets) == RBIPC_OK);

    rbipc_detach(ring);
    rbipc_destroy(BATCH_RING_NAME);
}

static void test_batch_vector_scanning(void) {
    rbipc_destroy(BATCH_RING_NAME);
    rbipc_ring_t *ring = nullptr;
    int rc =
        rbipc_create(BATCH_RING_NAME, BATCH_CAPACITY, BATCH_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    rbipc_iovec_t iovecs[BATCH_CAPACITY];
    rbipc_rovec_t rovecs[BATCH_CAPACITY];
    uint32_t reserved = 0;
    uint32_t acquired = 0;

    /* Test various batch counts: 1, 3, 4, 7, 12, 16, 20 */
    uint32_t test_sizes[] = {1, 3, 4, 7, 12, 16, 20};
    for (size_t s = 0; s < RBIPC_COUNTOF(test_sizes); ++s) {
        uint32_t sz = test_sizes[s];
        rc = rbipc_reserve_write_batch(ring, sz, iovecs, &reserved);
        assert(rc == RBIPC_OK);
        assert(reserved == sz);

        uint64_t tickets[BATCH_CAPACITY];
        uint32_t lens[BATCH_CAPACITY];
        for (uint32_t i = 0; i < sz; ++i) {
            tickets[i] = iovecs[i].ticket;
            lens[i] = 32;
        }
        rc = rbipc_commit_write_batch(ring, sz, tickets, lens);
        assert(rc == RBIPC_OK);

        rc = rbipc_read_acquire_batch(ring, sz, rovecs, &acquired);
        assert(rc == RBIPC_OK);
        assert(acquired == sz);

        for (uint32_t i = 0; i < sz; ++i) {
            tickets[i] = rovecs[i].ticket;
        }
        rc = rbipc_read_release_batch(ring, sz, tickets);
        assert(rc == RBIPC_OK);
    }

    /* Test across wrap-around boundary */
    /* Advance write_ticket near end of ring: capacity is 64 */
    /* Currently ticket position is sum(test_sizes) = 1+3+4+7+12+16+20 = 63 */
    /* Next reservation of 8 crosses boundary 64 (0) */
    rc = rbipc_reserve_write_batch(ring, 8, iovecs, &reserved);
    assert(rc == RBIPC_OK);
    assert(reserved == 8);

    uint64_t tickets[8];
    uint32_t lens[8];
    for (uint32_t i = 0; i < 8; ++i) {
        tickets[i] = iovecs[i].ticket;
        lens[i] = 16;
    }
    rc = rbipc_commit_write_batch(ring, 8, tickets, lens);
    assert(rc == RBIPC_OK);

    rc = rbipc_read_acquire_batch(ring, 8, rovecs, &acquired);
    assert(rc == RBIPC_OK);
    assert(acquired == 8);

    for (uint32_t i = 0; i < 8; ++i) {
        tickets[i] = rovecs[i].ticket;
    }
    rc = rbipc_read_release_batch(ring, 8, tickets);
    assert(rc == RBIPC_OK);

    rbipc_detach(ring);
    rbipc_destroy(BATCH_RING_NAME);
}

static void test_batch_soa_contiguous_simd(void) {
    rbipc_ring_t *ring = nullptr;
    uint32_t flags = RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED |
                     RBIPC_FLAG_SOA;
    int rc = rbipc_create_ex(nullptr, BATCH_CAPACITY, BATCH_SLOT_SIZE, flags, 0,
                             &ring);
    assert(rc == RBIPC_OK);
    assert(rbipc_ring_is_soa(ring));

    rbipc_iovec_t iovecs[32];
    rbipc_rovec_t rovecs[32];
    uint64_t tickets[32];
    uint32_t lens[32];
    for (int round = 0; round < 16; ++round) {
        uint32_t reserved = 0;
        assert(rbipc_reserve_write_batch(ring, 16, iovecs, &reserved) ==
               RBIPC_OK);
        assert(reserved == 16);
        for (uint32_t i = 0; i < 16; ++i) {
            memset(iovecs[i].buf, (int)(round + (int)i), 32);
            tickets[i] = iovecs[i].ticket;
            lens[i] = 32;
        }
        assert(rbipc_commit_write_batch(ring, 16, tickets, lens) == RBIPC_OK);

        uint32_t acquired = 0;
        assert(rbipc_read_acquire_batch(ring, 16, rovecs, &acquired) ==
               RBIPC_OK);
        assert(acquired == 16);
        for (uint32_t i = 0; i < 16; ++i) {
            assert(rovecs[i].len == 32);
            assert(((const uint8_t *)rovecs[i].buf)[0] ==
                   (uint8_t)(round + (int)i));
            tickets[i] = rovecs[i].ticket;
        }
        assert(rbipc_read_release_batch(ring, 16, tickets) == RBIPC_OK);
    }
    assert(rbipc_detach(ring) == RBIPC_OK);
}

static void test_batch_soa_all_tiers_and_stats(void) {
    const uint32_t flag_sets[] = {
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA,
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_PACKED,
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_TRUSTED,
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_TRUSTED |
            RBIPC_FLAG_PACKED,
    };

    for (size_t f = 0; f < RBIPC_COUNTOF(flag_sets); ++f) {
        rbipc_ring_t *ring = nullptr;
        assert(rbipc_create_ex(nullptr, BATCH_CAPACITY, BATCH_SLOT_SIZE,
                               flag_sets[f], 0, &ring) == RBIPC_OK);
        assert(rbipc_ring_is_soa(ring));

        /* Batch commit and verify rbipc_get_slot_stats sees committed slots */
        rbipc_iovec_t iovecs[8];
        rbipc_rovec_t rovecs[8];
        uint64_t tickets[8];
        uint32_t lens[8];
        uint32_t reserved = 0;
        assert(rbipc_reserve_write_batch(ring, 8, iovecs, &reserved) ==
               RBIPC_OK);
        assert(reserved == 8);
        for (uint32_t i = 0; i < 8; ++i) {
            memset(iovecs[i].buf, (int)(0xA0 + i), 24);
            tickets[i] = iovecs[i].ticket;
            lens[i] = 24;
        }
        assert(rbipc_commit_write_batch(ring, 8, tickets, lens) == RBIPC_OK);

        /* Aborting an already-committed ticket must fail with BUSY and NOT
         * clobber soa_lens[0] */
        assert(rbipc_abort_write(ring, tickets[0]) == RBIPC_ERR_BUSY);

        rbipc_slot_stats_t sstats;
        assert(rbipc_get_slot_stats(ring, &sstats) == RBIPC_OK);
        assert(sstats.committed_count == 8);

        uint32_t acquired = 0;
        assert(rbipc_read_acquire_batch(ring, 8, rovecs, &acquired) ==
               RBIPC_OK);
        assert(acquired == 8);
        for (uint32_t i = 0; i < 8; ++i) {
            assert(rovecs[i].len == 24);
            assert(((const uint8_t *)rovecs[i].buf)[0] == (uint8_t)(0xA0 + i));
            tickets[i] = rovecs[i].ticket;
        }
        assert(rbipc_read_release_batch(ring, 8, tickets) == RBIPC_OK);

        /* Verify single-slot abort_write + read returns RBIPC_ERR_POISONED
         * uniformly across all modes (packed, unpacked, trusted, zero-trust) */
        void *wbuf = nullptr;
        uint64_t wt = 0;
        assert(rbipc_reserve_write(ring, 16, &wbuf, &wt) == RBIPC_OK);
        assert(rbipc_abort_write(ring, wt) == RBIPC_OK);
        const void *rbuf = nullptr;
        uint32_t rlen = 0;
        uint64_t rt = 0;
        int rrc = rbipc_read_acquire(ring, &rbuf, &rlen, &rt);
        assert(rrc == RBIPC_ERR_POISONED);
        /* No explicit release: the acquire self-released the poisoned claim
         * (Phase 20.7) across all modes. */

        assert(rbipc_detach(ring) == RBIPC_OK);
    }
}

static void test_batch_ergonomic_iovecs_rovecs_all_modes(void) {
    assert(rbipc_get_capacity(nullptr) == 0);

    const uint32_t flag_sets[] = {
        RBIPC_SHM_ANON,
        RBIPC_SHM_ANON | RBIPC_FLAG_PACKED,
        RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED,
        RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED,
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA,
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_PACKED,
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_TRUSTED,
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_TRUSTED |
            RBIPC_FLAG_PACKED,
        RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_TRUSTED |
            RBIPC_FLAG_PACKED | RBIPC_FLAG_CACHE_REMAP,
    };

    for (size_t f = 0; f < RBIPC_COUNTOF(flag_sets); ++f) {
        rbipc_ring_t *ring = nullptr;
        assert(rbipc_create_ex(nullptr, BATCH_CAPACITY, BATCH_SLOT_SIZE,
                               flag_sets[f], 0, &ring) == RBIPC_OK);
        assert(rbipc_get_capacity(ring) == BATCH_CAPACITY);

        rbipc_stats_t st;
        assert(rbipc_get_stats(ring, &st) == RBIPC_OK);
        assert(st.capacity == rbipc_get_capacity(ring));

        /* Parameter validation */
        rbipc_iovec_t iovs[16];
        rbipc_rovec_t rovs[16];
        assert(rbipc_commit_write_iovecs(nullptr, 1, iovs) == RBIPC_ERR_INVAL);
        assert(rbipc_commit_write_iovecs(ring, 1, nullptr) == RBIPC_ERR_INVAL);
        assert(rbipc_commit_write_iovecs(ring, 0, iovs) == RBIPC_ERR_INVAL);
        assert(rbipc_abort_write_batch(nullptr, 1, iovs) == RBIPC_ERR_INVAL);
        assert(rbipc_abort_write_batch(ring, 1, nullptr) == RBIPC_ERR_INVAL);
        assert(rbipc_abort_write_batch(ring, 0, iovs) == RBIPC_ERR_INVAL);
        assert(rbipc_read_release_rovecs(nullptr, 1, rovs) == RBIPC_ERR_INVAL);
        assert(rbipc_read_release_rovecs(ring, 1, nullptr) == RBIPC_ERR_INVAL);
        assert(rbipc_read_release_rovecs(ring, 0, rovs) == RBIPC_ERR_INVAL);

        /* Variable-length commit via iovecs + direct release via rovecs */
        const uint32_t var_lens[8] = {0, 1, 7, 16, 33, 64, 127, 128};
        uint32_t reserved = 0;
        assert(rbipc_reserve_write_batch(ring, 8, iovs, &reserved) == RBIPC_OK);
        assert(reserved == 8);

        /* Overflow length rejected without committing */
        iovs[0].max_len = BATCH_SLOT_SIZE + 1U;
        assert(rbipc_commit_write_iovecs(ring, 8, iovs) == RBIPC_ERR_INVAL);

        for (uint32_t i = 0; i < 8; ++i) {
            if (var_lens[i] > 0) {
                memset(iovs[i].buf, (int)(0x30U + i), var_lens[i]);
            }
            iovs[i].max_len = var_lens[i];
        }
        assert(rbipc_commit_write_iovecs(ring, 8, iovs) == RBIPC_OK);

        uint32_t acquired = 0;
        assert(rbipc_read_acquire_batch(ring, 8, rovs, &acquired) == RBIPC_OK);
        assert(acquired == 8);
        for (uint32_t i = 0; i < 8; ++i) {
            assert(rovs[i].buf != nullptr);
            assert(rovs[i].len == var_lens[i]);
            for (uint32_t b = 0; b < var_lens[i]; ++b) {
                assert(((const uint8_t *)rovs[i].buf)[b] ==
                       (uint8_t)(0x30U + i));
            }
        }
        assert(rbipc_read_release_rovecs(ring, acquired, rovs) == RBIPC_OK);

        /* Partial commit (5 slots) + tail batch abort (3 slots) */
        assert(rbipc_reserve_write_batch(ring, 8, iovs, &reserved) == RBIPC_OK);
        assert(reserved == 8);
        for (uint32_t i = 0; i < 5; ++i) {
            memset(iovs[i].buf, (int)(0x70U + i), 32);
            iovs[i].max_len = 32;
        }
        assert(rbipc_commit_write_iovecs(ring, 5, iovs) == RBIPC_OK);
        assert(rbipc_abort_write_batch(ring, 3, &iovs[5]) == RBIPC_OK);

        /* Double-abort must report RBIPC_ERR_BUSY */
        assert(rbipc_abort_write_batch(ring, 3, &iovs[5]) == RBIPC_ERR_BUSY);

        assert(rbipc_get_stats(ring, &st) == RBIPC_OK);
        assert(st.poisoned_slots_count == 3);

        /* Consumer acquires all 8 slots: 5 valid + 3 poisoned */
        uint32_t total_acq = 0;
        uint32_t valid_seen = 0;
        uint32_t poison_seen = 0;
        while (total_acq < 8) {
            assert(rbipc_read_acquire_batch(ring, 8 - total_acq, rovs,
                                            &acquired) == RBIPC_OK);
            for (uint32_t i = 0; i < acquired; ++i) {
                if (rovs[i].buf == nullptr) {
                    assert(rovs[i].len == 0);
                    poison_seen++;
                } else {
                    assert(rovs[i].len == 32);
                    assert(((const uint8_t *)rovs[i].buf)[0] ==
                           (uint8_t)(0x70U + valid_seen));
                    valid_seen++;
                }
            }
            assert(rbipc_read_release_rovecs(ring, acquired, rovs) == RBIPC_OK);
            total_acq += acquired;
        }
        assert(valid_seen == 5);
        assert(poison_seen == 3);

        /* Mixed committed + uncommitted abort: poisons remaining uncommitted
         * slots while returning RBIPC_ERR_BUSY */
        assert(rbipc_reserve_write_batch(ring, 4, iovs, &reserved) == RBIPC_OK);
        assert(reserved == 4);
        iovs[0].max_len = 8;
        memset(iovs[0].buf, 0xEE, 8);
        assert(rbipc_commit_write_iovecs(ring, 1, iovs) == RBIPC_OK);
        assert(rbipc_abort_write_batch(ring, 4, iovs) == RBIPC_ERR_BUSY);

        total_acq = 0;
        valid_seen = 0;
        poison_seen = 0;
        while (total_acq < 4) {
            assert(rbipc_read_acquire_batch(ring, 4 - total_acq, rovs,
                                            &acquired) == RBIPC_OK);
            for (uint32_t i = 0; i < acquired; ++i) {
                if (rovs[i].buf == nullptr) {
                    poison_seen++;
                } else {
                    valid_seen++;
                }
            }
            assert(rbipc_read_release_rovecs(ring, acquired, rovs) == RBIPC_OK);
            total_acq += acquired;
        }
        assert(valid_seen == 1);
        assert(poison_seen == 3);

        /* Full wraparound reuse after aborts proves zero stuck tickets */
        for (uint32_t r = 0; r < BATCH_CAPACITY / 8U; ++r) {
            assert(rbipc_reserve_write_batch(ring, 8, iovs, &reserved) ==
                   RBIPC_OK);
            assert(reserved == 8);
            for (uint32_t i = 0; i < 8; ++i) {
                iovs[i].max_len = 16;
                memset(iovs[i].buf, (int)(r & 0xFFU), 16);
            }
            assert(rbipc_commit_write_iovecs(ring, 8, iovs) == RBIPC_OK);
            assert(rbipc_read_acquire_batch(ring, 8, rovs, &acquired) ==
                   RBIPC_OK);
            assert(acquired == 8);
            assert(rbipc_read_release_rovecs(ring, acquired, rovs) == RBIPC_OK);
        }

        assert(rbipc_detach(ring) == RBIPC_OK);
    }
}

typedef struct {
    rbipc_ring_t *ring;
    uint32_t base_id;
    uint32_t total_slots;
    bool inject_aborts;
    RBIPC_ATOMIC(uint64_t) * expected_valid;
    RBIPC_ATOMIC(uint64_t) * expected_poison;
    RBIPC_ATOMIC(uint64_t) * expected_sum;
} ergonomic_prod_ctx_t;

typedef struct {
    rbipc_ring_t *ring;
    uint32_t total_slots;
    RBIPC_ATOMIC(uint32_t) * seen_bitmap;
    RBIPC_ATOMIC(uint64_t) * actual_valid;
    RBIPC_ATOMIC(uint64_t) * actual_poison;
    RBIPC_ATOMIC(uint64_t) * actual_sum;
} ergonomic_cons_ctx_t;

static void *ergonomic_mpmc_producer(void *arg) {
    ergonomic_prod_ctx_t *ctx = (ergonomic_prod_ctx_t *)arg;
    rbipc_iovec_t iovs[32];
    uint32_t done = 0;
    uint32_t batch_idx = 0;
    while (done < ctx->total_slots) {
        uint32_t req = ctx->total_slots - done;
        if (req > 32U) {
            req = 32U;
        }
        uint32_t res = 0;
        assert(rbipc_reserve_write_batch(ctx->ring, req, iovs, &res) ==
               RBIPC_OK);
        assert(res > 0);
        uint32_t commit_n = res;
        if (ctx->inject_aborts && (batch_idx % 7U == 0U) && res > 2U) {
            commit_n = res - 2U;
        }
        for (uint32_t i = 0; i < commit_n; ++i) {
            uint32_t id = ctx->base_id + done + i;
            memcpy(iovs[i].buf, &id, sizeof(id));
            iovs[i].max_len = sizeof(id);
            atomic_fetch_add_explicit(ctx->expected_sum, (uint64_t)id,
                                      memory_order_relaxed);
        }
        if (commit_n > 0) {
            assert(rbipc_commit_write_iovecs(ctx->ring, commit_n, iovs) ==
                   RBIPC_OK);
            atomic_fetch_add_explicit(ctx->expected_valid, commit_n,
                                      memory_order_relaxed);
        }
        if (commit_n < res) {
            uint32_t abort_n = res - commit_n;
            assert(rbipc_abort_write_batch(ctx->ring, abort_n,
                                           &iovs[commit_n]) == RBIPC_OK);
            atomic_fetch_add_explicit(ctx->expected_poison, abort_n,
                                      memory_order_relaxed);
        }
        done += res;
        batch_idx++;
    }
    return nullptr;
}

static void *ergonomic_mpmc_consumer(void *arg) {
    ergonomic_cons_ctx_t *ctx = (ergonomic_cons_ctx_t *)arg;
    rbipc_rovec_t rovs[32];
    uint32_t done = 0;
    while (done < ctx->total_slots) {
        uint32_t req = ctx->total_slots - done;
        if (req > 32U) {
            req = 32U;
        }
        uint32_t acq = 0;
        assert(rbipc_read_acquire_batch(ctx->ring, req, rovs, &acq) ==
               RBIPC_OK);
        assert(acq > 0);
        for (uint32_t i = 0; i < acq; ++i) {
            if (rovs[i].buf == nullptr) {
                assert(rovs[i].len == 0);
                atomic_fetch_add_explicit(ctx->actual_poison, 1,
                                          memory_order_relaxed);
            } else {
                assert(rovs[i].len == sizeof(uint32_t));
                uint32_t id = 0;
                memcpy(&id, rovs[i].buf, sizeof(id));
                uint32_t prev = atomic_fetch_add_explicit(
                    &ctx->seen_bitmap[id], 1, memory_order_relaxed);
                assert(prev == 0);
                atomic_fetch_add_explicit(ctx->actual_sum, (uint64_t)id,
                                          memory_order_relaxed);
                atomic_fetch_add_explicit(ctx->actual_valid, 1,
                                          memory_order_relaxed);
            }
        }
        assert(rbipc_read_release_rovecs(ctx->ring, acq, rovs) == RBIPC_OK);
        done += acq;
    }
    return nullptr;
}

static void test_batch_ergonomic_mpmc_formal_conservation(void) {
    const uint32_t per_worker = 8192U;
    const uint32_t total = per_worker * 2U;
    rbipc_ring_t *ring = nullptr;
    assert(rbipc_create_ex(nullptr, 256, 64,
                           RBIPC_SHM_ANON | RBIPC_FLAG_SOA | RBIPC_FLAG_PACKED |
                               RBIPC_FLAG_CACHE_REMAP,
                           0, &ring) == RBIPC_OK);

    RBIPC_ATOMIC(uint32_t) *seen =
        calloc(total, sizeof(RBIPC_ATOMIC(uint32_t)));
    assert(seen != nullptr);
    RBIPC_ATOMIC(uint64_t) exp_valid = 0, exp_poison = 0, exp_sum = 0;
    RBIPC_ATOMIC(uint64_t) act_valid = 0, act_poison = 0, act_sum = 0;

    ergonomic_prod_ctx_t pctx[2] = {
        {ring, 0, per_worker, true, &exp_valid, &exp_poison, &exp_sum},
        {ring, per_worker, per_worker, false, &exp_valid, &exp_poison,
         &exp_sum},
    };
    ergonomic_cons_ctx_t cctx[2] = {
        {ring, per_worker, seen, &act_valid, &act_poison, &act_sum},
        {ring, per_worker, seen, &act_valid, &act_poison, &act_sum},
    };

    pthread_t pth[2], cth[2];
    for (int i = 0; i < 2; ++i) {
        assert(pthread_create(&cth[i], nullptr, ergonomic_mpmc_consumer,
                              &cctx[i]) == 0);
        assert(pthread_create(&pth[i], nullptr, ergonomic_mpmc_producer,
                              &pctx[i]) == 0);
    }
    for (int i = 0; i < 2; ++i) {
        assert(pthread_join(pth[i], nullptr) == 0);
        assert(pthread_join(cth[i], nullptr) == 0);
    }

    assert(atomic_load(&act_valid) == atomic_load(&exp_valid));
    assert(atomic_load(&act_poison) == atomic_load(&exp_poison));
    assert(atomic_load(&act_valid) + atomic_load(&act_poison) == total);
    assert(atomic_load(&act_sum) == atomic_load(&exp_sum));
    assert(atomic_load(&exp_poison) > 0);

    rbipc_stats_t st;
    assert(rbipc_get_stats(ring, &st) == RBIPC_OK);
    assert(st.backlog == 0);
    assert(st.write_ticket == total);
    assert(st.read_ticket == total);
    assert(st.poisoned_slots_count == atomic_load(&exp_poison));

    free(seen);
    assert(rbipc_detach(ring) == RBIPC_OK);
}

int main(void) {
    printf("[test_io_batch] Running B-Queue batching tests...\n");
    test_batch_validation();
    test_batch_roundtrip();
    test_batch_nonblock_and_timeout();
    test_batch_vector_scanning();
    test_batch_soa_contiguous_simd();
    test_batch_soa_all_tiers_and_stats();
    test_batch_ergonomic_iovecs_rovecs_all_modes();
    test_batch_ergonomic_mpmc_formal_conservation();
    printf("[test_io_batch] All tests passed successfully.\n");
    return 0;
}
