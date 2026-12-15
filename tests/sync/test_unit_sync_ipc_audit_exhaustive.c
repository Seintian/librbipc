/**
 * @file test_unit_sync_ipc_audit_exhaustive.c
 * @brief Exhaustive unit test suite for error decoding, SCM_RIGHTS IPC,
 *        1-to-N multicast PubSub, audit/lease revocation, and sync policies.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_ipc.h"
#include "rbipc_pubsub.h"
#include "rbipc_test.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

void setUp(void) {}
void tearDown(void) {}

static void test_strerror_all_codes(void) {
    const int codes[] = {
        RBIPC_OK,
        RBIPC_ERR_INVAL,
        RBIPC_ERR_NOMEM,
        RBIPC_ERR_SYS,
        RBIPC_ERR_FULL,
        RBIPC_ERR_EMPTY,
        RBIPC_ERR_POISONED,
        RBIPC_ERR_SHUTDOWN,
        RBIPC_ERR_TIMEOUT,
        RBIPC_ERR_BUSY,
        RBIPC_ERR_OVERFLOW,
        RBIPC_ERR_EXISTS,
        RBIPC_ERR_NOTSUP,
        -999,
        42,
    };
    for (size_t i = 0; i < RBIPC_COUNTOF(codes); ++i) {
        const char *s = rbipc_strerror(codes[i]);
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_TRUE(strlen(s) > 0U);
    }
}

static void test_ipc_scm_rights_and_peer_auth_exhaustive(void) {
    int dummy_fd = -1;
    size_t got = 0;
    rbipc_peer_cred_t cred = RBIPC_ZERO_INIT;
    rbipc_ring_t *r = nullptr;
    rbipc_ring_t *recv_r = nullptr;

    /* Invalid socket / NULL / count bounds */
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_send_fd(-1, 0));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_send_fd(0, -1));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_recv_fd(-1, &dummy_fd));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_recv_fd(0, nullptr));
    int fds_buf[254];
    memset(fds_buf, 0, sizeof(fds_buf));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_send_fds(-1, fds_buf, 1));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_send_fds(0, nullptr, 1));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_send_fds(0, fds_buf, 0));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_send_fds(0, fds_buf, 254));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_recv_fds(-1, fds_buf, 1, &got));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_recv_fds(0, nullptr, 1, &got));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_recv_fds(0, fds_buf, 0, &got));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_recv_fds(0, fds_buf, 254, &got));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_get_peer_cred(-1, &cred));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_ipc_get_peer_cred(0, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_ipc_verify_peer(-1, getuid(), getgid()));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_send_fd(-1, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_recv_fd(-1, &recv_r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_recv_fd(0, nullptr));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_recv_fd_ex(-1, RBIPC_ROLE_CONSUMER, &recv_r));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_send_fd_auth(-1, nullptr, getuid(), getgid()));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_recv_fd_auth(-1, RBIPC_ROLE_CONSUMER, getuid(),
                                      getgid(), &recv_r));

    int sv[2];
    TEST_ASSERT_EQUAL_INT(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    /* Peer cred & verify_peer (match & mismatch) */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_ipc_get_peer_cred(sv[0], &cred));
    TEST_ASSERT_EQUAL_INT((int)getpid(), (int)cred.pid);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)getuid(), (uint32_t)cred.uid);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)getgid(), (uint32_t)cred.gid);

    TEST_ASSERT_RC(RBIPC_OK, rbipc_ipc_verify_peer(sv[0], getuid(), getgid()));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_ipc_verify_peer(sv[0], (uid_t)-1, (gid_t)-1));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_ipc_verify_peer(sv[0], getuid() + 1U, getgid()));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_ipc_verify_peer(sv[0], getuid(), getgid() + 1U));

    /* Send/recv ring + eventfd with auth & mismatch rejection */
    TEST_ASSERT_RC(RBIPC_OK, rbipc_create_anon(16, 64, &r));
    int efd = -1;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_enable_eventfd(r, &efd));

    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_send_fd_auth(sv[0], r, getuid() + 1U, getgid()));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_send_fd_auth(sv[0], r, getuid(), getgid()));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_recv_fd_auth(sv[1], RBIPC_ROLE_CONSUMER,
                                                getuid(), getgid(), &recv_r));
    TEST_ASSERT_NOT_NULL(recv_r);

    /* Verify transferred ring works end-to-end */
    const char msg[] = "ipc_auth_ok";
    char out[32] = RBIPC_ZERO_INIT;
    uint32_t out_len = 0;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_read_nonblock(recv_r, out, sizeof(out), &out_len));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(msg), out_len);
    TEST_ASSERT_EQUAL_MEMORY(msg, out, sizeof(msg));

    /* Closed peer -> recv returns error */
    close(sv[0]);
    TEST_ASSERT_TRUE(rbipc_ipc_recv_fd(sv[1], &dummy_fd) != RBIPC_OK);
    close(sv[1]);

    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(recv_r));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
}

static void test_pubsub_exhaustive_all_modes(void) {
    /* NULL argument guards */
    const char msg[] = "pubsub_msg";
    void *pbuf = nullptr;
    uint64_t pticket = 0;
    rbipc_sub_t *sub = nullptr;
    const void *sbuf = nullptr;
    uint32_t slen = 0;
    uint64_t sseq = 0;
    char copy_buf[64] = RBIPC_ZERO_INIT;
    const void *b_bufs[4];
    uint32_t b_lens[4];
    uint64_t b_seqs[4];
    uint32_t polled = 0;

    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish(nullptr, msg, sizeof(msg)));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_publish_reserve(nullptr, 8, &pbuf, &pticket));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish_commit(nullptr, 0, 8));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_publish_abort(nullptr, 0));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_publish_batch(nullptr, 1, b_bufs, b_lens));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_sub_create(nullptr, &sub));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_sub_create_ex(nullptr, true, &sub));
    rbipc_sub_destroy(nullptr);
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_sub_poll(nullptr, &sbuf, &slen, &sseq));
    TEST_ASSERT_RC(
        RBIPC_ERR_INVAL,
        rbipc_sub_poll_batch(nullptr, 4, b_bufs, b_lens, b_seqs, &polled));
    TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                   rbipc_sub_read(nullptr, 0, &sbuf, &slen, &sseq));
    TEST_ASSERT_RC(
        RBIPC_ERR_INVAL,
        rbipc_sub_read_copy(nullptr, copy_buf, sizeof(copy_buf), &slen, &sseq));
    TEST_ASSERT_EQUAL_UINT64(0ULL, rbipc_sub_get_lag(nullptr));
    TEST_ASSERT_FALSE(rbipc_sub_validate(nullptr, 0));

    const uint32_t modes[] = {
        0U,
        RBIPC_FLAG_PACKED,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_SOA,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA,
    };

    for (size_t m = 0; m < RBIPC_COUNTOF(modes); ++m) {
        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_create_ex(nullptr, 8, 64, RBIPC_SHM_ANON | modes[m], 0, &r));
        char oversize[256] = RBIPC_ZERO_INIT;
        TEST_ASSERT_RC(RBIPC_ERR_INVAL,
                       rbipc_publish(r, oversize, rbipc_get_slot_size(r) + 1U));
        TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_sub_create(r, nullptr));

        TEST_ASSERT_RC(RBIPC_OK, rbipc_sub_create_ex(r, true, &sub));
        TEST_ASSERT_RC(RBIPC_ERR_EMPTY,
                       rbipc_sub_poll(sub, &sbuf, &slen, &sseq));
        TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT,
                       rbipc_sub_read(sub, 50000ULL, &sbuf, &slen, &sseq));

        /* Publish + poll + validate + read_copy overflow */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish(r, msg, sizeof(msg)));
        TEST_ASSERT_EQUAL_UINT64(1ULL, rbipc_sub_get_lag(sub));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_sub_poll(sub, &sbuf, &slen, &sseq));
        TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(msg), slen);
        TEST_ASSERT_TRUE(rbipc_sub_validate(sub, sseq));

        /* read_copy too small -> RBIPC_ERR_OVERFLOW */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish(r, msg, sizeof(msg)));
        char tiny[4] = RBIPC_ZERO_INIT;
        TEST_ASSERT_RC(
            RBIPC_ERR_OVERFLOW,
            rbipc_sub_read_copy(sub, tiny, sizeof(tiny), &slen, &sseq));

        /* publish_batch + sub_poll_batch */
        const void *p_bufs[3] = {"aa", "bbb", "cccc"};
        uint32_t p_lens[3] = {2U, 3U, 4U};
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_batch(r, 3, p_bufs, p_lens));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_sub_poll_batch(sub, 4, b_bufs, b_lens,
                                                      b_seqs, &polled));
        TEST_ASSERT_EQUAL_UINT32(3U, polled);
        TEST_ASSERT_EQUAL_UINT32(2U, b_lens[0]);
        TEST_ASSERT_EQUAL_UINT32(4U, b_lens[2]);

        /* publish_abort -> subscriber sees RBIPC_ERR_POISONED */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_reserve(r, 8, &pbuf, &pticket));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_publish_abort(r, pticket));
        TEST_ASSERT_RC(RBIPC_ERR_POISONED,
                       rbipc_sub_poll(sub, &sbuf, &slen, &sseq));

        /* Overrun subscriber (lag > capacity) -> RBIPC_ERR_OVERFLOW */
        for (uint32_t k = 0; k < 20U; ++k) {
            TEST_ASSERT_RC(RBIPC_OK, rbipc_publish(r, msg, sizeof(msg)));
        }
        TEST_ASSERT_TRUE(rbipc_sub_get_lag(sub) >= 20ULL);
        TEST_ASSERT_RC(RBIPC_ERR_OVERFLOW,
                       rbipc_sub_poll(sub, &sbuf, &slen, &sseq));

        /* Shutdown wakes sub_read with RBIPC_ERR_SHUTDOWN */
        /* Drain remaining first */
        while (rbipc_sub_poll(sub, &sbuf, &slen, &sseq) == RBIPC_OK) {
        }
        TEST_ASSERT_RC(RBIPC_OK, rbipc_shutdown(r));
        TEST_ASSERT_RC(RBIPC_ERR_SHUTDOWN,
                       rbipc_sub_read(sub, 50000ULL, &sbuf, &slen, &sseq));

        rbipc_sub_destroy(sub);
        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }
}

static void test_audit_lease_revocation_exhaustive(void) {
    TEST_ASSERT_RC(RBIPC_ERR_INVAL, rbipc_revoke_expired_leases(nullptr));

    /* Trusted ring: no-op (0 revoked) */
    rbipc_ring_t *tr = nullptr;
    TEST_ASSERT_RC(
        RBIPC_OK, rbipc_create_ex(nullptr, 8, 64,
                                  RBIPC_SHM_ANON | RBIPC_FLAG_TRUSTED, 0, &tr));
    TEST_ASSERT_EQUAL_INT(0, rbipc_revoke_expired_leases(tr));
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(tr));

    /* Zero-Trust AoS, Packed, and SoA lease expiration */
    const uint32_t zmodes[] = {0U, RBIPC_FLAG_PACKED, RBIPC_FLAG_SOA};
    for (size_t m = 0; m < RBIPC_COUNTOF(zmodes); ++m) {
        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(
            RBIPC_OK,
            rbipc_create_ex(nullptr, 8, 64, RBIPC_SHM_ANON | zmodes[m], 0, &r));
        /* lease_timeout == 0 -> 0 revoked */
        TEST_ASSERT_EQUAL_INT(0, rbipc_revoke_expired_leases(r));

        /* Set 1 ms lease timeout, acquire slot, wait 5 ms, revoke */
        TEST_ASSERT_RC(RBIPC_OK, rbipc_set_lease_timeout(r, 1000000ULL));
        const char msg[] = "lease_exp";
        TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
        const void *rbuf = nullptr;
        uint32_t rlen = 0;
        uint64_t rticket = 0;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_read_acquire_nonblock(r, &rbuf, &rlen, &rticket));
        rbipc_test_sleep_us(5000U);

        TEST_ASSERT_EQUAL_INT(1, rbipc_revoke_expired_leases(r));

        /* Late release by expired holder must fail with RBIPC_ERR_TIMEOUT */
        TEST_ASSERT_RC(RBIPC_ERR_TIMEOUT, rbipc_read_release(r, rticket));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
    }
}

int main(void) {
    RBIPC_TEST_BEGIN("test_unit_sync_ipc_audit_exhaustive");
    RUN_TEST(test_strerror_all_codes);
    RUN_TEST(test_ipc_scm_rights_and_peer_auth_exhaustive);
    RUN_TEST(test_pubsub_exhaustive_all_modes);
    RUN_TEST(test_audit_lease_revocation_exhaustive);
    RBIPC_TEST_END();
}
