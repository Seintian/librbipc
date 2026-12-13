/**
 * @file test_unit_predicates.c
 * @brief Unit tests for domain predicates pattern and invariant assertions
 */

#include "rbipc.h"
#include "rbipc_predicate.h"
#include "rbipc_sync.h"

#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <limits.h>

static void test_pointer_and_descriptor_predicates(void) {
    int dummy = 42;
    assert(rbipc_is_valid_ptr(&dummy) == true);
    assert(rbipc_is_valid_ptr(nullptr) == false);

    assert(rbipc_is_null(nullptr) == true);
    assert(rbipc_is_null(&dummy) == false);

    assert(rbipc_is_valid_fd(0) == true);
    assert(rbipc_is_valid_fd(3) == true);
    assert(rbipc_is_valid_fd(-1) == false);
    assert(rbipc_is_valid_fd(-99) == false);

    assert(rbipc_is_valid_shm_name("/my_ring") == true);
    assert(rbipc_is_valid_shm_name("/") ==
           false); /* Empty identifier after leading slash rejected */
    assert(rbipc_is_valid_shm_name("/nested/ring") ==
           false); /* Nested slashes prohibited by POSIX standard */
    assert(rbipc_is_valid_shm_name("/dev/shm/ring") ==
           false); /* Filesystem path with multiple slashes prohibited */
    assert(rbipc_is_valid_shm_name("my_ring") ==
           false); /* Missing leading slash */
    assert(rbipc_is_valid_shm_name(nullptr) == false);

    char long_name[NAME_MAX + 2];
    long_name[0] = '/';
    memset(long_name + 1, 'a', NAME_MAX);
    long_name[NAME_MAX + 1] = '\0';
    assert(rbipc_is_valid_shm_name(long_name) ==
           false); /* Exceeds NAME_MAX characters */

    long_name[NAME_MAX] = '\0';
    assert(rbipc_is_valid_shm_name(long_name) ==
           true); /* Exactly NAME_MAX characters */
}

static void test_arithmetic_and_geometry_predicates(void) {
    assert(rbipc_is_power_of_two(0) == false);
    assert(rbipc_is_power_of_two(1) == true);
    assert(rbipc_is_power_of_two(2) == true);
    assert(rbipc_is_power_of_two(3) == false);
    assert(rbipc_is_power_of_two(4) == true);
    assert(rbipc_is_power_of_two(1024) == true);
    assert(rbipc_is_power_of_two(1025) == false);

    assert(rbipc_is_valid_capacity(0) == false);
    assert(rbipc_is_valid_capacity(1) == false);
    assert(rbipc_is_valid_capacity(RBIPC_MIN_CAPACITY) == true);
    assert(rbipc_is_valid_capacity(RBIPC_MAX_CAPACITY) == true);
    assert(rbipc_is_valid_capacity(RBIPC_MAX_CAPACITY * 2ULL) == false);
    assert(rbipc_is_valid_capacity(1024) == true);
    assert(rbipc_is_valid_capacity(1023) == false);

    assert(rbipc_is_valid_slot_size(0) == false);
    assert(rbipc_is_valid_slot_size(64) == true);
    assert(rbipc_is_valid_slot_size(RBIPC_MAX_SLOT_SIZE) == true);
    assert(rbipc_is_valid_slot_size(RBIPC_MAX_SLOT_SIZE + 1) == false);
    assert(rbipc_is_valid_slot_size(UINT32_MAX) == false);

    assert(rbipc_is_valid_page_size(0) == false);
    assert(rbipc_is_valid_page_size(4096) == true);
    assert(rbipc_is_valid_page_size(65536) == true);
    assert(rbipc_is_valid_page_size(4000) == false);
}

static void test_sequence_and_slot_predicates(void) {
    assert(rbipc_seq_is_equal(100, 100) == true);
    assert(rbipc_seq_is_equal(100, 101) == false);
    assert(rbipc_seq_is_ahead(101, 100) == true);
    assert(rbipc_seq_is_ahead(100, 101) == false);
    assert(rbipc_seq_is_behind(100, 101) == true);
    assert(rbipc_seq_is_behind(101, 100) == false);

    /* Slot vacancy: sequence == ticket */
    assert(rbipc_slot_is_vacant(0, 0) == true);
    assert(rbipc_slot_is_vacant(10, 10) == true);
    assert(rbipc_slot_is_vacant(9, 10) == false);

    /* Slot readiness: sequence == ticket + 1 */
    assert(rbipc_slot_is_ready(1, 0) == true);
    assert(rbipc_slot_is_ready(11, 10) == true);
    assert(rbipc_slot_is_ready(10, 10) == false);

    /* Slot states */
    assert(rbipc_slot_state_is_empty(RBIPC_SLOT_EMPTY) == true);
    assert(rbipc_slot_state_is_empty(RBIPC_SLOT_RESERVED) == false);
    assert(rbipc_slot_state_is_reserving(RBIPC_SLOT_RESERVING) == true);
    assert(rbipc_slot_state_is_reserved(RBIPC_SLOT_RESERVED) == true);
    assert(rbipc_slot_state_is_committed(RBIPC_SLOT_COMMITTED) == true);
    assert(rbipc_slot_state_is_poisoned(RBIPC_SLOT_POISONED) == true);
}

static void test_header_and_sync_predicates(void) {
    rbipc_shm_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    assert(rbipc_header_is_valid(&hdr) == false);

    atomic_init(&hdr.magic, htole64(RBIPC_MAGIC));
    hdr.version = htole32(RBIPC_VERSION);
    hdr.flags = 0;
    hdr.capacity = htole32(1024);
    hdr.capacity_mask = htole32(1023);
    hdr.slot_size = htole32(256);
    hdr.data_offset = htole64(4096);
    hdr.data_size = htole64(262144);
    hdr.total_shm_size = htole64(hdr.data_offset + hdr.data_size);
    hdr.header_crc = htole32(rbipc_header_calc_crc(&hdr));
    assert(rbipc_header_is_valid(&hdr) == true);

    rbipc_shm_header_t bad_hdr = hdr;
    bad_hdr.magic = 0;
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    /* Byte-swapped foreign endianness magic rejected */
    bad_hdr = hdr;
    bad_hdr.magic = __builtin_bswap64(RBIPC_MAGIC);
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    /* Corrupted version */
    bad_hdr = hdr;
    bad_hdr.version = 999;
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    /* Corrupted CRC32C */
    bad_hdr = hdr;
    bad_hdr.header_crc = hdr.header_crc ^ 0xA5A5A5A5U;
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    /* Mismatched compile-time RBIPC_CACHE_LINE geometry (e.g. 64 B vs 128 B
     * peer on a small ring whose data_offset still rounds to 4096 B) */
    bad_hdr = hdr;
    uint32_t foreign_cl = (RBIPC_CACHE_LINE == 64U) ? 128U : 64U;
    bad_hdr.header_crc =
        htole32(rbipc_header_calc_crc_for_geometry(&bad_hdr, foreign_cl));
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    /* Tampered geometry (detected by CRC32C and invariant checks) */
    bad_hdr = hdr;
    bad_hdr.capacity = 1000;
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    bad_hdr = hdr;
    bad_hdr.slot_size = 0;
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    bad_hdr = hdr;
    bad_hdr.data_size = 0;
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    bad_hdr = hdr;
    bad_hdr.data_offset = 0;
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    bad_hdr = hdr;
    bad_hdr.total_shm_size = bad_hdr.data_offset;
    assert(rbipc_header_is_valid(&bad_hdr) == false);

    atomic_init(&hdr.shutdown_flag, 0);
    assert(rbipc_ring_is_shutdown(&hdr) == false);
    atomic_store(&hdr.shutdown_flag, 1);
    assert(rbipc_ring_is_shutdown(&hdr) == true);

    /* Shutdown drain check */
    atomic_init(&hdr.write_ticket, 50);
    assert(rbipc_ring_is_drained_on_shutdown(&hdr, 49) == false);
    assert(rbipc_ring_is_drained_on_shutdown(&hdr, 50) == true);
    assert(rbipc_ring_is_drained_on_shutdown(&hdr, 51) == true);

    /* Sync predicates */
    rbipc_sync_state_t sync_state;
    rbipc_sync_state_init(&sync_state, UINT64_MAX);
    assert(rbipc_sync_has_deadline(&sync_state) == false);
    assert(rbipc_sync_is_expired(&sync_state, RBIPC_NSEC_PER_SEC) == false);

    rbipc_sync_state_init(&sync_state, 100);
    assert(rbipc_sync_has_deadline(&sync_state) == true);
    assert(rbipc_sync_is_expired(&sync_state, sync_state.deadline_ns - 1) ==
           false);
    assert(rbipc_sync_is_expired(&sync_state, sync_state.deadline_ns) == true);

    RBIPC_ATOMIC(uint32_t) waiters;
    atomic_init(&waiters, 0);
    assert(rbipc_sync_has_waiters(&waiters) == false);
    assert(rbipc_sync_should_wake(&waiters) == false);
    assert(rbipc_sync_should_wake(nullptr) == true); /* safe default */

    atomic_store(&waiters, 1);
    assert(rbipc_sync_has_waiters(&waiters) == true);
    assert(rbipc_sync_should_wake(&waiters) == true);
}

static void test_crc32c_and_endianness(void) {
    /* Test standard RFC 3720 Castagnoli CRC32C test vector */
    const char *vector = "123456789";
    uint32_t c = rbipc_crc32c(vector, 9);
    assert(c == 0xE3069283U);

    /* Empty string checksum */
    assert(rbipc_crc32c("", 0) == 0x00000000U);

    /* Software table fallback matches for various buffer sizes */
    uint8_t buffer[128];
    for (size_t i = 0; i < sizeof(buffer); i++) {
        buffer[i] = (uint8_t)(i * 37 + 13);
    }

    for (size_t len = 1; len <= sizeof(buffer); len++) {
        uint32_t hw_or_fast = rbipc_crc32c(buffer, len);
        uint32_t sw = ~rbipc_crc32c_sw(0xFFFFFFFFU, buffer, len);
        assert(hw_or_fast == sw);

        /* Incremental update equivalence across split chunks */
        size_t mid = len / 2;
        uint32_t acc = 0xFFFFFFFFU;
        acc = rbipc_crc32c_update(acc, buffer, mid);
        acc = rbipc_crc32c_update(acc, buffer + mid, len - mid);
        assert(~acc == hw_or_fast);
    }

    /* CPU capability predicate verification */
#if defined(__x86_64__) || defined(__i386__)
    assert(rbipc_cpu_has_crc32c() == (__builtin_cpu_supports("sse4.2") != 0));
#endif

    /* Endianness round-trip validation */
    uint64_t magic = RBIPC_MAGIC;
    assert(le64toh(htole64(magic)) == magic);
    assert(be64toh(htobe64(magic)) == magic);

    uint32_t ver = RBIPC_VERSION;
    assert(le32toh(htole32(ver)) == ver);
    assert(be32toh(htobe32(ver)) == ver);
}

int main(void) {
    printf("[test_unit_predicates] Running tests...\n");
    test_pointer_and_descriptor_predicates();
    test_arithmetic_and_geometry_predicates();
    test_sequence_and_slot_predicates();
    test_header_and_sync_predicates();
    test_crc32c_and_endianness();
    printf("[test_unit_predicates] All tests passed successfully.\n");
    return 0;
}
