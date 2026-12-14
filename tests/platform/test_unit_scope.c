/**
 * @file test_unit_scope.c
 * @brief Unit tests for RAII-style lexical scope guards (rbipc_scope.h).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_cstd.h"
#include "rbipc_scope.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <unistd.h>

static int g_cleanup_calls = 0;

static void count_cleanup(int *val) {
    if (val && *val == 42) {
        g_cleanup_calls++;
    }
}

static int helper_early_return(void) {
    errno = EINVAL;
    RBIPC_ERRNO_SCOPE () {
        errno = EAGAIN;
        return 7;
    }
    return 0;
}

static void test_errno_scope_exits(void) {
    /* 1. Normal exit */
    errno = ENOENT;
    RBIPC_ERRNO_SCOPE () {
        errno = EPERM;
    }
    assert(errno == ENOENT);

    /* 2. Early break */
    errno = ENOMEM;
    RBIPC_ERRNO_SCOPE () {
        errno = EACCES;
        break;
    }
    assert(errno == ENOMEM);

    /* 3. Early goto */
    errno = EBUSY;
    RBIPC_ERRNO_SCOPE () {
        errno = EFAULT;
        goto escaped;
    }
escaped:
    assert(errno == EBUSY);

    /* 4. Early return */
    assert(helper_early_return() == 7);
    assert(errno == EINVAL);
}

static void test_fd_guard(void) {
    int raw_fd = -1;
    {
        RBIPC_FD_GUARD(fd) = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        assert(fd >= 0);
        raw_fd = fd;
        assert(fcntl(raw_fd, F_GETFD) != -1);
    }
    assert(fcntl(raw_fd, F_GETFD) == -1 && errno == EBADF);

    int disarmed_fd = -1;
    {
        RBIPC_FD_GUARD(fd) = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        assert(fd >= 0);
        disarmed_fd = fd;
        fd = -1;
    }
    assert(fcntl(disarmed_fd, F_GETFD) != -1);
    close(disarmed_fd);
}

static void test_custom_scope_guard(void) {
    g_cleanup_calls = 0;
    RBIPC_SCOPE_GUARD (int, token, 42, count_cleanup) {
        assert(token == 42);
    }
    assert(g_cleanup_calls == 1);

    RBIPC_SCOPE_GUARD (int, token, 42, count_cleanup) {
        assert(token == 42);
        break;
    }
    assert(g_cleanup_calls == 2);
}

int main(void) {
    printf("[test_unit_scope] Running RAII scope guard tests...\n");
    test_errno_scope_exits();
    test_fd_guard();
    test_custom_scope_guard();
    printf("[test_unit_scope] All tests passed successfully.\n");
    return 0;
}
