/**
 * @file test_e2e_comprehensive_matrix.c
 * @brief Cross-subsystem integration and E2E failure-path test suite.
 *
 * @details Validates end-to-end interoperability across:
 *          1. Multi-process fork + SCM_RIGHTS peer-authenticated FD/eventfd
 *             passing + epoll edge-coalesced reactor + Batch-16 + shutdown
 *             drain.
 *          2. Multi-process crash recovery (mid-write and mid-read peer death)
 *             across Zero-Trust AoS, Packed, and SoA rings.
 *          3. Multi-threaded 2P-2C MPMC stress across execution modes
 *             (Zero-Trust, Trusted+Packed, Trusted+Packed+SoA, Wait-Free+SoA)
 *             and all wait policies (ZERO_SPIN, ADAPTIVE, HW_MONITOR).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc.h"
#include "rbipc_ipc.h"
#include "rbipc_test.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

void setUp(void) {}
void tearDown(void) {}

static void test_e2e_fork_scm_rights_epoll_batch_shutdown(void) {
    int sv[2];
    TEST_ASSERT_EQUAL_INT(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

    rbipc_ring_t *prod = nullptr;
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_create_ex(nullptr, 64, 64,
                                   RBIPC_SHM_ANON | RBIPC_FLAG_SOA, 0, &prod));
    int p_efd = -1;
    TEST_ASSERT_RC(RBIPC_OK, rbipc_enable_eventfd(prod, &p_efd));

    const uint32_t total_msgs = 1024U;
    pid_t pid = fork();
    TEST_ASSERT_TRUE(pid >= 0);

    if (pid == 0) {
        close(sv[0]);
        rbipc_ring_t *cons = nullptr;
        if (rbipc_recv_fd_auth(sv[1], RBIPC_ROLE_CONSUMER, getuid(), getgid(),
                               &cons) != RBIPC_OK) {
            _exit(2);
        }
        close(sv[1]);

        int c_efd = -1;
        if (rbipc_get_eventfd(cons, &c_efd) != RBIPC_OK || c_efd < 0) {
            _exit(3);
        }
        int ep = epoll_create1(EPOLL_CLOEXEC);
        if (ep < 0) {
            _exit(4);
        }
        struct epoll_event ev = RBIPC_ZERO_INIT;
        ev.events = EPOLLIN;
        ev.data.fd = c_efd;
        if (epoll_ctl(ep, EPOLL_CTL_ADD, c_efd, &ev) != 0) {
            _exit(5);
        }

        uint64_t sum = 0;
        uint32_t seen = 0;
        rbipc_rovec_t rov[16];
        uint64_t tickets[16];

        for (;;) {
            uint32_t got = 0;
            int rc = rbipc_read_acquire_batch_nonblock(cons, 16, rov, &got);
            if (rc == RBIPC_OK) {
                for (uint32_t i = 0; i < got; ++i) {
                    if (rov[i].len != sizeof(uint64_t)) {
                        _exit(6);
                    }
                    uint64_t v = 0;
                    memcpy(&v, rov[i].buf, sizeof(v));
                    sum += v;
                    seen++;
                    tickets[i] = rov[i].ticket;
                }
                if (rbipc_read_release_batch(cons, got, tickets) != RBIPC_OK) {
                    _exit(7);
                }
                continue;
            }
            if (rc == RBIPC_ERR_SHUTDOWN) {
                break;
            }
            if (rc != RBIPC_ERR_EMPTY) {
                _exit(8);
            }
            int drc = rbipc_eventfd_drain(cons);
            if (drc != RBIPC_OK) {
                _exit(10);
            }
            struct epoll_event out_ev;
            (void)epoll_wait(ep, &out_ev, 1, 100);
        }

        close(ep);
        if (rbipc_detach(cons) != RBIPC_OK) {
            _exit(11);
        }

        uint64_t expected_sum =
            ((uint64_t)total_msgs * ((uint64_t)total_msgs - 1ULL)) / 2ULL;
        if (seen != total_msgs || sum != expected_sum) {
            _exit(9);
        }
        _exit(0);
    }

    close(sv[1]);
    TEST_ASSERT_RC(RBIPC_OK,
                   rbipc_send_fd_auth(sv[0], prod, getuid(), getgid()));
    close(sv[0]);

    rbipc_iovec_t iov[16];
    uint64_t tickets[16];
    uint32_t lens[16];
    uint32_t sent = 0;
    while (sent < total_msgs) {
        uint32_t req = total_msgs - sent;
        if (req > 16U) {
            req = 16U;
        }
        uint32_t got = 0;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_reserve_write_batch(prod, req, iov, &got));
        for (uint32_t i = 0; i < got; ++i) {
            uint64_t v = (uint64_t)(sent + i);
            memcpy(iov[i].buf, &v, sizeof(v));
            tickets[i] = iov[i].ticket;
            lens[i] = (uint32_t)sizeof(v);
        }
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_commit_write_batch(prod, got, tickets, lens));
        sent += got;
    }

    TEST_ASSERT_RC(RBIPC_OK, rbipc_shutdown(prod));
    int status = 0;
    TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
    TEST_ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(prod));
}

static void test_e2e_multiproc_crash_recovery_aos_packed_soa(void) {
    const uint32_t zmodes[] = {0U, RBIPC_FLAG_PACKED, RBIPC_FLAG_SOA};
    for (size_t m = 0; m < RBIPC_COUNTOF(zmodes); ++m) {
        char name[64];
        rbipc_test_unique_name(name, sizeof(name), "crash");
        int drc = rbipc_destroy(name);
        (void)drc;

        rbipc_ring_t *r = nullptr;
        TEST_ASSERT_RC(RBIPC_OK,
                       rbipc_create_ex(name, 8, 64, RBIPC_SHM_NAMED | zmodes[m],
                                       RBIPC_DEFAULT_SHM_MODE, &r));

        /* 1. Child producer dies mid-write (reserved, never committed) */
        pid_t pid = fork();
        TEST_ASSERT_TRUE(pid >= 0);
        if (pid == 0) {
            rbipc_ring_t *cp = nullptr;
            if (rbipc_attach_ex(name, RBIPC_ROLE_PRODUCER, &cp) != RBIPC_OK) {
                _exit(2);
            }
            void *wbuf = nullptr;
            uint64_t wt = 0;
            if (rbipc_reserve_write_nonblock(cp, 16, &wbuf, &wt) != RBIPC_OK) {
                _exit(3);
            }
            _exit(0); /* Crash without commit or detach */
        }
        int status = 0;
        TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
        TEST_ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

        /* Parent consumer recovers dead producer's slot as RBIPC_ERR_POISONED
         */
        char out[64] = RBIPC_ZERO_INIT;
        uint32_t out_len = 0;
        TEST_ASSERT_RC(
            RBIPC_ERR_POISONED,
            rbipc_read_timeout(r, out, sizeof(out), &out_len, 200000000ULL));

        /* 2. Child consumer dies mid-read (acquired, never released) */
        const char msg[] = "live_msg";
        TEST_ASSERT_RC(RBIPC_OK, rbipc_write_nonblock(r, msg, sizeof(msg)));
        pid = fork();
        TEST_ASSERT_TRUE(pid >= 0);
        if (pid == 0) {
            rbipc_ring_t *cc = nullptr;
            if (rbipc_attach_ex(name, RBIPC_ROLE_CONSUMER, &cc) != RBIPC_OK) {
                _exit(2);
            }
            const void *rbuf = nullptr;
            uint32_t rlen = 0;
            uint64_t rt = 0;
            if (rbipc_read_acquire_nonblock(cc, &rbuf, &rlen, &rt) !=
                RBIPC_OK) {
                _exit(3);
            }
            _exit(0); /* Crash without release or detach */
        }
        TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
        TEST_ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

        /* Parent writes 8 messages (wrapping onto dead consumer's slot) -> must
         * auto-recover dead consumer without deadlock! */
        for (uint32_t i = 0; i < 8U; ++i) {
            TEST_ASSERT_RC(RBIPC_OK, rbipc_write_timeout(r, msg, sizeof(msg),
                                                         200000000ULL));
        }
        for (uint32_t i = 0; i < 8U; ++i) {
            TEST_ASSERT_RC(RBIPC_OK,
                           rbipc_read_nonblock(r, out, sizeof(out), &out_len));
            TEST_ASSERT_EQUAL_UINT32((uint32_t)sizeof(msg), out_len);
        }

        TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
        TEST_ASSERT_RC(RBIPC_OK, rbipc_destroy(name));
    }
}

typedef struct {
    rbipc_ring_t *ring;
    uint32_t count;
    uint32_t id;
    bool use_batch;
    uint64_t checksum;
} mpmc_worker_ctx_t;

static void *mpmc_prod_worker(void *arg) {
    mpmc_worker_ctx_t *ctx = (mpmc_worker_ctx_t *)arg;
    uint64_t sum = 0;
    if (ctx->use_batch) {
        rbipc_iovec_t iov[16];
        uint64_t tickets[16];
        uint32_t lens[16];
        uint32_t sent = 0;
        while (sent < ctx->count) {
            uint32_t req = ctx->count - sent;
            if (req > 16U) {
                req = 16U;
            }
            uint32_t got = 0;
            if (rbipc_reserve_write_batch(ctx->ring, req, iov, &got) !=
                RBIPC_OK) {
                return nullptr;
            }
            for (uint32_t i = 0; i < got; ++i) {
                uint64_t val =
                    ((uint64_t)ctx->id << 32U) | (uint64_t)(sent + i + 1U);
                memcpy(iov[i].buf, &val, sizeof(val));
                tickets[i] = iov[i].ticket;
                lens[i] = (uint32_t)sizeof(val);
                sum += val;
            }
            if (rbipc_commit_write_batch(ctx->ring, got, tickets, lens) !=
                RBIPC_OK) {
                return nullptr;
            }
            sent += got;
        }
    } else {
        for (uint32_t i = 0; i < ctx->count; ++i) {
            uint64_t val = ((uint64_t)ctx->id << 32U) | (uint64_t)(i + 1U);
            if (rbipc_write(ctx->ring, &val, (uint32_t)sizeof(val)) !=
                RBIPC_OK) {
                return nullptr;
            }
            sum += val;
        }
    }
    ctx->checksum = sum;
    return nullptr;
}

static void *mpmc_cons_worker(void *arg) {
    mpmc_worker_ctx_t *ctx = (mpmc_worker_ctx_t *)arg;
    uint64_t sum = 0;
    if (ctx->use_batch) {
        rbipc_rovec_t rov[16];
        uint64_t tickets[16];
        uint32_t recvd = 0;
        while (recvd < ctx->count) {
            uint32_t req = ctx->count - recvd;
            if (req > 16U) {
                req = 16U;
            }
            uint32_t got = 0;
            if (rbipc_read_acquire_batch(ctx->ring, req, rov, &got) !=
                RBIPC_OK) {
                return nullptr;
            }
            uint32_t valid = 0;
            for (uint32_t i = 0; i < got; ++i) {
                tickets[i] = rov[i].ticket;
                if (rov[i].buf == nullptr) {
                    /* Poisoned turn (audit recovery): per the
                     * rbipc_read_acquire_batch contract buf is null and the
                     * entry carries no message; release the ticket and skip
                     * it. The producer re-delivers the message on a fresh
                     * turn. */
                    continue;
                }
                uint64_t val = 0;
                memcpy(&val, rov[i].buf, sizeof(val));
                sum += val;
                ++valid;
            }
            if (rbipc_read_release_batch(ctx->ring, got, tickets) != RBIPC_OK) {
                return nullptr;
            }
            recvd += valid;
        }
    } else {
        for (uint32_t i = 0; i < ctx->count;) {
            uint64_t val = 0;
            uint32_t len = 0;
            int rc = rbipc_read(ctx->ring, &val, (uint32_t)sizeof(val), &len);
            if (rc == RBIPC_ERR_POISONED) {
                /* Poisoned turn (audit recovery): the library released the
                 * ticket; the producer re-delivers on a fresh turn. */
                continue;
            }
            if (rc != RBIPC_OK) {
                return nullptr;
            }
            sum += val;
            ++i;
        }
    }
    ctx->checksum = sum;
    return nullptr;
}

static void test_e2e_mpmc_all_modes_and_policies(void) {
    const uint32_t modes[] = {
        0U,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED,
        RBIPC_FLAG_TRUSTED | RBIPC_FLAG_PACKED | RBIPC_FLAG_SOA,
        RBIPC_FLAG_WAIT_FREE | RBIPC_FLAG_SOA,
    };
    const uint32_t policies[] = {
        RBIPC_WAIT_ZERO_SPIN,
        RBIPC_WAIT_ADAPTIVE,
        RBIPC_WAIT_HW_MONITOR,
    };

    for (size_t m = 0; m < RBIPC_COUNTOF(modes); ++m) {
        for (size_t p = 0; p < RBIPC_COUNTOF(policies); ++p) {
            rbipc_ring_t *r = nullptr;
            TEST_ASSERT_RC(RBIPC_OK,
                           rbipc_create_ex(nullptr, 64, 64,
                                           RBIPC_SHM_ANON | modes[m], 0, &r));
            TEST_ASSERT_RC(RBIPC_OK, rbipc_set_wait_policy(r, policies[p]));

            /* Run both single-slot and Batch-16 MPMC (2P-2C) sharing handle */
            for (int use_batch = 0; use_batch <= 1; ++use_batch) {
                pthread_t pth[2];
                pthread_t cth[2];
                mpmc_worker_ctx_t pctx[2];
                mpmc_worker_ctx_t cctx[2];
                const uint32_t per_worker = 500U;

                for (int i = 0; i < 2; ++i) {
                    pctx[i] = (mpmc_worker_ctx_t){.ring = r,
                                                  .count = per_worker,
                                                  .id = (uint32_t)(i + 1),
                                                  .use_batch = (use_batch != 0),
                                                  .checksum = 0};
                    cctx[i] = (mpmc_worker_ctx_t){.ring = r,
                                                  .count = per_worker,
                                                  .id = (uint32_t)(i + 1),
                                                  .use_batch = (use_batch != 0),
                                                  .checksum = 0};
                    TEST_ASSERT_EQUAL_INT(
                        0, pthread_create(&cth[i], nullptr, mpmc_cons_worker,
                                          &cctx[i]));
                    TEST_ASSERT_EQUAL_INT(
                        0, pthread_create(&pth[i], nullptr, mpmc_prod_worker,
                                          &pctx[i]));
                }
                for (int i = 0; i < 2; ++i) {
                    TEST_ASSERT_EQUAL_INT(0, pthread_join(pth[i], nullptr));
                    TEST_ASSERT_EQUAL_INT(0, pthread_join(cth[i], nullptr));
                }
                TEST_ASSERT_EQUAL_UINT64(pctx[0].checksum + pctx[1].checksum,
                                         cctx[0].checksum + cctx[1].checksum);
            }

            TEST_ASSERT_RC(RBIPC_OK, rbipc_detach(r));
        }
    }
}

int main(void) {
    RBIPC_TEST_BEGIN("test_e2e_comprehensive_matrix");
    RUN_TEST(test_e2e_fork_scm_rights_epoll_batch_shutdown);
    RUN_TEST(test_e2e_multiproc_crash_recovery_aos_packed_soa);
    RUN_TEST(test_e2e_mpmc_all_modes_and_policies);
    RBIPC_TEST_END();
}
