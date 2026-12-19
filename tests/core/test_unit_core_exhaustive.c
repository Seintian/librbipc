/**
 * @file test_unit_core_exhaustive.c
 * @brief Exhaustive unit test suite for core ring lifecycle, validation,
 *        slot state transitions, wait-free helping, and telemetry APIs.
 *
 * @details Exercises every public and internal core function, every error
 *          return code, boundary capacity/slot-size inputs, flag combinations,
 *          corrupted attach headers, help-slot saturation and dead-peer
 *          reclamation, and ABA-guarded slot recovery.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_abi.h"
#include "rbipc_internal.h"
#include "rbipc_slot.h"
#include "rbipc_test.h"
#include "rbipc_waitfree.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void setUp(void) {}
void tearDown(void) {}

static void test_create_invalid_args_and_flags(void) {
    rbipc_ring_t *r = nullptr;
    char name[64];
    rbipc_test_unique_name(name, sizeof(name), "inv");

    /* NULL out_ring */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_create(name, 16, 64, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_create_anon(16, 64, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_ex(name, 16, 64, RBIPC_SHM_NAMED,
                                   RBIPC_DEFAULT_SHM_MODE, nullptr));

    /* Invalid capacity 0 -> INVAL; non-power-of-two (3) rounds up to 4 */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_create_anon(0, 64, &r));
    TEST_ASSERT_NULL(r);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(3, 64, &r));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQUAL_UINT32(4U, r->cached_capacity);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    r = nullptr;

    /* Invalid slot sizes (0, overflow) */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_create_anon(16, 0, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_anon(1U << 30U, UINT32_MAX, &r));

    /* Invalid SHM names with RBIPC_SHM_NAMED */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_ex(nullptr, 16, 64, RBIPC_SHM_NAMED,
                                   RBIPC_DEFAULT_SHM_MODE, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_ex("", 16, 64, RBIPC_SHM_NAMED,
                                   RBIPC_DEFAULT_SHM_MODE, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_ex("noslash", 16, 64, RBIPC_SHM_NAMED,
                                   RBIPC_DEFAULT_SHM_MODE, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_ex("/.", 16, 64, RBIPC_SHM_NAMED,
                                   RBIPC_DEFAULT_SHM_MODE, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_ex("/..", 16, 64, RBIPC_SHM_NAMED,
                                   RBIPC_DEFAULT_SHM_MODE, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_ex("/bad/sub", 16, 64, RBIPC_SHM_NAMED,
                                   RBIPC_DEFAULT_SHM_MODE, &r));

    /* Unknown and conflicting flags */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_ex(nullptr, 16, 64, 1U << 30U, 0, &r));
    TEST_ASSERT_RC(
        RBIPC_ERR_INVAL,
        rbipc_create_ex(name, 16, 64, RBIPC_SHM_ANON | RBIPC_SHM_NAMED, 0, &r));
}

static void test_create_exists_and_overwrite(void) {
    char name[64];
    rbipc_test_unique_name(name, sizeof(name), "exist");
    int drc = rbipc_destroy(name);
    (void)drc;

    rbipc_ring_t *r1 = nullptr;
    rbipc_ring_t *r2 = nullptr;

    TEST_ASSERT_RC(RBIPC_OK, rbipc_create(name, 16, 64, &r1));
    TEST_ASSERT_NOT_NULL(r1);

    /* Creating again without OVERWRITE must fail with RBIPC_ERR_EXISTS */
    TEST_ASSERT_RC(RBIPC_ERR_EXISTS,
                   rbipc_create_ex(name, 16, 64, RBIPC_SHM_NAMED,
                                   RBIPC_DEFAULT_SHM_MODE, &r2));
    TEST_ASSERT_NULL(r2);

    /* Creating with RBIPC_CREATE_OVERWRITE must succeed */
    TEST_ASSERT_RC(
        RBIPC_OK,
        rbipc_create_ex(name, 32, 64, RBIPC_SHM_NAMED | RBIPC_CREATE_OVERWRITE,
                        RBIPC_DEFAULT_SHM_MODE, &r2));
    TEST_ASSERT_NOT_NULL(r2);

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r1));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r2));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_destroy(name));
}

static void test_attach_and_fd_validation(void) {
    rbipc_ring_t *r = nullptr;

    /* NULL / invalid arguments */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach(nullptr, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach("/valid_name", nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach("noslash", &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_attach_ex("/valid_name", 0xFF00U, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach_ex("/valid_name", 0U, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach_fd(-1, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach_fd(0, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach_fd_ex(-1, 0, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach_fd_ex(0, 0xFF00U, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach_fd_ex(0, 0U, &r));

    /* Nonexistent named SHM */
    char missing[64];
    rbipc_test_unique_name(missing, sizeof(missing), "missing");
    int drc = rbipc_destroy(missing);
    (void)drc;
    TEST_ASSERT_RC(RBIPC_ERR_SYS, rbipc_attach(missing, &r));
    TEST_ASSERT_NULL(r);

    /* Truncated memfd (< header size) */
    int bad_fd = memfd_create("rbipc_trunc", MFD_CLOEXEC);
    TEST_ASSERT_TRUE(bad_fd >= 0);
    TEST_ASSERT_EQUAL_INT(0, ftruncate(bad_fd, 64));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach_fd(bad_fd, &r));
    TEST_ASSERT_NULL(r);

    /* Zeroed header memfd (invalid magic / CRC) */
    TEST_ASSERT_EQUAL_INT(0, ftruncate(bad_fd, 8192));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_attach_fd(bad_fd, &r));
    TEST_ASSERT_NULL(r);
    close(bad_fd);

    /* Valid anon create + attach_fd_ex with producer/consumer/monitor roles */
    rbipc_ring_t *orig = nullptr;
    rbipc_ring_t *prod = nullptr;
    rbipc_ring_t *cons = nullptr;
    rbipc_ring_t *mon = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(16, 64, &orig));
    int fd = rbipc_get_fd(orig);
    TEST_ASSERT_TRUE(fd >= 0);

    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_attach_fd_ex(fd, RBIPC_ROLE_PRODUCER, &prod));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_attach_fd_ex(fd, RBIPC_ROLE_CONSUMER, &cons));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_attach_fd_ex(fd, RBIPC_ROLE_MONITOR, &mon));

    rbipc_stats_t st = RBIPC_ZERO_INIT;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_get_stats(orig, &st));
    TEST_ASSERT_TRUE(st.active_producers >= 1U);
    TEST_ASSERT_TRUE(st.active_consumers >= 1U);

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(mon));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(cons));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(prod));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(orig));
}

static void test_getters_setters_and_null_guards(void) {
    /* Null handle queries & mutators */
    TEST_ASSERT_EQUAL_INT(-1, rbipc_get_fd(nullptr));
    TEST_ASSERT_EQUAL_UINT32(0U, rbipc_get_slot_size(nullptr));
    TEST_ASSERT_EQUAL_UINT32(RBIPC_WAIT_ADAPTIVE,
                             rbipc_get_wait_policy(nullptr));
    TEST_ASSERT_EQUAL_UINT64(0ULL, rbipc_get_lease_timeout(nullptr));
    TEST_ASSERT_FALSE(rbipc_ring_is_trusted(nullptr));
    TEST_ASSERT_FALSE(rbipc_ring_is_packed(nullptr));
    TEST_ASSERT_FALSE(rbipc_ring_is_soa(nullptr));
    TEST_ASSERT_FALSE(rbipc_ring_is_wait_free(nullptr));
    TEST_ASSERT_FALSE(rbipc_ring_is_hugetlb(nullptr));
    TEST_ASSERT_FALSE(rbipc_ring_is_isolated(nullptr));
    TEST_ASSERT_FALSE(rbipc_ring_is_cxl(nullptr));

    rbipc_stats_t st = RBIPC_ZERO_INIT;
    rbipc_slot_stats_t sst = RBIPC_ZERO_INIT;
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_get_stats(nullptr, &st));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_get_slot_stats(nullptr, &sst));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_set_wait_policy(nullptr, RBIPC_WAIT_ZERO_SPIN));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_set_lease_timeout(nullptr, 1000ULL));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_detach(nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_shutdown(nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_signal_shutdown(nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_destroy(nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_destroy("bad_name"));

    /* Live ring getters/setters & invalid policies */
    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(nullptr, 16, 64,
                                   RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED |
                                       RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA |
                                       RBIPC_FLAG_WAIT_FREE,
                                   0, &r));
    TEST_ASSERT_TRUE(rbipc_ring_is_trusted(r));
    TEST_ASSERT_TRUE(rbipc_ring_is_packed(r));
    TEST_ASSERT_TRUE(rbipc_ring_is_soa(r));
    TEST_ASSERT_TRUE(rbipc_ring_is_wait_free(r));
    TEST_ASSERT_FALSE(rbipc_ring_is_cxl(r));
    const uint32_t expected_slot_sz =
        (64U < (uint32_t)RBIPC_CACHE_LINE) ? (uint32_t)RBIPC_CACHE_LINE : 64U;
    TEST_ASSERT_EQUAL_UINT32(expected_slot_sz, rbipc_get_slot_size(r));

    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_get_stats(r, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_get_slot_stats(r, nullptr));

    /* Invalid wait policies (out-of-range bits) */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_set_wait_policy(r, 0xFFFFU));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_set_wait_policy(r, 4U));

    /* Valid wait policies */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_wait_policy(r, RBIPC_WAIT_ZERO_SPIN));
    TEST_ASSERT_EQUAL_UINT32(RBIPC_WAIT_ZERO_SPIN, rbipc_get_wait_policy(r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_wait_policy(r, RBIPC_WAIT_HW_MONITOR));
    TEST_ASSERT_EQUAL_UINT32(RBIPC_WAIT_HW_MONITOR, rbipc_get_wait_policy(r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_wait_policy(r, RBIPC_WAIT_ADAPTIVE));
    TEST_ASSERT_EQUAL_UINT32(RBIPC_WAIT_ADAPTIVE, rbipc_get_wait_policy(r));

    /* Lease timeout round-trip */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(r, 25000000ULL));
    TEST_ASSERT_EQUAL_UINT64(25000000ULL, rbipc_get_lease_timeout(r));

    /* Slot stats across occupied + aborted slots in TRUSTED|PACKED|SOA */
    const char msg[] = "stats";
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
    void *wbuf = nullptr;
    uint64_t wt = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_reserve_write_nonblock(r, 8, &wbuf, &wt));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_abort_write(r, wt));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_get_slot_stats(r, &sst));
    TEST_ASSERT_EQUAL_UINT32(16U, sst.capacity);
    TEST_ASSERT_EQUAL_UINT32(16U, sst.empty_count + sst.reserving_count +
                                      sst.reserved_count + sst.committed_count +
                                      sst.poisoned_count);
    TEST_ASSERT_TRUE(sst.committed_count >= 1U);

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_slot_stats_all_modes(void) {
    const uint32_t modes[] = {
        0U,
        RBIPC_FLAG_TRUSTED,
        RBIPC_FLAG_PACKED,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA,
    };

    for (size_t i = 0; i < RBIPC_COUNTOF(modes); ++i) {
        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_create_ex(nullptr, 16, 64, RBIPC_SHM_ANON | modes[i], 0, &r));
        const char msg[] = "hello";
        TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));

        void *wbuf = nullptr;
        uint64_t wt = 0;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_reserve_write_nonblock(r, 8, &wbuf, &wt));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_abort_write(r, wt));

        rbipc_slot_stats_t sst = RBIPC_ZERO_INIT;
        TEST_ASSERT_RC(RBIPC_OK, rbipc_get_slot_stats(r, &sst));
        TEST_ASSERT_EQUAL_UINT32(16U, sst.capacity);
        TEST_ASSERT_EQUAL_UINT32(
            16U, sst.empty_count + sst.reserving_count + sst.reserved_count +
                     sst.committed_count + sst.poisoned_count);
        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }
}

static void test_waitfree_table_saturation_reclaim_and_unknown_op(void) {
    /* Null/zero init_table & register/unregister guards */
    rbipc_waitfree_init_table(nullptr, 0);
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_waitfree_register_peer(nullptr));
    rbipc_waitfree_unregister_peer(nullptr);

    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_ex(
                                 nullptr, 16, 128,
                                 RBIPC_SHM_ANON | RBIPC_FLAG_WAIT_FREE, 0, &r));
    TEST_ASSERT_TRUE(r->help_slot_index < RBIPC_HELP_MAX_PEERS);

    /* Inject an unknown help->op and verify cooperative_help cleans it up */
    uint32_t target_idx = (r->help_slot_index == 0U) ? 1U : 0U;
    rbipc_help_slot_t *hs = &r->help_slots[target_idx];
    atomic_store_explicit(&hs->op, 99U, memory_order_relaxed);
    atomic_store_explicit(&hs->state, RBIPC_HELP_POSTED, memory_order_release);
    atomic_fetch_add_explicit(&r->hdr->active_help_requests, 1U,
                              memory_order_acq_rel);

    rbipc_waitfree_cooperative_help(r);
    TEST_ASSERT_EQUAL_UINT32(
        RBIPC_HELP_IDLE,
        atomic_load_explicit(&hs->state, memory_order_acquire));

    /* Fill all remaining help slots with live PID (self) -> 65th attach must
     * fail with RBIPC_ERR_FULL */
    uint32_t my_pid = (uint32_t)getpid();
    for (uint32_t i = 0; i < RBIPC_HELP_MAX_PEERS; ++i) {
        if (i != r->help_slot_index) {
            atomic_store_explicit(&r->help_slots[i].owner_pid, my_pid,
                                  memory_order_release);
        }
    }
    rbipc_ring_t *extra = nullptr;
    TEST_ASSERT_RC(RBIPC_ERR_FULL, rbipc_attach_fd(rbipc_get_fd(r), &extra));
    TEST_ASSERT_NULL(extra);

    /* Mark one slot with a dead PID -> attach must reclaim it! */
    uint32_t reclaim_idx = (r->help_slot_index == 0U) ? 1U : 0U;
    atomic_store_explicit(&r->help_slots[reclaim_idx].owner_pid, 9999999U,
                          memory_order_release);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_attach_fd(rbipc_get_fd(r), &extra));
    TEST_ASSERT_NOT_NULL(extra);
    TEST_ASSERT_EQUAL_UINT32(reclaim_idx, extra->help_slot_index);

    /* Clear synthetic owner_pid entries before detach */
    for (uint32_t i = 0; i < RBIPC_HELP_MAX_PEERS; ++i) {
        if (i != r->help_slot_index && i != extra->help_slot_index) {
            atomic_store_explicit(&r->help_slots[i].owner_pid, 0U,
                                  memory_order_release);
        }
    }

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(extra));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_slot_aba_guards_and_recovery(void) {
    /* Null/zero init_table guard */
    rbipc_slot_init_table_ex(nullptr, 0, false);

    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(nullptr, 16, 64,
                                   RBIPC_SHM_ANON | RBIPC_FLAG_SOA, 0, &r));

    /* Write and commit slot 0 */
    const char msg[] = "aba_test";
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));

    /* Attempt to poison slot 0 after commit -> must reject (ABA guard) */
    rbipc_slot_t *s0 = &r->slots[0];
    TEST_ASSERT_FALSE(rbipc_slot_poison(s0, 0ULL));

    /* Acquire slot 0 as consumer (live self PID) -> dead-consumer recovery must
     * reject because PID is alive; expired-lease recovery with future timeout
     * must reject; expired-lease recovery with elapsed timeout succeeds! */
    const void *rbuf = nullptr;
    uint32_t rlen = 0;
    uint64_t rticket = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(r, 100000000ULL));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_acquire_nonblock(r, &rbuf, &rlen, &rticket));
    TEST_ASSERT_FALSE(rbipc_slot_recover_dead_consumer_ex(s0, 16ULL, false));

    /* Stale/future timestamp -> not expired yet */
    TEST_ASSERT_FALSE(rbipc_slot_recover_expired_lease_ex(
        s0, &s0->sequence, 16ULL, 100000000ULL, 1ULL, false));

    /* Legitimate lease recovery with now_ns far past acquire_timestamp_ns */
    TEST_ASSERT_TRUE(rbipc_slot_recover_expired_lease_ex(
        s0, &s0->sequence, 16ULL, 1ULL, UINT64_MAX - 10ULL, false));
    TEST_ASSERT_EQUAL_UINT64(
        16ULL, atomic_load_explicit(&s0->sequence, memory_order_acquire));

    /* Consumer release after lease revocation must return RBIPC_ERR_TIMEOUT */
    TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT, rbipc_read_release(r, rticket));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

int main(void) {
    RBIPC_TEST_BEGIN("test_unit_core_exhaustive");
    RUN_TEST(test_create_invalid_args_and_flags);
    RUN_TEST(test_create_exists_and_overwrite);
    RUN_TEST(test_attach_and_fd_validation);
    RUN_TEST(test_getters_setters_and_null_guards);
    RUN_TEST(test_slot_stats_all_modes);
    RUN_TEST(test_waitfree_table_saturation_reclaim_and_unknown_op);
    RUN_TEST(test_slot_aba_guards_and_recovery);
    RBIPC_TEST_END();
}
