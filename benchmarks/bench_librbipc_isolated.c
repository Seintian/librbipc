/**
 * @file bench_librbipc_isolated.c
 * @brief Standalone benchmarking harness for librbipc to enable high-resolution
 * Linux perf profiling.
 *
 * Evaluates:
 * 1. Pointer-only / 8-byte value exchange (direct reference-passing comparison
 * with DPDK and Disruptor)
 * 2. Full 64-byte payload memcpy exchange
 * 3. B-Queue vector batching (batch size 32)
 *
 * Supports both intra-process multi-threading and multi-process fork models.
 */

#include "rbipc.h"
#include "bench_common.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <sys/wait.h>
#include <time.h>
#include <assert.h>

#define BENCH_SHM_NAME "/rbench_isolated"

static inline void bench_cpu_pause(void) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__riscv)
    __asm__ volatile(".long 0x0100000f" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static uint64_t bench_gcd_u64(uint64_t a, uint64_t b) {
    while (b != 0) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}
#define RING_CAPACITY 2048

static inline uint64_t get_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * RBIPC_NSEC_PER_SEC + (uint64_t)ts.tv_nsec;
}

/**
 * @brief Parse a positive integer CLI argument, falling back to @p def on
 * missing, non-numeric, or non-positive input.
 */
static int parse_positive_int(const char *s, int def) {
    if (s == nullptr || *s == '\0') {
        return def;
    }
    char *end = nullptr;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < 1 || v > INT_MAX) {
        return def;
    }
    return (int)v;
}

typedef enum {
    BENCH_MODE_PTR = 0,  /* 8-byte pointer/scalar exchange */
    BENCH_MODE_COPY = 1, /* 64-byte full payload memcpy */
    BENCH_MODE_BATCH = 2 /* B-Queue vector batching (32 items) */
} bench_mode_t;

typedef struct {
    rbipc_ring_t *ring;
    uint64_t iters;
    bench_mode_t mode;
    uint32_t batch_size;
    int pin_cpu; /**< >= 0 to pin worker thread to this logical CPU */
} bench_ctx_t;

static void bench_apply_pin(int cpu_id) {
    if (cpu_id < 0) {
        return;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu_id, &set);
    (void)sched_setaffinity(0, sizeof(set), &set);
}

static int bench_collect_allowed_cpus(int *out_cpus, int max_cpus) {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
        return 0;
    }
    int n = 0;
    for (int c = 0; c < CPU_SETSIZE && n < max_cpus; ++c) {
        if (CPU_ISSET(c, &allowed)) {
            out_cpus[n++] = c;
        }
    }
    return n;
}

/* --- Consumer Worker (Unified 1P-1C & MPMC) --- */
static void *consumer_fn(void *arg) {
    bench_ctx_t *ctx = (bench_ctx_t *)arg;
    bench_apply_pin(ctx->pin_cpu);
    rbipc_ring_t *r = ctx->ring;
    uint64_t iters = ctx->iters;

    if (ctx->mode == BENCH_MODE_BATCH) {
        uint32_t bsize = ctx->batch_size;
        uint64_t count = 0;
        rbipc_rovec_t rovs[64];
        uint64_t tickets[64];

        while (count < iters) {
            uint32_t req = (uint32_t)(iters - count);
            if (req > bsize)
                req = bsize;
            uint32_t acquired = 0;
            while (rbipc_read_acquire_batch(r, req, rovs, &acquired) !=
                   RBIPC_OK) {
                bench_cpu_pause();
            }
            for (uint32_t k = 0; k < acquired; k++) {
                tickets[k] = rovs[k].ticket;
            }
            rbipc_read_release_batch(r, acquired, tickets);
            count += acquired;
        }
    } else {
        const void *buf;
        uint32_t len;
        uint64_t ticket = 0;
        char sink[64];

        for (uint64_t i = 0; i < iters; i++) {
            while (rbipc_read_acquire(r, &buf, &len, &ticket) != RBIPC_OK) {
                bench_cpu_pause();
            }
            if (ctx->mode == BENCH_MODE_PTR && buf) {
                uintptr_t val = *(const uintptr_t *)buf;
                (void)val;
            } else if (ctx->mode == BENCH_MODE_COPY && buf) {
                memcpy(sink, buf, len > sizeof(sink) ? sizeof(sink) : len);
            }
            rbipc_read_release(r, ticket);
        }
    }
    return nullptr;
}

/* --- Producer Worker (Unified 1P-1C & MPMC) --- */
static void *producer_fn(void *arg) {
    bench_ctx_t *ctx = (bench_ctx_t *)arg;
    bench_apply_pin(ctx->pin_cpu);
    rbipc_ring_t *r = ctx->ring;
    uint64_t iters = ctx->iters;

    if (ctx->mode == BENCH_MODE_BATCH) {
        uint32_t bsize = ctx->batch_size;
        uint64_t sent = 0;
        rbipc_iovec_t iovs[64];
        uint64_t tickets[64];
        uint32_t lens[64];

        while (sent < iters) {
            uint32_t req = (uint32_t)(iters - sent);
            if (req > bsize)
                req = bsize;
            uint32_t reserved = 0;
            while (rbipc_reserve_write_batch(r, req, iovs, &reserved) !=
                   RBIPC_OK) {
                bench_cpu_pause();
            }
            for (uint32_t k = 0; k < reserved; k++) {
                tickets[k] = iovs[k].ticket;
                lens[k] = 64;
                *(uintptr_t *)iovs[k].buf = (uintptr_t)(sent + k);
            }
            rbipc_commit_write_batch(r, reserved, tickets, lens);
            sent += reserved;
        }
    } else if (ctx->mode == BENCH_MODE_PTR) {
        void *buf;
        uint64_t ticket = 0;

        for (uint64_t i = 0; i < iters; i++) {
            while (rbipc_reserve_write(r, 8, &buf, &ticket) != RBIPC_OK) {
                bench_cpu_pause();
            }
            *(uintptr_t *)buf = (uintptr_t)i;
            rbipc_commit_write(r, ticket, 8);
        }
    } else {
        char payload[64];
        memset(payload, 0x5A, sizeof(payload));
        void *buf;
        uint64_t ticket = 0;

        for (uint64_t i = 0; i < iters; i++) {
            while (rbipc_reserve_write(r, 64, &buf, &ticket) != RBIPC_OK) {
                bench_cpu_pause();
            }
            memcpy(buf, payload, 64);
            rbipc_commit_write(r, ticket, 64);
        }
    }
    return nullptr;
}

int main(int argc, char **argv) {
    bench_mode_t mode = BENCH_MODE_PTR;
    uint64_t iters = 1000000ULL;
    uint32_t policy = RBIPC_WAIT_ADAPTIVE;
    bool use_fork = false;
    bool trusted = false;
    bool packed = false;
    bool soa = false;
    bool remap = false;
    bool wait_free = false;
    bool pin_threads = false;
    uint64_t warmup_iters = UINT64_MAX; /* auto: 10k when iters >= 100k */
    int num_prods = 1;
    int num_cons = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--ptr") == 0) {
            mode = BENCH_MODE_PTR;
        } else if (strcmp(argv[i], "--copy") == 0) {
            mode = BENCH_MODE_COPY;
        } else if (strcmp(argv[i], "--batch") == 0) {
            mode = BENCH_MODE_BATCH;
        } else if (strcmp(argv[i], "--zero-spin") == 0) {
            policy = RBIPC_WAIT_ZERO_SPIN;
        } else if (strcmp(argv[i], "--adaptive") == 0) {
            policy = RBIPC_WAIT_ADAPTIVE;
        } else if (strcmp(argv[i], "--hw-monitor") == 0) {
            policy = RBIPC_WAIT_HW_MONITOR;
        } else if (strcmp(argv[i], "--fork") == 0) {
            use_fork = true;
        } else if (strcmp(argv[i], "--trusted") == 0) {
            trusted = true;
        } else if (strcmp(argv[i], "--packed") == 0) {
            packed = true;
        } else if (strcmp(argv[i], "--soa") == 0) {
            soa = true;
        } else if (strcmp(argv[i], "--waitfree") == 0) {
            wait_free = true;
        } else if (strcmp(argv[i], "--remap") == 0) {
            remap = true;
        } else if (strcmp(argv[i], "--pin") == 0) {
            pin_threads = true;
        } else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) {
            warmup_iters = strtoull(argv[++i], nullptr, 10);
        } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            iters = strtoull(argv[++i], nullptr, 10);
        } else if (strcmp(argv[i], "--mpmc") == 0 && i + 2 < argc) {
            num_prods = parse_positive_int(argv[++i], 1);
            num_cons = parse_positive_int(argv[++i], 1);
            if (num_prods < 1)
                num_prods = 1;
            if (num_cons < 1)
                num_cons = 1;
        } else if (strcmp(argv[i], "--prods") == 0 && i + 1 < argc) {
            num_prods = parse_positive_int(argv[++i], 1);
            if (num_prods < 1)
                num_prods = 1;
        } else if (strcmp(argv[i], "--cons") == 0 && i + 1 < argc) {
            num_cons = parse_positive_int(argv[++i], 1);
            if (num_cons < 1)
                num_cons = 1;
        } else {
            fprintf(stderr,
                    "bench_librbipc_isolated: unknown or incomplete option "
                    "'%s'\n",
                    argv[i]);
            return 1;
        }
    }

    const char *mode_str =
        (mode == BENCH_MODE_PTR)    ? "8-Byte Pointer / Scalar Exchange"
        : (mode == BENCH_MODE_COPY) ? "64-Byte Payload memcpy"
                                    : "B-Queue Vector Batch (32 items)";
    const char *pol_str = (policy == RBIPC_WAIT_ADAPTIVE)     ? "ADAPTIVE"
                          : (policy == RBIPC_WAIT_HW_MONITOR) ? "HW_MONITOR"
                                                              : "ZERO_SPIN";
    if (warmup_iters == UINT64_MAX) {
        warmup_iters = (iters >= 100000ULL) ? 10000ULL : 0ULL;
    }

    bench_env_state_t env_state;
    bench_prepare_environment(&env_state);

    int allowed_cpus[256];
    int num_allowed =
        pin_threads ? bench_collect_allowed_cpus(allowed_cpus, 256) : 0;

    printf("==================================================================="
           "===\n");
    printf("   librbipc Isolated Profiling Harness\n");
    printf("   Mode       : %s%s%s%s%s\n", mode_str,
           trusted ? " [TRUSTED]" : "", packed ? " [PACKED]" : "",
           soa ? " [SOA]" : "", remap ? " [REMAP]" : "");
    printf("   Policy     : %s%s\n", pol_str, pin_threads ? " [PINNED]" : "");
    printf("   Iterations : %lu (warmup: %lu)\n", (unsigned long)iters,
           (unsigned long)warmup_iters);
    if (num_prods > 1 || num_cons > 1) {
        printf("   Topology   : MPMC (%dP - %dC)\n", num_prods, num_cons);
    }
    printf("   Model      : %s\n",
           use_fork ? "Multi-Process (fork)" : "Multi-Thread (pthread)");
    printf("==================================================================="
           "===\n");

    rbipc_destroy(BENCH_SHM_NAME);
    rbipc_ring_t *rp = nullptr, *rc = nullptr;
    uint32_t flags = RBIPC_SHM_NAMED;
    if (trusted)
        flags |= RBIPC_FLAG_TRUSTED;
    if (packed)
        flags |= RBIPC_FLAG_PACKED;
    if (soa)
        flags |= RBIPC_FLAG_SOA;
    if (wait_free)
        flags |= RBIPC_FLAG_WAIT_FREE;
    if (remap)
        flags |= RBIPC_FLAG_CACHE_REMAP;
    int rc1 = rbipc_create_ex(BENCH_SHM_NAME, RING_CAPACITY, 128, flags,
                              RBIPC_DEFAULT_SHM_MODE, &rp);
    int rc2 = rbipc_attach(BENCH_SHM_NAME, &rc);
    assert(rc1 == RBIPC_OK && rc2 == RBIPC_OK);

    rbipc_set_wait_policy(rp, policy);
    rbipc_set_wait_policy(rc, policy);

    bench_ctx_t prod_ctx = {
        .ring = rp,
        .iters = iters,
        .mode = mode,
        .batch_size = 32,
        .pin_cpu = (num_allowed > 0) ? allowed_cpus[0] : -1};
    bench_ctx_t cons_ctx = {
        .ring = rc,
        .iters = iters,
        .mode = mode,
        .batch_size = 32,
        .pin_cpu = (num_allowed > 1)
                       ? allowed_cpus[1]
                       : ((num_allowed > 0) ? allowed_cpus[0] : -1)};

    /* Warmup phase before timing to ramp CPU Turbo/P-states and fault pages */
    if (!use_fork && warmup_iters > 0) {
        bench_ctx_t wp = {.ring = rp,
                          .iters = warmup_iters,
                          .mode = mode,
                          .batch_size = 32,
                          .pin_cpu = prod_ctx.pin_cpu};
        bench_ctx_t wc = {.ring = rc,
                          .iters = warmup_iters,
                          .mode = mode,
                          .batch_size = 32,
                          .pin_cpu = cons_ctx.pin_cpu};
        pthread_t wth;
        pthread_create(&wth, nullptr, consumer_fn, &wc);
        producer_fn(&wp);
        pthread_join(wth, nullptr);
    }

    uint64_t t0 = get_ns();

    if (use_fork) {
        int sync_pipe[2];
        assert(pipe(sync_pipe) == 0);
        pid_t pid = fork();
        if (pid == 0) {
            close(sync_pipe[0]);
            consumer_fn(&cons_ctx);
            ssize_t w = write(sync_pipe[1], "OK", 2);
            (void)w;
            close(sync_pipe[1]);
            rbipc_detach(rc);
            _exit(0);
        } else {
            close(sync_pipe[1]);
            producer_fn(&prod_ctx);
            char ack[4];
            ssize_t r = read(sync_pipe[0], ack, 2);
            (void)r;
            close(sync_pipe[0]);
            waitpid(pid, nullptr, 0);
        }
    } else if (num_prods > 1 || num_cons > 1) {
        pthread_t *prod_ths = malloc((size_t)num_prods * sizeof(pthread_t));
        pthread_t *cons_ths = malloc((size_t)num_cons * sizeof(pthread_t));
        bench_ctx_t *p_ctxs = malloc((size_t)num_prods * sizeof(bench_ctx_t));
        bench_ctx_t *c_ctxs = malloc((size_t)num_cons * sizeof(bench_ctx_t));
        assert(prod_ths && cons_ths && p_ctxs && c_ctxs);

        uint64_t np = (uint64_t)num_prods;
        uint64_t nc = (uint64_t)num_cons;
        uint64_t lcm = (np / bench_gcd_u64(np, nc)) * nc;
        uint64_t total_msgs = (iters / lcm) * lcm;
        if (total_msgs == 0) {
            total_msgs = lcm;
        }
        uint64_t iters_p = total_msgs / np;
        uint64_t iters_c = total_msgs / nc;
        iters = total_msgs;

        rbipc_ring_t **p_rings =
            (rbipc_ring_t **)malloc((size_t)num_prods * sizeof(rbipc_ring_t *));
        rbipc_ring_t **c_rings =
            (rbipc_ring_t **)malloc((size_t)num_cons * sizeof(rbipc_ring_t *));
        assert(p_rings && c_rings);

        for (int i = 0; i < num_prods; i++) {
            if (i == 0) {
                p_rings[i] = rp;
            } else {
                assert(rbipc_attach_ex(BENCH_SHM_NAME, RBIPC_ROLE_PRODUCER,
                                       &p_rings[i]) == RBIPC_OK);
                rbipc_set_wait_policy(p_rings[i], policy);
            }
            int cpu = (num_allowed > 0) ? allowed_cpus[i % num_allowed] : -1;
            p_ctxs[i] = (bench_ctx_t){.ring = p_rings[i],
                                      .iters = iters_p,
                                      .mode = mode,
                                      .batch_size = 32,
                                      .pin_cpu = cpu};
        }
        for (int i = 0; i < num_cons; i++) {
            if (i == 0) {
                c_rings[i] = rc;
            } else {
                assert(rbipc_attach_ex(BENCH_SHM_NAME, RBIPC_ROLE_CONSUMER,
                                       &c_rings[i]) == RBIPC_OK);
                rbipc_set_wait_policy(c_rings[i], policy);
            }
            int cpu = (num_allowed > 0)
                          ? allowed_cpus[(num_prods + i) % num_allowed]
                          : -1;
            c_ctxs[i] = (bench_ctx_t){.ring = c_rings[i],
                                      .iters = iters_c,
                                      .mode = mode,
                                      .batch_size = 32,
                                      .pin_cpu = cpu};
        }

        t0 = get_ns();

        for (int i = 0; i < num_cons; i++) {
            pthread_create(&cons_ths[i], nullptr, consumer_fn, &c_ctxs[i]);
        }
        for (int i = 0; i < num_prods; i++) {
            pthread_create(&prod_ths[i], nullptr, producer_fn, &p_ctxs[i]);
        }

        for (int i = 0; i < num_prods; i++) {
            pthread_join(prod_ths[i], nullptr);
        }
        for (int i = 0; i < num_cons; i++) {
            pthread_join(cons_ths[i], nullptr);
        }

        for (int i = 1; i < num_prods; i++) {
            rbipc_detach(p_rings[i]);
        }
        for (int i = 1; i < num_cons; i++) {
            rbipc_detach(c_rings[i]);
        }
        free((void *)p_rings);
        free((void *)c_rings);

        free(prod_ths);
        free(cons_ths);
        free(p_ctxs);
        free(c_ctxs);
    } else {
        pthread_t cons_th;
        pthread_create(&cons_th, nullptr, consumer_fn, &cons_ctx);
        producer_fn(&prod_ctx);
        pthread_join(cons_th, nullptr);
    }

    uint64_t t1 = get_ns();
    uint64_t elapsed_ns = t1 - t0;
    double ops = (double)iters / ((double)elapsed_ns / 1e9);
    double ns_per_op = (double)elapsed_ns / (double)iters;

    printf("\n--> Result:\n");
    printf("    Elapsed Time : %.4f seconds (%.2f ns/op)\n",
           (double)elapsed_ns / 1e9, ns_per_op);
    printf("    Throughput   : %.2f Mops/s (%.2f ops/sec)\n", ops / 1e6, ops);
    printf("==================================================================="
           "===\n");
    /* Export JSON Telemetry */
    bench_hardware_info_t hw_info;
    bench_get_hardware_info(&hw_info);
    char json_path[256];
    bench_get_result_path(json_path, sizeof(json_path),
                          "isolated_benchmark.json");
    FILE *fp = fopen(json_path, "w");
    if (fp) {
        fprintf(fp, "{\n");
        fprintf(fp, "  \"metadata\": {\n");
        fprintf(fp, "    \"cpu_model\": \"%s\",\n", hw_info.cpu_model);
        fprintf(fp, "    \"kernel\": \"%s\",\n", hw_info.kernel);
        fprintf(fp, "    \"profile\": \"%s\",\n", hw_info.profile_name);
        fprintf(fp, "    \"mode\": \"%s\",\n", mode_str);
        fprintf(fp, "    \"policy\": \"%s\",\n", pol_str);
        fprintf(fp, "    \"model\": \"%s\",\n",
                use_fork ? "Multi-Process (fork)" : "Multi-Thread (pthread)");
        fprintf(fp, "    \"iterations\": %lu,\n", (unsigned long)iters);
        fprintf(fp, "    \"governor\": \"%s\",\n", env_state.governor);
        fprintf(fp, "    \"freq_before_mhz\": %d,\n",
                env_state.freq_before_mhz);
        fprintf(fp, "    \"freq_after_mhz\": %d,\n", env_state.freq_after_mhz);
        fprintf(fp, "    \"freq_max_mhz\": %d,\n", env_state.freq_max_mhz);
        fprintf(fp, "    \"warmup_ms\": %u,\n", env_state.warmup_ms);
        fprintf(fp, "    \"loadavg1\": %.2f,\n", env_state.loadavg1);
        fprintf(fp, "    \"loadavg5\": %.2f,\n", env_state.loadavg5);
        fprintf(fp, "    \"loadavg15\": %.2f,\n", env_state.loadavg15);
        fprintf(fp, "    \"on_battery\": %s\n",
                env_state.on_battery ? "true" : "false");
        fprintf(fp, "  },\n");
        fprintf(fp, "  \"result\": {\n");
        fprintf(fp, "    \"elapsed_seconds\": %.6f,\n",
                (double)elapsed_ns / 1e9);
        fprintf(fp, "    \"latency_ns_per_op\": %.2f,\n", ns_per_op);
        fprintf(fp, "    \"throughput_mops\": %.2f,\n", ops / 1e6);
        fprintf(fp, "    \"throughput_ops_sec\": %.2f\n", ops);
        fprintf(fp, "  }\n");
        fprintf(fp, "}\n");
        fclose(fp);
        printf("[INFO] JSON output saved to %s\n", json_path);
    }

    rbipc_detach(rc);
    rbipc_detach(rp);
    rbipc_destroy(BENCH_SHM_NAME);
    return 0;
}
