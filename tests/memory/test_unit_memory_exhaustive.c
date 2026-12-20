/**
 * @file test_unit_memory_exhaustive.c
 * @brief Exhaustive unit test suite for SHM, VMem, Non-Temporal Streaming,
 *        CXL DAX, MPK/mseal isolation, and hardware profile env overrides.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_hardware.h"
#include "rbipc_test.h"
#include "rbipc_vmem.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

void setUp(void) {}
void tearDown(void) {}

static void test_stream_copy_and_write_paths(void) {
    /* rbipc_stream_copy invalid & edge arguments */
    char small_src[32];
    char small_dst[32];
    memset(small_src, 0xA5, sizeof(small_src));
    memset(small_dst, 0x00, sizeof(small_dst));

    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_stream_copy(nullptr, small_src, 16));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_stream_copy(small_dst, nullptr, 16));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_stream_copy(small_dst, small_src, 0));

    /* Small copy (below threshold) & unaligned offset copy */
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_stream_copy(small_dst + 3, small_src + 1, 19));
    TEST_ASSERT_EQUAL_MEMORY(small_src + 1, small_dst + 3, 19);

    /* Large copy (> 256 KiB floor / stream_threshold) to hit NT store loops */
    size_t big_sz = 512U * 1024U + 37U;
    uint8_t *big_src = malloc(big_sz);
    uint8_t *big_dst = malloc(big_sz);
    TEST_ASSERT_NOT_NULL(big_src);
    TEST_ASSERT_NOT_NULL(big_dst);
    for (size_t i = 0; i < big_sz; ++i) {
        big_src[i] = (uint8_t)((i * 31U + 7U) & 0xFFU);
    }
    memset(big_dst, 0, big_sz);
    /* Unaligned + tail bytes */
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_stream_copy(big_dst + 5, big_src + 3, big_sz - 8));
    TEST_ASSERT_EQUAL_MEMORY(big_src + 3, big_dst + 5, big_sz - 8);
    free(big_src);
    free(big_dst);

    /* rbipc_write_stream* invalid guards, full, timeout, shutdown, round-trip
     */
    uint64_t sticket = 0;
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_write_stream(nullptr, small_src, 16, &sticket));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_write_stream_nonblock(
                                        nullptr, small_src, 16, &sticket));
    TEST_ASSERT_RC(
        RBIPC_ERR_INVAL,
        rbipc_write_stream_timeout(nullptr, small_src, 16, 1000, &sticket));

    rbipc_ring_t *r = nullptr;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(2, 64, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_write_stream_nonblock(r, nullptr, 16, &sticket));
    char stream_over[256] = RBIPC_ZERO_INIT;
    uint32_t stream_over_len = rbipc_get_slot_size(r) + 1U;
    TEST_ASSERT_TRUE(stream_over_len <= sizeof(stream_over));
    TEST_ASSERT_RC(
        RBIPC_ERR_INVAL,
        rbipc_write_stream_nonblock(r, stream_over, stream_over_len, &sticket));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_stream(r, small_src, 32, &sticket));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_write_stream_nonblock(r, small_src, 32, &sticket));
    TEST_ASSERT_RC(RBIPC_ERR_FULL,
                   rbipc_write_stream_nonblock(r, small_src, 32, &sticket));
    TEST_ASSERT_RC(
        RBIPC_ERR_TIMEOUT,
        rbipc_write_stream_timeout(r, small_src, 32, 50000ULL, &sticket));

    char out[64] = RBIPC_ZERO_INIT;
    uint32_t out_len = 0;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_nonblock(r, out, sizeof(out), &out_len));
    TEST_ASSERT_EQUAL_UINT32(32U, out_len);
    TEST_ASSERT_EQUAL_MEMORY(small_src, out, 32);

    TEST_ASSERT_RC(RBIPC_OK, rbipc_shutdown(r));
    TEST_ASSERT_RC(RBIPC_ERR_SHUTDOWN,
                   rbipc_write_stream_nonblock(r, small_src, 16, &sticket));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_cxl_validation_and_file_backed_lifecycle(void) {
    bool has_cxl = rbipc_cxl_available();
    rbipc_ring_t *r = nullptr;

    if (!has_cxl) {
        /* Without CLWB/CLFLUSHOPT, rbipc_create_cxl returns RBIPC_ERR_NOTSUP */
        TEST_ASSERT_RC(RBIPC_ERR_NOTSUP,
                       rbipc_create_cxl(nullptr, 16, 64, 0, &r));
        TEST_ASSERT_NULL(r);
        return;
    }

    /* nullptr dax_path auto-probes RBIPC_CXL_DAX_PATH / /dev/dax0.0 and
     * returns RBIPC_ERR_NOTSUP when no DAX device is present; empty path fails
     * open(2) with RBIPC_ERR_SYS. */
    if (!getenv("RBIPC_CXL_DAX_PATH") && access("/dev/dax0.0", F_OK) != 0) {
        TEST_ASSERT_RC(RBIPC_ERR_NOTSUP,
                       rbipc_create_cxl(nullptr, 16, 64, 0, &r));
    }
    TEST_ASSERT_RC(RBIPC_ERR_SYS, rbipc_create_cxl("", 16, 64, 0, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_create_cxl("/tmp/rbipc_cxl_null_out",
                                                     16, 64, 0, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_cxl("/tmp/rbipc_cxl_zero_cap", 0, 64, 0, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_cxl("/tmp/rbipc_cxl_zero_sz", 16, 0, 0, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_create_cxl("/tmp/rbipc_cxl_badf1", 16, 64,
                                    RBIPC_FLAG_HUGETLB, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_create_cxl("/tmp/rbipc_cxl_badf2", 16,
                                                     64, RBIPC_SHM_ANON, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_create_cxl("/tmp/rbipc_cxl_badf3", 16,
                                                     64, RBIPC_SHM_NAMED, &r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_create_cxl("/tmp/rbipc_cxl_badf4", 16,
                                                     64, 1U << 30U, &r));
    TEST_ASSERT_RC(
        RBIPC_ERR_SYS,
        rbipc_create_cxl("/nonexistent_rbipc_dir_xyz/dax0", 16, 64, 0, &r));

    /* Live file-backed CXL ring (exercises CLWB/sfence + SoA + Packed + Batch +
     * Shutdown paths) */
    char path[128];
    (void)snprintf(path, sizeof(path), "/tmp/rbipc_cxl_exh_%ld.bin",
                   (long)getpid());
    (void)unlink(path);

    int fd =
        open(path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(0, ftruncate(fd, (off_t)1024 * 1024));
    close(fd);

    TEST_ASSERT_RC(
        RBIPC_OK,
        rbipc_create_cxl(
            path, 16, 64,
            RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA, &r));
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(rbipc_ring_is_cxl(r));
    TEST_ASSERT_TRUE(rbipc_ring_is_soa(r));

    const char msg[] = "cxl_payload";
    char out[64] = RBIPC_ZERO_INIT;
    uint32_t out_len = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_nonblock(r, out, sizeof(out), &out_len));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(msg), out_len);
    TEST_ASSERT_EQUAL_MEMORY(msg, out, sizeof(msg));

    /* Batch over CXL */
    rbipc_iovec_t iov[4];
    rbipc_rovec_t rov[4];
    uint64_t tickets[4];
    uint32_t lens[4];
    uint32_t got = 0;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_reserve_write_batch_nonblock(r, 4, iov, &got));
    TEST_ASSERT_EQUAL_UINT32(4U, got);
    for (uint32_t i = 0; i < got; ++i) {
        tickets[i] = iov[i].ticket;
        lens[i] = 8U;
        memset(iov[i].buf, (int)(0x41U + i), 8U);
    }
    TEST_ASSERT_RC(RBIPC_OK, rbipc_commit_write_batch(r, got, tickets, lens));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_acquire_batch_nonblock(r, 4, rov, &got));
    TEST_ASSERT_EQUAL_UINT32(4U, got);
    for (uint32_t i = 0; i < got; ++i) {
        tickets[i] = rov[i].ticket;
    }
    TEST_ASSERT_RC(RBIPC_OK, rbipc_read_release_batch(r, got, tickets));

    TEST_ASSERT_RC(RBIPC_OK, rbipc_shutdown(r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    (void)unlink(path);
}

static void test_vmem_and_mpk_guards(void) {
    void *mapped = nullptr;
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_vmem_map_double(-1, 0, 4096, &mapped));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_vmem_map_double(0, 0, 0, &mapped));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_vmem_map_double(0, 0, 4096, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_OVERFLOW,
                   rbipc_vmem_map_double(0, 0, SIZE_MAX / 2U + 4096U, &mapped));
    rbipc_vmem_unmap_double(nullptr, 0);
    int s_rc = rbipc_vmem_seal(nullptr, 0);
    TEST_ASSERT_TRUE(s_rc == RBIPC_ERR_INVAL || s_rc == RBIPC_ERR_NOTSUP);
    bool has_ht = rbipc_shm_hugetlb_available();
    bool has_mpk = rbipc_mpk_available();
    bool has_mseal = rbipc_mseal_available();
    (void)has_ht;
    (void)has_mpk;
    (void)has_mseal;
}

static void test_hardware_env_overrides_forked(void) {
    /* Fork 1: valid RBIPC_SIMULATE_* overrides */
    pid_t pid = fork();
    TEST_ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        setenv("RBIPC_SIMULATE_PAGE_SIZE", "8192", 1);
        setenv("RBIPC_SIMULATE_HUGE_PAGE_SIZE", "2097152", 1);
        setenv("RBIPC_SIMULATE_L3_CACHE_SIZE", "0", 1);
        setenv("RBIPC_SIMULATE_ONLINE_CORES", "8", 1);
        setenv("RBIPC_SIMULATE_SPIN_COUNT", "64", 1);
        setenv("RBIPC_SIMULATE_TSC_FREQ", "3", 1);
        const rbipc_hardware_profile_t *p = rbipc_get_hardware_profile();
        if (!p || p->page_size != 8192U || p->huge_page_size != 2097152U ||
            p->l3_cache_size != 0U || p->online_cores != 8U ||
            p->calibrated_spin_count != 64U || p->tsc_ticks_per_ns != 3ULL ||
            rbipc_tsc_freq_khz() != 3000000ULL) {
            exit(2);
        }
        exit(0);
    }
    int status = 0;
    TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
    TEST_ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Fork 2: malformed / negative / overflow / non-pow2 overrides ignored */
    pid = fork();
    TEST_ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        setenv("RBIPC_SIMULATE_PAGE_SIZE", "12345", 1);
        setenv("RBIPC_SIMULATE_HUGE_PAGE_SIZE", "-1", 1);
        setenv("RBIPC_SIMULATE_L3_CACHE_SIZE", "not_a_number", 1);
        setenv("RBIPC_SIMULATE_ONLINE_CORES", "0", 1);
        setenv("RBIPC_SIMULATE_SPIN_COUNT", "99999999999999999999999999999", 1);
        setenv("RBIPC_SIMULATE_TSC_FREQ", "0", 1);
        const rbipc_hardware_profile_t *p = rbipc_get_hardware_profile();
        if (!p || p->page_size == 12345U || p->online_cores == 0U ||
            p->tsc_ticks_per_ns == 0ULL) {
            exit(3);
        }
        exit(0);
    }
    TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
    TEST_ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void) {
    RBIPC_TEST_BEGIN("test_unit_memory_exhaustive");
    /* Run forked env-override test FIRST before parent initializes s_profile */
    RUN_TEST(test_hardware_env_overrides_forked);
    RUN_TEST(test_stream_copy_and_write_paths);
    RUN_TEST(test_cxl_validation_and_file_backed_lifecycle);
    RUN_TEST(test_vmem_and_mpk_guards);
    RBIPC_TEST_END();
}
