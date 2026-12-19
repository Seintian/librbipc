/**
 * @file test_unit_dma.c
 * @brief Unit tests for hardware-assisted DMA offload engine (Intel DSA) and
 * streaming fallback.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_io.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DMA_RING_CAPACITY 16U
#define DMA_RING_SLOT_SIZE 16384U

static void test_dma_probes(void) {
    bool dma_supported = rbipc_dma_available();
    printf("  [probe] Intel Data Streaming Accelerator (DSA) available: %s\n",
           dma_supported ? "YES (/dev/dsa work queues active)"
                         : "NO (using vector streaming fallback)");
}

static void test_dma_param_validation(void) {
    rbipc_ring_t *ring = nullptr;
    int rc =
        rbipc_create(nullptr, DMA_RING_CAPACITY, DMA_RING_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    char buf[64] = RBIPC_ZERO_INIT;
    assert(rbipc_write_dma(nullptr, buf, sizeof(buf)) == RBIPC_ERR_INVAL);
    assert(rbipc_write_dma(ring, nullptr, sizeof(buf)) == RBIPC_ERR_INVAL);
    assert(rbipc_write_dma(ring, buf, 0) == RBIPC_ERR_INVAL);

    assert(rbipc_write_dma_timeout(nullptr, buf, sizeof(buf), 1000) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_write_dma_timeout(ring, nullptr, sizeof(buf), 1000) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_write_dma_timeout(ring, buf, 0, 1000) == RBIPC_ERR_INVAL);

    rbipc_detach(ring);
}

static void test_dma_small_payload(void) {
    rbipc_ring_t *ring = nullptr;
    int rc =
        rbipc_create(nullptr, DMA_RING_CAPACITY, DMA_RING_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    const char msg[] = "Small DMA test message";
    rc = rbipc_write_dma(ring, msg, sizeof(msg));
    assert(rc == RBIPC_OK);

    char recv_buf[128] = RBIPC_ZERO_INIT;
    uint32_t bytes_read = 0;
    rc = rbipc_read(ring, recv_buf, sizeof(recv_buf), &bytes_read);
    assert(rc == RBIPC_OK);
    assert(bytes_read == sizeof(msg));
    assert(strcmp(recv_buf, msg) == 0);

    rbipc_detach(ring);
}

static void test_dma_large_payload(void) {
    rbipc_ring_t *ring = nullptr;
    int rc =
        rbipc_create(nullptr, DMA_RING_CAPACITY, DMA_RING_SLOT_SIZE, &ring);
    assert(rc == RBIPC_OK);

    size_t large_len = 8192;
    char *large_src = (char *)malloc(large_len);
    char *large_dst = (char *)malloc(large_len);
    assert(large_src && large_dst);

    for (size_t i = 0; i < large_len; ++i) {
        large_src[i] = (char)(i & 0xFF);
    }

    rc = rbipc_write_dma(ring, large_src, large_len);
    assert(rc == RBIPC_OK);

    uint32_t bytes_read = 0;
    rc = rbipc_read(ring, large_dst, large_len, &bytes_read);
    assert(rc == RBIPC_OK);
    assert(bytes_read == large_len);
    assert(memcmp(large_src, large_dst, large_len) == 0);

    /* Test with timeout */
    rc = rbipc_write_dma_timeout(ring, large_src, large_len, 1000000000ULL);
    assert(rc == RBIPC_OK);

    bytes_read = 0;
    rc = rbipc_read(ring, large_dst, large_len, &bytes_read);
    assert(rc == RBIPC_OK);
    assert(bytes_read == large_len);
    assert(memcmp(large_src, large_dst, large_len) == 0);

    free(large_src);
    free(large_dst);
    rbipc_detach(ring);
}

static void test_dma_nonblock(void) {
    rbipc_ring_t *ring = nullptr;
    int rc = rbipc_create_anon(4, 256, &ring);
    assert(rc == RBIPC_OK);
    assert(rbipc_get_capacity(ring) == 4);

    char msg[64];
    memset(msg, 0x5B, sizeof(msg));

    assert(rbipc_write_dma_nonblock(nullptr, msg, sizeof(msg)) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_write_dma_nonblock(ring, nullptr, sizeof(msg)) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_write_dma_nonblock(ring, msg, 0) == RBIPC_ERR_INVAL);
    assert(rbipc_write_dma_nonblock(ring, msg, 512) == RBIPC_ERR_INVAL);

    for (int i = 0; i < 4; ++i) {
        msg[0] = (char)i;
        assert(rbipc_write_dma_nonblock(ring, msg, sizeof(msg)) == RBIPC_OK);
    }
    assert(rbipc_write_dma_nonblock(ring, msg, sizeof(msg)) == RBIPC_ERR_FULL);

    char out[64];
    uint32_t out_len = 0;
    assert(rbipc_read_nonblock(ring, out, sizeof(out), &out_len) == RBIPC_OK);
    assert(out_len == sizeof(msg));
    assert(out[0] == 0);

    msg[0] = 42;
    assert(rbipc_write_dma_nonblock(ring, msg, sizeof(msg)) == RBIPC_OK);

    rbipc_detach(ring);
}

static void test_dma_timeout_fallback(void) {
    /* Regression (BUG-12 contract): the caller's deadline bounds the whole
     * operation. On this host (no DSA hardware) the dispatch phase is
     * unreachable, so the deadline is exercised through the reservation phase:
     * a full ring with a tiny timeout must fail with RBIPC_ERR_TIMEOUT (never
     * hang), and a successful fallback write must publish readable data. */
    rbipc_ring_t *ring = nullptr;
    assert(rbipc_create_anon(2, 256, &ring) == RBIPC_OK);

    char msg[64];
    memset(msg, 0x3C, sizeof(msg));
    assert(rbipc_write_dma_timeout(ring, msg, sizeof(msg), 1U) == RBIPC_OK);

    /* Fill the ring, then a 1 ns deadline must time out instead of blocking. */
    assert(rbipc_write_dma_timeout(ring, msg, sizeof(msg), 1U) == RBIPC_OK);
    assert(rbipc_write_dma_timeout(ring, msg, sizeof(msg), 1U) ==
           RBIPC_ERR_TIMEOUT);

    /* Drain and verify content integrity of the fallback writes. */
    char out[64];
    uint32_t out_len = 0;
    assert(rbipc_read_nonblock(ring, out, sizeof(out), &out_len) == RBIPC_OK);
    assert(out_len == sizeof(msg));
    assert(out[0] == (char)0x3C);

    rbipc_detach(ring);
}

int main(void) {
    printf("[test_unit_dma] Running Intel DSA hardware DMA offload tests...\n");

    test_dma_probes();
    test_dma_param_validation();
    test_dma_small_payload();
    test_dma_large_payload();
    test_dma_nonblock();
    test_dma_timeout_fallback();

    printf("[test_unit_dma] All DMA offload tests passed successfully.\n");
    return 0;
}
