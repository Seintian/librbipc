/**
 * @file test_unit_ipc.c
 * @brief Unit tests for UNIX domain socket SCM_RIGHTS descriptor passing
 * utilities.
 */

#include "rbipc.h"
#include "rbipc_cstd.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>

static long count_open_fds(void) {
    long n = 0;
    DIR *d = opendir("/proc/self/fd");
    assert(d != nullptr);
    while (readdir(d) != nullptr) {
        n++;
    }
    closedir(d);
    return n;
}

static void test_ipc_invalid_params(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    rbipc_ring_t *ring = nullptr;
    assert(rbipc_send_fd(-1, nullptr) == RBIPC_ERR_INVAL);
    assert(rbipc_send_fd(sv[0], nullptr) == RBIPC_ERR_INVAL);
    assert(rbipc_recv_fd(-1, &ring) == RBIPC_ERR_INVAL);
    assert(rbipc_recv_fd(sv[1], nullptr) == RBIPC_ERR_INVAL);
    assert(rbipc_recv_fd_ex(-1, RBIPC_ROLE_CONSUMER, &ring) == RBIPC_ERR_INVAL);
    assert(rbipc_recv_fd_ex(sv[1], 0, &ring) == RBIPC_ERR_INVAL);
    assert(rbipc_recv_fd_ex(sv[1], 0xFFFF, &ring) == RBIPC_ERR_INVAL);

    int out_fd = -1;
    assert(rbipc_ipc_send_fd(-1, sv[0]) == RBIPC_ERR_INVAL);
    assert(rbipc_ipc_send_fd(sv[0], -1) == RBIPC_ERR_INVAL);
    assert(rbipc_ipc_recv_fd(-1, &out_fd) == RBIPC_ERR_INVAL);
    assert(rbipc_ipc_recv_fd(sv[1], nullptr) == RBIPC_ERR_INVAL);

    close(sv[0]);
    close(sv[1]);
}

static void test_ipc_send_recv_ring(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    /* 1. Create anonymous ring buffer (memfd, no path in /dev/shm) */
    rbipc_ring_t *sender_ring = nullptr;
    int rc = rbipc_create(nullptr, 64, 256, &sender_ring);
    assert(rc == RBIPC_OK);
    assert(sender_ring != nullptr);

    /* 2. Write a message into the ring before sending */
    void *wbuf = nullptr;
    uint64_t wticket = 0;
    const char *test_msg = "Zero-trust memfd passing via SCM_RIGHTS";
    uint32_t msg_len = (uint32_t)strlen(test_msg) + 1;

    rc = rbipc_reserve_write(sender_ring, msg_len, &wbuf, &wticket);
    assert(rc == RBIPC_OK);
    memcpy(wbuf, test_msg, msg_len);
    rc = rbipc_commit_write(sender_ring, wticket, msg_len);
    assert(rc == RBIPC_OK);

    /* 3. Send ring descriptor across UNIX socket */
    rc = rbipc_send_fd(sv[0], sender_ring);
    assert(rc == RBIPC_OK);

    /* 4. Receive ring descriptor on other end and attach as consumer */
    rbipc_ring_t *recv_ring = nullptr;
    rc = rbipc_recv_fd_ex(sv[1], RBIPC_ROLE_CONSUMER, &recv_ring);
    assert(rc == RBIPC_OK);
    assert(recv_ring != nullptr);

    /* 5. Read message through received ring handle */
    const void *rbuf = nullptr;
    uint32_t rlen = 0;
    uint64_t rticket = 0;
    rc = rbipc_read_acquire(recv_ring, &rbuf, &rlen, &rticket);
    assert(rc == RBIPC_OK);
    assert(rlen == msg_len);
    assert(strcmp((const char *)rbuf, test_msg) == 0);
    rc = rbipc_read_release(recv_ring, rticket);
    assert(rc == RBIPC_OK);

    /* 6. Clean up */
    rbipc_detach(recv_ring);
    rbipc_detach(sender_ring);
    close(sv[0]);
    close(sv[1]);
}

static void test_ipc_peer_credentials_and_auth(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    rbipc_peer_cred_t cred;
    memset(&cred, 0, sizeof(cred));
    assert(rbipc_ipc_get_peer_cred(-1, &cred) == RBIPC_ERR_INVAL);
    assert(rbipc_ipc_get_peer_cred(sv[0], nullptr) == RBIPC_ERR_INVAL);

    int rc = rbipc_ipc_get_peer_cred(sv[0], &cred);
    assert(rc == RBIPC_OK);
    assert(cred.pid == getpid());
    assert(cred.uid == getuid());
    assert(cred.gid == getgid());

    assert(rbipc_ipc_verify_peer(-1, cred.uid, cred.gid) == RBIPC_ERR_INVAL);
    assert(rbipc_ipc_verify_peer(sv[0], cred.uid, cred.gid) == RBIPC_OK);
    assert(rbipc_ipc_verify_peer(sv[0], cred.uid, (gid_t)-1) == RBIPC_OK);
    assert(rbipc_ipc_verify_peer(sv[0], (uid_t)-1, cred.gid) == RBIPC_OK);
    assert(rbipc_ipc_verify_peer(sv[0], cred.uid + 9999, cred.gid) ==
           RBIPC_ERR_INVAL);
    assert(rbipc_ipc_verify_peer(sv[0], cred.uid, cred.gid + 9999) ==
           RBIPC_ERR_INVAL);

    rbipc_ring_t *ring = nullptr;
    assert(rbipc_create(nullptr, 64, 256, &ring) == RBIPC_OK);

    /* Failed send due to wrong expected peer UID */
    assert(rbipc_send_fd_auth(sv[0], ring, cred.uid + 9999, cred.gid) ==
           RBIPC_ERR_INVAL);

    /* Successful authenticated send and receive */
    assert(rbipc_send_fd_auth(sv[0], ring, cred.uid, cred.gid) == RBIPC_OK);

    rbipc_ring_t *recv_ring = nullptr;
    assert(rbipc_recv_fd_auth(sv[1], RBIPC_ROLE_CONSUMER, cred.uid, cred.gid,
                              &recv_ring) == RBIPC_OK);
    assert(recv_ring != nullptr);

    rbipc_detach(recv_ring);
    rbipc_detach(ring);
    close(sv[0]);
    close(sv[1]);
}

static void test_ipc_multi_fds(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    int p1[2], p2[2];
    assert(pipe(p1) == 0);
    assert(pipe(p2) == 0);

    int send_fds[3] = {p1[0], p1[1], p2[0]};
    assert(rbipc_ipc_send_fds(sv[0], send_fds, 3) == RBIPC_OK);

    int recv_fds[4] = {-1, -1, -1, -1};
    size_t recv_count = 0;
    assert(rbipc_ipc_recv_fds(sv[1], recv_fds, 4, &recv_count) == RBIPC_OK);
    assert(recv_count == 3);
    assert(recv_fds[0] >= 0 && recv_fds[1] >= 0 && recv_fds[2] >= 0);
    assert(recv_fds[3] == -1);

    /* Test write through pipe across received descriptors */
    char write_byte = 'X';
    assert(write(recv_fds[1], &write_byte, 1) == 1);
    char read_byte = 0;
    assert(read(recv_fds[0], &read_byte, 1) == 1);
    assert(read_byte == 'X');

    close(recv_fds[0]);
    close(recv_fds[1]);
    close(recv_fds[2]);
    close(p1[0]);
    close(p1[1]);
    close(p2[0]);
    close(p2[1]);
    close(sv[0]);
    close(sv[1]);
}

static void test_ipc_auto_eventfd_binding(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    /* 1. Create anonymous ring and enable eventfd reactor */
    rbipc_ring_t *sender_ring = nullptr;
    assert(rbipc_create(nullptr, 16, 64, &sender_ring) == RBIPC_OK);
    int s_efd = -1;
    assert(rbipc_enable_eventfd(sender_ring, &s_efd) == RBIPC_OK);
    assert(s_efd >= 0);

    /* 2. Send ring across socket: rbipc_send_fd bundles both shm_fd and
     * event_fd */
    assert(rbipc_send_fd(sv[0], sender_ring) == RBIPC_OK);

    /* 3. Receive ring on peer end */
    rbipc_ring_t *recv_ring = nullptr;
    assert(rbipc_recv_fd(sv[1], &recv_ring) == RBIPC_OK);
    assert(recv_ring != nullptr);

    /* 4. Verify receiver automatically bound the eventfd */
    int r_efd = -1;
    assert(rbipc_get_eventfd(recv_ring, &r_efd) == RBIPC_OK);
    assert(r_efd >= 0);

    /* 5. Signal from sender and drain from receiver */
    uint64_t inc = 1;
    assert(write(s_efd, &inc, sizeof(inc)) == (ssize_t)sizeof(inc));
    assert(rbipc_eventfd_drain(recv_ring) == RBIPC_OK);

    rbipc_detach(recv_ring);
    rbipc_detach(sender_ring);
    close(sv[0]);
    close(sv[1]);
}

static void test_ipc_eventfd_type_validation(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    rbipc_ring_t *sender_ring = nullptr;
    assert(rbipc_create(nullptr, 16, 64, &sender_ring) == RBIPC_OK);
    int shm_fd = rbipc_get_fd(sender_ring);
    assert(shm_fd >= 0);

    /* A hostile peer sending a memfd in the eventfd slot must be rejected
     * with RBIPC_ERR_INVAL: the reactor signal path would otherwise write 8
     * bytes into the mis-typed descriptor (shared-memory corruption). Both
     * received descriptors must be closed (no fd leak). */
    int evil = memfd_create("rbipc-test-evil-memfd", 0);
    assert(evil >= 0);
    int evil_fds[2] = {shm_fd, evil};
    assert(rbipc_ipc_send_fds(sv[0], evil_fds, 2) == RBIPC_OK);

    rbipc_ring_t *recv_ring = nullptr;
    long fds_before = count_open_fds();
    assert(rbipc_recv_fd_ex(sv[1], RBIPC_ROLE_CONSUMER, &recv_ring) ==
           RBIPC_ERR_INVAL);
    assert(recv_ring == nullptr);
    assert(count_open_fds() == fds_before);
    close(evil); /* sender-side copy lives in this test process */

    /* A socket fd in the eventfd slot must equally be rejected. */
    int evil2 = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(evil2 >= 0);
    int evil2_fds[2] = {shm_fd, evil2};
    assert(rbipc_ipc_send_fds(sv[0], evil2_fds, 2) == RBIPC_OK);
    assert(rbipc_recv_fd_ex(sv[1], RBIPC_ROLE_CONSUMER, &recv_ring) ==
           RBIPC_ERR_INVAL);
    assert(recv_ring == nullptr);
    close(evil2);

    rbipc_detach(sender_ring);
    close(sv[0]);
    close(sv[1]);
}

int main(void) {
    printf("[test_unit_ipc] Running UNIX domain socket SCM_RIGHTS tests...\n");
    test_ipc_invalid_params();
    test_ipc_send_recv_ring();
    test_ipc_peer_credentials_and_auth();
    test_ipc_multi_fds();
    test_ipc_auto_eventfd_binding();
    test_ipc_eventfd_type_validation();
    printf("[test_unit_ipc] All tests passed successfully.\n");
    return 0;
}
