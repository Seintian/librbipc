/**
 * @file test_io_batch.c
 * @brief Unit and integration tests for B-Queue batching operations
 */

#include "rbipc.h"
#include "rbipc_cstd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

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
    for (size_t s = 0; s < sizeof(test_sizes) / sizeof(test_sizes[0]); ++s) {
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

    for (size_t f = 0; f < sizeof(flag_sets) / sizeof(flag_sets[0]); ++f) {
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

        /* Verify single-slot abort_write + read returns RBIPC_ERR_POISONED on
         * packed trusted & zero-trust modes */
        void *wbuf = nullptr;
        uint64_t wt = 0;
        assert(rbipc_reserve_write(ring, 16, &wbuf, &wt) == RBIPC_OK);
        assert(rbipc_abort_write(ring, wt) == RBIPC_OK);
        const void *rbuf = nullptr;
        uint32_t rlen = 0;
        uint64_t rt = 0;
        int rrc = rbipc_read_acquire(ring, &rbuf, &rlen, &rt);
        if ((flag_sets[f] & RBIPC_FLAG_PACKED) ||
            !(flag_sets[f] & RBIPC_FLAG_TRUSTED)) {
            assert(rrc == RBIPC_ERR_POISONED);
        } else {
            assert(rrc == RBIPC_OK && rlen == 0);
        }
        assert(rbipc_read_release(ring, rt) == RBIPC_OK);

        assert(rbipc_detach(ring) == RBIPC_OK);
    }
}

int main(void) {
    printf("[test_io_batch] Running B-Queue batching tests...\n");
    test_batch_validation();
    test_batch_roundtrip();
    test_batch_nonblock_and_timeout();
    test_batch_vector_scanning();
    test_batch_soa_contiguous_simd();
    test_batch_soa_all_tiers_and_stats();
    printf("[test_io_batch] All tests passed successfully.\n");
    return 0;
}
