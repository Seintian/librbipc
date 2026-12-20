/**
 * @file test_bench_env.c
 * @brief Unit tests for the benchmark environment helpers
 *        (benchmarks/bench_common.h): state reading, JSON fingerprint
 *        emission, and the capture contract of bench_prepare_environment.
 *
 * @details Verifies the BENCHMARKS.md §2.3 item 4 contract: every harness
 *          dataset embeds the full environment fingerprint (governor,
 *          frequencies, warmup duration, load averages, battery state) as a
 *          parseable JSON "environment" object with the documented
 *          unavailable-value sentinels (-1 / "unknown").
 */

#include "bench_common.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_read_env_state_contract(void) {
    bench_env_state_t st;
    bench_read_env_state(&st);

    /* governor: never empty, "unknown" sentinel allowed */
    assert(st.governor[0] != '\0');
    assert(strlen(st.governor) < sizeof(st.governor));

    /* frequency fields: -1 sentinel or a plausible positive MHz value */
    assert(st.freq_before_mhz >= -1);
    assert(st.freq_after_mhz >= -1);
    assert(st.freq_max_mhz >= -1);
    if (st.freq_max_mhz > 0) {
        assert(st.freq_max_mhz >= 100 && st.freq_max_mhz <= 1000000);
    }

    /* load averages: non-negative */
    assert(st.loadavg1 >= 0.0);
    assert(st.loadavg5 >= 0.0);
    assert(st.loadavg15 >= 0.0);

    /* warmup: positive default or env override */
    assert(st.warmup_ms > 0);
}

static void test_write_env_json_fields(void) {
    bench_env_state_t st;
    bench_read_env_state(&st);

    FILE *fp = tmpfile();
    assert(fp != nullptr);

    /* Wrap the emitted block so the trailing comma is valid JSON. */
    fprintf(fp, "{\n");
    bench_write_env_json(fp, &st);
    fprintf(fp, "  \"trailing_member\": 1\n}\n");
    fflush(fp);

    char buf[1024];
    rewind(fp);
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    buf[n] = '\0';
    fclose(fp);

    /* Every §2.3 item 4 field must be present. */
    assert(strstr(buf, "\"environment\": {") != nullptr);
    assert(strstr(buf, "\"governor\": \"") != nullptr);
    assert(strstr(buf, "\"freq_before_mhz\": ") != nullptr);
    assert(strstr(buf, "\"freq_after_mhz\": ") != nullptr);
    assert(strstr(buf, "\"freq_max_mhz\": ") != nullptr);
    assert(strstr(buf, "\"warmup_ms\": ") != nullptr);
    assert(strstr(buf, "\"loadavg1\": ") != nullptr);
    assert(strstr(buf, "\"loadavg5\": ") != nullptr);
    assert(strstr(buf, "\"loadavg15\": ") != nullptr);
    assert(strstr(buf, "\"on_battery\": ") != nullptr);

    /* Serialized values must match the snapshot exactly. */
    char expect[128];
    snprintf(expect, sizeof(expect), "\"governor\": \"%s\"", st.governor);
    assert(strstr(buf, expect) != nullptr);
    snprintf(expect, sizeof(expect), "\"freq_max_mhz\": %d", st.freq_max_mhz);
    assert(strstr(buf, expect) != nullptr);
    snprintf(expect, sizeof(expect), "\"warmup_ms\": %u", st.warmup_ms);
    assert(strstr(buf, expect) != nullptr);
    snprintf(expect, sizeof(expect), "\"on_battery\": %s",
             st.on_battery ? "true" : "false");
    assert(strstr(buf, expect) != nullptr);

    /* Object braces balanced (the block opens and closes exactly once). */
    long opens = 0, closes = 0;
    for (const char *p = buf; *p; p++) {
        if (*p == '{') {
            opens++;
        } else if (*p == '}') {
            closes++;
        }
    }
    assert(opens == 2 && closes == 2);
}

static void test_prepare_environment_captures(void) {
    bench_env_state_t st;
    bench_prepare_environment(&st);

    /* Captured snapshot must satisfy the same contract as a direct read. */
    assert(st.governor[0] != '\0');
    assert(st.warmup_ms > 0);
    assert(st.loadavg1 >= 0.0);
}

int main(void) {
    test_read_env_state_contract();
    test_write_env_json_fields();
    test_prepare_environment_captures();
    printf("test_bench_env: all assertions passed\n");
    return 0;
}
