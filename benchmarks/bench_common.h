/**
 * @file bench_common.h
 * @brief Common benchmark utilities, hardware profiling, and directory routing
 * for librbipc.
 */

#ifndef RBIPC_BENCH_COMMON_H
#define RBIPC_BENCH_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rbipc_cstd.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sched.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/utsname.h>

/**
 * @brief Portable C99 substring search returning non-zero when @p needle
 *        occurs within @p haystack.
 *
 * @details glibc >= 2.44 expands `strstr(3)` into a C23 `_Generic`
 *          const-detection macro whenever `_GNU_SOURCE` is defined — even
 *          under `-std=c99` — which Clang rejects as `-Wc11-extensions` at
 *          the user-code expansion site under `-Werror`. Benchmark code
 *          therefore must not depend on the platform `strstr`/`strchr`
 *          implementation; this helper performs a plain `strncmp` scan that
 *          is valid ISO C99.
 *
 * @param haystack NUL-terminated string to search (may be nullptr).
 * @param needle NUL-terminated substring to locate (may be nullptr).
 * @return Non-zero when @p needle occurs in @p haystack; zero otherwise. An
 *         empty @p needle always matches; nullptr arguments never match.
 */
static inline int bench_str_contains(const char *haystack, const char *needle) {
    size_t needle_len;
    if (haystack == nullptr || needle == nullptr) {
        return 0;
    }
    needle_len = strlen(needle);
    if (needle_len == 0) {
        return 1;
    }
    for (; *haystack != '\0'; haystack++) {
        if (strncmp(haystack, needle, needle_len) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * @brief Portable C99 first-occurrence character search (like `strchr(3)`).
 *
 * @details Avoids glibc >= 2.44's `_Generic`-based `strchr(3)` macro, which
 *          Clang rejects under `-std=c99 -Werror -Wc11-extensions` whenever
 *          `_GNU_SOURCE` is defined.
 *
 * @param s NUL-terminated string to search (may be nullptr).
 * @param c Character to locate.
 * @return Pointer to the first occurrence of @p c in @p s, or nullptr.
 */
static inline char *bench_str_find_char(char *s, char c) {
    if (s == nullptr) {
        return nullptr;
    }
    for (; *s != '\0'; s++) {
        if (*s == c) {
            return s;
        }
    }
    return nullptr;
}

typedef struct {
    char cpu_model[256];
    int physical_cores;
    int logical_threads;
    char kernel[256];
    char hostname[64];
    bool is_laptop;
    const char *profile_name;
} bench_hardware_info_t;

/**
 * @brief Check whether system is currently running on battery (power-save
 * mode).
 */
static inline bool bench_is_on_battery(void) {
    FILE *f = fopen("/sys/class/power_supply/AC/online", "r");
    if (f) {
        int online = 1;
        if (fscanf(f, "%d", &online) == 1) {
            fclose(f);
            return (online == 0);
        }
        fclose(f);
    }
    f = fopen("/sys/class/power_supply/BAT0/status", "r");
    if (f) {
        char status[32] = RBIPC_ZERO_INIT;
        if (fgets(status, sizeof(status), f)) {
            fclose(f);
            if (bench_str_contains(status, "Discharging")) {
                return true;
            }
        } else {
            fclose(f);
        }
    }
    return false;
}

/**
 * @brief Detect current hardware profile ("laptop_powersave", "laptop", or
 * "home_pc").
 */
static inline const char *bench_detect_profile(void) {
    const char *env = getenv("RBIPC_BENCH_PROFILE");
    if (env && env[0] != '\0') {
        return env;
    }

    bool is_laptop_hw = false;
    char host[64] = RBIPC_ZERO_INIT;
    if (gethostname(host, sizeof(host) - 1) == 0) {
        if (bench_str_contains(host, "LAPTOP") ||
            bench_str_contains(host, "laptop")) {
            is_laptop_hw = true;
        }
    }

    if (!is_laptop_hw) {
        long procs = sysconf(_SC_NPROCESSORS_ONLN);
        if (procs > 0 && procs <= 4) {
            is_laptop_hw = true;
        }
    }

    if (!is_laptop_hw) {
        FILE *f = fopen("/proc/cpuinfo", "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (bench_str_contains(line, "model name") &&
                    (bench_str_contains(line, "Mobile") ||
                     bench_str_contains(line, "Laptop"))) {
                    is_laptop_hw = true;
                    break;
                }
            }
            fclose(f);
        }
    }

    if (is_laptop_hw) {
        if (bench_is_on_battery()) {
            return "laptop_powersave";
        }
        return "laptop";
    }

    return "home_pc";
}

/**
 * @brief Populate hardware information dynamically for JSON telemetry.
 */
static inline void bench_get_hardware_info(bench_hardware_info_t *info) {
    memset(info, 0, sizeof(*info));
    info->profile_name = bench_detect_profile();
    info->is_laptop = (strncmp(info->profile_name, "laptop", 6) == 0);

    if (gethostname(info->hostname, sizeof(info->hostname) - 1) != 0) {
        strncpy(info->hostname, "unknown", sizeof(info->hostname) - 1);
    }

    struct utsname un;
    if (uname(&un) == 0) {
        snprintf(info->kernel, sizeof(info->kernel), "%s %s %s", un.sysname,
                 un.release, un.machine);
    } else {
        strncpy(info->kernel, "Linux (unknown)", sizeof(info->kernel) - 1);
    }

    long online_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    info->logical_threads = (online_cpus > 0) ? (int)online_cpus : 1;
    info->physical_cores =
        (info->logical_threads > 1) ? (info->logical_threads / 2) : 1;

    snprintf(info->cpu_model, sizeof(info->cpu_model), "Unknown Processor");
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "model name", 10) == 0) {
                char *colon = bench_str_find_char(line, ':');
                if (colon) {
                    colon++;
                    while (*colon == ' ' || *colon == '\t')
                        colon++;
                    char *nl = bench_str_find_char(colon, '\n');
                    if (nl)
                        *nl = '\0';
                    strncpy(info->cpu_model, colon,
                            sizeof(info->cpu_model) - 1);
                    break;
                }
            }
        }
        fclose(f);
    }
}

/**
 * @brief Build destination file path in
 * benchmarks/results/<profile>/<filename>.
 */
static inline void bench_get_result_path(char *out_path, size_t max_len,
                                         const char *filename) {
    const char *profile = bench_detect_profile();
    mkdir("benchmarks", S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);
    mkdir("benchmarks/results",
          S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);

    char dir[128];
    snprintf(dir, sizeof(dir), "benchmarks/results/%s", profile);
    mkdir(dir, S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);

    snprintf(out_path, max_len, "benchmarks/results/%s/%s", profile, filename);
}

/**
 * @brief Scale iterations according to the active hardware profile.
 */
static inline uint64_t bench_scale_iterations(uint64_t default_iters,
                                              uint64_t laptop_iters) {
    const char *profile = bench_detect_profile();
    if (strncmp(profile, "laptop", 6) == 0) {
        return laptop_iters;
    }
    return default_iters;
}

/**
 * @brief Yielding spin backoff to prevent CFS thread starvation during thread
 * oversubscription.
 */
static inline void bench_spin_pause(uint32_t *spin_count) {
    if (++(*spin_count) < 256) {
#if defined(__x86_64__) || defined(_M_X64)
        __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#else
        __asm__ volatile("" ::: "memory");
#endif
    } else {
        sched_yield();
        *spin_count = 0;
    }
}

/**
 * @brief Snapshot of the benchmark execution environment relevant to
 *        frequency and power-state attribution.
 *
 * @details Populated by bench_read_env_state() and refined by
 *          bench_warm_cpus(). Frequency fields use -1 to denote "value not
 *          available on this platform" so consumers can omit them from
 *          reports instead of recording misleading zeros.
 */
typedef struct {
    unsigned warmup_ms;  /**< Warmup duration actually used (milliseconds). */
    int freq_before_mhz; /**< Min per-CPU current freq before warmup (MHz);
                              -1 if unknown. */
    int freq_after_mhz;  /**< Max per-CPU current freq after warmup (MHz);
                              -1 if unknown. */
    int freq_max_mhz;  /**< Per-CPU max frequency limit (MHz); -1 if unknown. */
    char governor[32]; /**< cpu0 scaling_governor; "unknown" if unavailable. */
    double loadavg1;   /**< 1-minute load average. */
    double loadavg5;   /**< 5-minute load average. */
    double loadavg15;  /**< 15-minute load average. */
    bool on_battery;   /**< True when the system runs on battery power. */
} bench_env_state_t;

/**
 * @brief Resolve the warmup duration from RBIPC_BENCH_WARMUP_MS.
 *
 * @details Defaults to 500 ms. The value "0" explicitly disables warmup;
 *          empty, non-numeric, trailing-garbage, or out-of-range values fall
 *          back to the default rather than being silently clamped.
 *
 * @return Warmup duration in milliseconds.
 */
static inline unsigned bench_warmup_ms_from_env(void) {
    const char *env = getenv("RBIPC_BENCH_WARMUP_MS");
    if (env == nullptr) {
        return 500u;
    }
    char *end = nullptr;
    errno = 0;
    unsigned long value = strtoul(env, &end, 10);
    if (errno != 0 || end == env || *end != '\0' || value > 0xFFFFFFFFul) {
        return 500u;
    }
    return (unsigned)value;
}

/**
 * @brief Compare two CLOCK_MONOTONIC timestamps.
 *
 * @param a First timestamp.
 * @param b Second timestamp.
 * @return Non-zero when @p a is strictly earlier than @p b; zero otherwise.
 */
static inline int bench_env_ts_before(const struct timespec *a,
                                      const struct timespec *b) {
    if (a->tv_sec != b->tv_sec) {
        return a->tv_sec < b->tv_sec;
    }
    return a->tv_nsec < b->tv_nsec;
}

/**
 * @brief Busy-spin the calling CPU until a monotonic deadline.
 *
 * @details The accumulator is volatile so the compiler cannot elide the
 *          loop; each iteration mixes the counter with the Knuth constant
 *          2654435761u to keep the dependency chain real.
 *
 * @param deadline Absolute CLOCK_MONOTONIC time to spin until.
 * @return Final accumulator value (kept only so the loop cannot be
 *         optimized away; not otherwise meaningful).
 */
static inline uint64_t bench_env_burn_until(const struct timespec *deadline) {
    volatile uint64_t sink = 0;
    uint64_t i = 0;
    struct timespec now;
    while (clock_gettime(CLOCK_MONOTONIC, &now) == 0 &&
           bench_env_ts_before(&now, deadline)) {
        sink += i * 2654435761u;
        i++;
    }
    return (uint64_t)sink;
}

/**
 * @brief Per-CPU burner thread context.
 */
typedef struct {
    int cpu; /**< CPU to pin this burner to; < 0 leaves affinity untouched. */
    struct timespec deadline; /**< Shared CLOCK_MONOTONIC burn deadline. */
    uint64_t sink; /**< Accumulator kept to defeat dead-code elimination. */
} bench_env_burner_t;

/**
 * @brief Burner thread entry: pin to its CPU and spin until the deadline.
 *
 * @param arg Pointer to a bench_env_burner_t owned by the spawner.
 * @return Always nullptr.
 */
static inline void *bench_env_burner_fn(void *arg) {
    bench_env_burner_t *b = (bench_env_burner_t *)arg;
    if (b->cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(b->cpu, &set);
        (void)pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    }
    b->sink = bench_env_burn_until(&b->deadline);
    return nullptr;
}

/**
 * @brief Collect the CPUs allowed for this process via sched_getaffinity.
 *
 * @details Header-local variant of the pattern used by
 *          bench_librbipc_isolated.c so that every harness can warm all
 *          allowed CPUs without depending on benchmark internals.
 *
 * @param out_cpus Output array of logical CPU ids.
 * @param max_cpus Capacity of @p out_cpus.
 * @return Number of CPUs written (0 when affinity is unavailable).
 */
static inline int bench_env_collect_allowed_cpus(int *out_cpus, int max_cpus) {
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

/**
 * @brief Parse per-CPU "cpu MHz" lines from /proc/cpuinfo.
 *
 * @details Only lines starting with "cpu MHz" are considered; each value is
 *          a float in MHz and is rounded to the nearest integer.
 *
 * @param out_min Minimum parsed frequency in MHz, or -1 when no line parses
 *                (may be nullptr to skip).
 * @param out_max Maximum parsed frequency in MHz, or -1 when no line parses
 *                (may be nullptr to skip).
 */
static inline void bench_env_read_cpuinfo_freq_range(int *out_min,
                                                     int *out_max) {
    int min_mhz = -1;
    int max_mhz = -1;
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f != nullptr) {
        char line[256];
        while (fgets(line, sizeof(line), f) != nullptr) {
            if (strncmp(line, "cpu MHz", 7) != 0) {
                continue;
            }
            const char *colon = bench_str_find_char(line, ':');
            if (colon == nullptr) {
                continue;
            }
            double mhz = 0.0;
            if (sscanf(colon + 1, "%lf", &mhz) == 1 && mhz >= 0.0) {
                int m = (int)(mhz + 0.5);
                if (min_mhz < 0 || m < min_mhz) {
                    min_mhz = m;
                }
                if (max_mhz < 0 || m > max_mhz) {
                    max_mhz = m;
                }
            }
        }
        fclose(f);
    }
    if (out_min != nullptr) {
        *out_min = min_mhz;
    }
    if (out_max != nullptr) {
        *out_max = max_mhz;
    }
}

/**
 * @brief Read the current environment fingerprint into @p st.
 *
 * @details Zero-initializes the snapshot first, then fills: warmup_ms from
 *          bench_warmup_ms_from_env(); governor from cpu0's
 *          scaling_governor ("unknown" when unavailable); freq_max_mhz from
 *          cpu0's scaling_max_freq (kHz converted to MHz); freq_before_mhz
 *          as the minimum per-CPU "cpu MHz" from /proc/cpuinfo; load
 *          averages via getloadavg(); and on_battery via
 *          bench_is_on_battery(). Unavailable fields are -1 / "unknown" so
 *          reporters can degrade gracefully.
 *
 * @param st Snapshot to populate (must not be nullptr).
 */
static inline void bench_read_env_state(bench_env_state_t *st) {
    memset(st, 0, sizeof(*st));
    st->warmup_ms = bench_warmup_ms_from_env();
    st->freq_before_mhz = -1;
    st->freq_after_mhz = -1;
    st->freq_max_mhz = -1;
    strncpy(st->governor, "unknown", sizeof(st->governor) - 1);
    st->governor[sizeof(st->governor) - 1] = '\0';

    FILE *f =
        fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "r");
    if (f != nullptr) {
        char gov[32] = RBIPC_ZERO_INIT;
        if (fgets(gov, sizeof(gov), f) != nullptr) {
            size_t len = strcspn(gov, "\r\n");
            gov[len] = '\0';
            if (gov[0] != '\0') {
                strncpy(st->governor, gov, sizeof(st->governor) - 1);
                st->governor[sizeof(st->governor) - 1] = '\0';
            }
        }
        fclose(f);
    }

    f = fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", "r");
    if (f != nullptr) {
        long khz = 0;
        if (fscanf(f, "%ld", &khz) == 1 && khz >= 0) {
            st->freq_max_mhz = (int)(khz / 1000);
        }
        fclose(f);
    }

    bench_env_read_cpuinfo_freq_range(&st->freq_before_mhz, nullptr);

    double loadavg[3] = {-1.0, -1.0, -1.0};
    (void)getloadavg(loadavg, 3);
    st->loadavg1 = loadavg[0];
    st->loadavg5 = loadavg[1];
    st->loadavg15 = loadavg[2];

    st->on_battery = bench_is_on_battery();
}

/**
 * @brief Burn all allowed CPUs for @p ms to raise and stabilize frequency.
 *
 * @details When @p ms is zero this performs no burn and only mirrors
 *          freq_before_mhz into freq_after_mhz. Otherwise the allowed CPU
 *          set is captured via sched_getaffinity (capped at 256 CPUs), the
 *          pre-burn minimum frequency is sampled, one burner pthread per
 *          allowed CPU is spawned (each pinned to its distinct CPU via
 *          pthread_setaffinity_np) and spun until a CLOCK_MONOTONIC
 *          deadline computed before the spawn, all threads are joined, and
 *          the post-burn maximum frequency is recorded. If pthread_create
 *          fails partway, the calling thread burns until the already-computed
 *          absolute deadline (the remaining warmup time) as a fallback
 *          alongside the threads that did spawn.
 *
 * @param ms Warmup duration in milliseconds (0 disables the burn).
 * @param st Snapshot to update (may be nullptr; warmup_ms is set to @p ms
 *           when non-null).
 */
static inline void bench_warm_cpus(unsigned ms, bench_env_state_t *st) {
    if (ms == 0) {
        if (st != nullptr) {
            st->freq_after_mhz = st->freq_before_mhz;
            st->warmup_ms = ms;
        }
        return;
    }

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (time_t)(ms / 1000u);
    deadline.tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }

    int freq_before = -1;
    bench_env_read_cpuinfo_freq_range(&freq_before, nullptr);
    if (freq_before < 0 && st != nullptr && st->freq_before_mhz >= 0) {
        /* The pre-burn re-read failed; keep the value sampled by
         * bench_read_env_state moments earlier instead of clobbering a
         * valid measurement with -1. */
        freq_before = st->freq_before_mhz;
    }

    int cpus[256];
    int n_cpus = bench_env_collect_allowed_cpus(cpus, 256);

    if (n_cpus > 0) {
        pthread_t tids[256];
        bench_env_burner_t burners[256];
        int spawned = 0;
        for (int k = 0; k < n_cpus; k++) {
            burners[k].cpu = cpus[k];
            burners[k].deadline = deadline;
            burners[k].sink = 0;
            if (pthread_create(&tids[k], nullptr, bench_env_burner_fn,
                               &burners[k]) != 0) {
                break;
            }
            spawned++;
        }
        if (spawned < n_cpus) {
            bench_env_burn_until(&deadline);
        }
        for (int k = 0; k < spawned; k++) {
            pthread_join(tids[k], nullptr);
        }
    } else {
        bench_env_burn_until(&deadline);
    }

    int freq_after = -1;
    bench_env_read_cpuinfo_freq_range(nullptr, &freq_after);

    if (st != nullptr) {
        st->freq_before_mhz = freq_before;
        st->freq_after_mhz = freq_after;
        st->warmup_ms = ms;
    }
}

/**
 * @brief Print one aligned environment line to stdout.
 *
 * @details Matches the three-space banner indentation used by the harnesses:
 *          @code
 *             Environment: governor=schedutil freq=3200->3800/3800 MHz
 *                          load=0.10/0.20/0.15 warmup=500ms battery=no
 *          @endcode
 *          When the pre-warm frequency is unknown "freq=unknown" is
 *          printed; when the post-warm or maximum frequency is unknown the
 *          "->after/max" suffix is omitted; when getloadavg(3) fails the
 *          load averages are printed as "unknown" (negative sentinel).
 *
 * @param st Snapshot to report (must not be nullptr).
 */
static inline void bench_print_env_line(const bench_env_state_t *st) {
    const char *battery = st->on_battery ? "yes" : "no";
    char load[48];
    if (st->loadavg1 < 0.0 || st->loadavg5 < 0.0 || st->loadavg15 < 0.0) {
        snprintf(load, sizeof(load), "unknown");
    } else {
        snprintf(load, sizeof(load), "%.2f/%.2f/%.2f", st->loadavg1,
                 st->loadavg5, st->loadavg15);
    }
    if (st->freq_before_mhz < 0) {
        printf("   Environment: governor=%s freq=unknown "
               "load=%s warmup=%ums battery=%s\n",
               st->governor, load, st->warmup_ms, battery);
    } else if (st->freq_after_mhz < 0 || st->freq_max_mhz < 0) {
        printf("   Environment: governor=%s freq=%d "
               "load=%s warmup=%ums battery=%s\n",
               st->governor, st->freq_before_mhz, load, st->warmup_ms, battery);
    } else {
        printf("   Environment: governor=%s freq=%d->%d/%d MHz "
               "load=%s warmup=%ums battery=%s\n",
               st->governor, st->freq_before_mhz, st->freq_after_mhz,
               st->freq_max_mhz, load, st->warmup_ms, battery);
    }
}

/**
 * @brief One-call environment preparation: fingerprint, warm, and report.
 *
 * @details Reads the environment snapshot, burns the allowed CPUs for the
 *          configured warmup duration (RBIPC_BENCH_WARMUP_MS, default 500
 *          ms), prints the environment line, and optionally copies the final
 *          snapshot to @p out_state.
 *
 * @param out_state Optional destination for the post-warmup snapshot (may
 *                  be nullptr).
 */
/**
 * @brief Write the environment fingerprint as a top-level JSON object member.
 *
 * @details Emits the full BENCHMARKS.md §2.3 item 4 fingerprint (governor,
 *          frequencies before/after warmup and the maximum, effective warmup
 *          duration, load averages, battery state) as an "environment" object,
 *          including the enclosing braces and the trailing comma, so callers
 *          can insert it between two existing members of a JSON object.
 *          Field semantics match the inline metadata block of
 *          bench_librbipc_isolated; unavailable values are -1 / "unknown"
 *          per the bench_read_env_state() contract.
 *
 * @param fp Output stream positioned inside a JSON object (must not be
 *           nullptr); at least one member must follow the emitted block for
 *           the document to stay valid.
 * @param st Environment snapshot to serialize (must not be nullptr).
 */
static inline void bench_write_env_json(FILE *fp, const bench_env_state_t *st) {
    fprintf(fp, "  \"environment\": {\n");
    fprintf(fp, "    \"governor\": \"%s\",\n", st->governor);
    fprintf(fp, "    \"freq_before_mhz\": %d,\n", st->freq_before_mhz);
    fprintf(fp, "    \"freq_after_mhz\": %d,\n", st->freq_after_mhz);
    fprintf(fp, "    \"freq_max_mhz\": %d,\n", st->freq_max_mhz);
    fprintf(fp, "    \"warmup_ms\": %u,\n", st->warmup_ms);
    fprintf(fp, "    \"loadavg1\": %.2f,\n", st->loadavg1);
    fprintf(fp, "    \"loadavg5\": %.2f,\n", st->loadavg5);
    fprintf(fp, "    \"loadavg15\": %.2f,\n", st->loadavg15);
    fprintf(fp, "    \"on_battery\": %s\n", st->on_battery ? "true" : "false");
    fprintf(fp, "  },\n");
}

static inline void bench_prepare_environment(bench_env_state_t *out_state) {
    bench_env_state_t st;
    bench_read_env_state(&st);
    bench_warm_cpus(st.warmup_ms, &st);
    bench_print_env_line(&st);
    if (out_state != nullptr) {
        *out_state = st;
    }
}

#endif /* RBIPC_BENCH_COMMON_H */
