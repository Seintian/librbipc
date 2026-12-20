ifeq ($(origin CC),default)
  CC = gcc
endif
CC ?= gcc

ifeq ($(findstring clang,$(CC)),clang)
  CLANG_SUFFIX := $(patsubst clang%,%,$(notdir $(CC)))
  ifeq ($(origin AR),default)
    AR := $(shell command -v llvm-ar$(CLANG_SUFFIX) 2>/dev/null || command -v llvm-ar 2>/dev/null || echo ar)
  endif
  AR ?= $(shell command -v llvm-ar$(CLANG_SUFFIX) 2>/dev/null || command -v llvm-ar 2>/dev/null || echo ar)
  ifeq ($(origin LTO_FLAGS),undefined)
    LTO_FLAGS := $(shell \
      if echo 'int rbipc_lto_probe(void){return 0;}' | $(CC) -flto -c -x c - -o /dev/null >/dev/null 2>&1; then \
        echo -flto; \
      fi)
  endif
else
  GCC_SUFFIX := $(patsubst gcc%,%,$(notdir $(CC)))
  ifeq ($(origin AR),default)
    AR := $(shell command -v gcc-ar$(GCC_SUFFIX) 2>/dev/null || command -v gcc-ar 2>/dev/null || echo ar)
  endif
  AR ?= $(shell command -v gcc-ar$(GCC_SUFFIX) 2>/dev/null || command -v gcc-ar 2>/dev/null || echo ar)
  ifeq ($(origin LTO_FLAGS),undefined)
    LTO_FLAGS := $(shell \
      for f in -flto=auto -flto; do \
        if echo 'int rbipc_lto_probe(void){return 0;}' | $(CC) $$f -c -x c - -o /dev/null >/dev/null 2>&1; then \
          echo $$f; break; \
        fi; \
      done)
  endif
endif

# Always prefer the latest ISO C standard supported by $(CC):
# C2y (working C26 draft) -> C23 -> C2x -> C17 -> C11 -> C99
ifeq ($(origin CSTD),undefined)
  CSTD := $(shell \
    for s in -std=c2y -std=c23 -std=c2x -std=c17 -std=c11 -std=c99; do \
      if echo '' | $(CC) $$s -E -x c - >/dev/null 2>&1; then echo $$s; break; fi; \
    done)
endif
ifeq ($(strip $(CSTD)),)
  $(error librbipc requires at least an ISO C99-capable compiler)
endif
MARCH ?= native
ARCH_FLAGS ?= $(if $(MARCH),-march=$(MARCH),)
# clang auto-promotes AVX10.1-256 to AVX10.1-512 on CPUs exposing the AVX10.1
# feature set and emits the informational -Winvalid-feature-combination
# diagnostic; -Werror escalates it into a build failure on such runners even
# though the compilation itself is correct (clang performs the promotion).
# Keep the warning visible but non-fatal, clang-only: GCC rejects the flag.
# Probe before applying: clang versions that predate the diagnostic (e.g. 17)
# fail '-Wno-error=invalid-feature-combination' with -Wunknown-warning-option,
# which -Werror escalates into a hard error — so the flag must only be passed
# to compilers that actually recognize the option.
CLANG_WFLAGS ?= $(if $(findstring clang,$(CC)),$(if $(shell printf 'int rbipc_clang_wflag_probe(void){return 0;}\n' | $(CC) -Werror -Wno-error=invalid-feature-combination -fsyntax-only -x c - >/dev/null 2>&1 && echo y),-Wno-error=invalid-feature-combination,),)

# Production security & reliability hardening flags (auto-probed per compiler/arch;
# skipped automatically in sanitizer/coverage builds that override CFLAGS).
ifeq ($(origin PROD_HARDEN_CFLAGS),undefined)
  PROD_HARDEN_CFLAGS := $(shell \
    out=""; \
    for f in -fstack-protector-strong -fstack-clash-protection -fcf-protection=full; do \
      if printf 'int rbipc_harden_probe(void){return 0;}\n' | $(CC) -O2 $$f -Werror -c -x c - -o /dev/null >/dev/null 2>&1; then \
        out="$$out $$f"; \
      fi; \
    done; \
    for lvl in 3 2; do \
      if printf '#include <string.h>\nint rbipc_fort_probe(char *p){return (int)strlen(p);}\n' | $(CC) -O2 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=$$lvl -Werror -c -x c - -o /dev/null >/dev/null 2>&1; then \
        out="$$out -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=$$lvl"; break; \
      fi; \
    done; \
    echo "$$out")
endif
ifeq ($(origin PROD_HARDEN_LDFLAGS),undefined)
  PROD_HARDEN_LDFLAGS := $(shell \
    if printf 'int main(void){return 0;}\n' | $(CC) -Wl,-z,relro,-z,now -Wl,-z,noexecstack -x c - -o /dev/null >/dev/null 2>&1; then \
      echo "-Wl,-z,relro,-z,now -Wl,-z,noexecstack"; \
    fi)
endif

INCLUDE_FLAGS = -Iinclude -Isrc -Isrc/abi -Isrc/core -Isrc/memory -Isrc/sync -Isrc/io -Isrc/ipc -Isrc/audit -Isrc/platform -Isrc/platform/cstd -Isrc/platform/arch -Isrc/platform/hw
COMMON_CFLAGS = $(CSTD) -Wall -Wextra -Wpedantic -Werror -O3 $(ARCH_FLAGS) $(CLANG_WFLAGS) $(LTO_FLAGS) $(PROD_HARDEN_CFLAGS) -fPIC -fvisibility=hidden $(INCLUDE_FLAGS) -pthread -D_GNU_SOURCE $(EXTRA_CFLAGS)
CFLAGS ?= $(COMMON_CFLAGS) -MMD -MP
# -lrt is unnecessary on glibc >= 2.17 (clock_gettime/shm_open are in libc);
# -lm is retained for the latency benchmarks/tests that use sqrt().
LDFLAGS ?= $(LTO_FLAGS) -pthread -lm

VERSION_MAJOR ?= 3
VERSION_MINOR ?= 2
VERSION_PATCH ?= 0
VERSION ?= $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_PATCH)

VERSION_SCRIPT ?= scripts/librbipc.sym
SO_LDFLAGS ?= $(LDFLAGS) $(PROD_HARDEN_LDFLAGS) -Wl,-soname,librbipc.so.$(VERSION_MAJOR) -Wl,--version-script=$(VERSION_SCRIPT)

PREFIX ?= /usr/local
EXEC_PREFIX ?= $(PREFIX)
LIBDIR_INSTALL ?= $(EXEC_PREFIX)/lib
INCLUDEDIR ?= $(PREFIX)/include
PKGCONFIGDIR ?= $(LIBDIR_INSTALL)/pkgconfig

SRCDIR = src
INCDIR = include
TESTDIR = tests
BENCHDIR = benchmarks
BUILDDIR = build
BINDIR = bin
LIBDIR = lib

SRCS = $(wildcard $(SRCDIR)/*/*.c $(SRCDIR)/*/*/*.c)
HDRS = $(wildcard $(SRCDIR)/*/*.h $(SRCDIR)/*/*/*.h)
OBJS = $(patsubst $(SRCDIR)/%.c, $(BUILDDIR)/%.o, $(SRCS))

STATIC_LIB = $(LIBDIR)/librbipc.a
SHARED_LIB = $(LIBDIR)/librbipc.so

TEST_SRCS = $(wildcard $(TESTDIR)/*/*.c)
TEST_BINS = $(patsubst $(TESTDIR)/%.c, $(BINDIR)/%, $(TEST_SRCS))
UNITY_DIR = $(TESTDIR)/vendor/unity
UNITY_OBJ = $(BUILDDIR)/vendor/unity.o
UNITY_LIB = $(BUILDDIR)/vendor/libunity.a

BENCH_SRCS = $(wildcard $(BENCHDIR)/*.c)
BENCH_BINS = $(patsubst $(BENCHDIR)/%.c, $(BINDIR)/%, $(BENCH_SRCS))

TOOLDIR = tools
TOOL_SRCS = $(wildcard $(TOOLDIR)/*.c)
TOOL_BINS = $(patsubst $(TOOLDIR)/%.c, $(BINDIR)/%, $(TOOL_SRCS))

.PHONY: all clean test test-python test-cstd-matrix test-abi-geometry bench bench-laptop bench-laptop-powersave bench-home-pc bench-env-check bench-env-prepare slurm-adr1 slurm-ladder monitor monitor-live coverage valgrind clang-tidy compile_commands docs tsan asan sanitize-all install uninstall format format-check docker-image docker-build docker-test docker-matrix docker-musl-image docker-musl docker-fedora-image docker-fedora docker-asan docker-tsan docker-clang-tidy docker-cpp-compat docker-shell qemu-image qemu-x86-avx512 qemu-arm64 qemu-arm64-128b version dist release changelog

all: $(STATIC_LIB) $(SHARED_LIB) librbipc.pc $(TEST_BINS) $(TOOL_BINS) compile_commands.json

$(BUILDDIR) $(BINDIR) $(LIBDIR):
	mkdir -p $@

$(BUILDDIR)/%.o: $(SRCDIR)/%.c $(INCDIR)/rbipc.h | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@


DEPS = $(OBJS:.o=.d)
-include $(DEPS)

$(STATIC_LIB): $(OBJS) | $(LIBDIR)
	$(AR) rcs $@ $^

$(SHARED_LIB): $(OBJS) $(VERSION_SCRIPT) | $(LIBDIR)
	$(CC) -shared $(CFLAGS) -o $@ $(OBJS) $(SO_LDFLAGS)
	ln -sf librbipc.so $(LIBDIR)/librbipc.so.$(VERSION_MAJOR)

$(UNITY_OBJ): $(UNITY_DIR)/unity.c $(UNITY_DIR)/unity.h $(UNITY_DIR)/unity_internals.h | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CSTD) -O2 $(ARCH_FLAGS) -fPIC $(UNITY_EXTRA_CFLAGS) -DUNITY_SUPPORT_64 -DUNITY_INCLUDE_DOUBLE -I$(UNITY_DIR) -c $< -o $@

$(UNITY_LIB): $(UNITY_OBJ)
	$(AR) rcs $@ $<

$(BINDIR)/%: $(TESTDIR)/%.c $(wildcard $(TESTDIR)/framework/*.h) $(UNITY_LIB) $(STATIC_LIB) | $(BINDIR)
	@mkdir -p $(dir $@)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -DUNITY_SUPPORT_64 -I$(UNITY_DIR) -I$(TESTDIR)/framework -I$(BENCHDIR) $< $(UNITY_LIB) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_architecture_suite: $(BENCHDIR)/bench_architecture_suite.c $(wildcard $(BENCHDIR)/architecture/*.c) $(wildcard $(BENCHDIR)/architecture/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -I$(BENCHDIR)/architecture $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_competitors: $(BENCHDIR)/bench_competitors.c $(wildcard $(BENCHDIR)/competitors/*.c) $(wildcard $(BENCHDIR)/competitors/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -I$(BENCHDIR)/competitors $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_idle_strategies: $(BENCHDIR)/bench_idle_strategies.c $(wildcard $(BENCHDIR)/idle/*.c) $(wildcard $(BENCHDIR)/idle/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -I$(BENCHDIR)/idle $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_suite: $(BENCHDIR)/bench_suite.c $(wildcard $(BENCHDIR)/suite/*.c) $(wildcard $(BENCHDIR)/suite/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -I$(BENCHDIR)/suite $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_deep_dive: $(BENCHDIR)/bench_deep_dive.c $(wildcard $(BENCHDIR)/deep_dive/*.c) $(wildcard $(BENCHDIR)/deep_dive/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -I$(BENCHDIR)/deep_dive $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/%: $(BENCHDIR)/%.c $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) $< $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/%: $(TOOLDIR)/%.c $(STATIC_LIB) | $(BINDIR)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) $< $(STATIC_LIB) $(LDFLAGS) -o $@

test: $(STATIC_LIB) $(TEST_BINS)
	@echo "=================================================="
	@echo "           Running Full Test Suite                "
	@echo "=================================================="
	@for t in $(TEST_BINS); do \
		echo "--> Running $$t ..."; \
		$(RUN_TEST) $$t || exit 1; \
		echo ""; \
	done
	@echo "=================================================="
	@echo "           All Tests Passed Successfully         "
	@echo "=================================================="

test-python:
	@python3 scripts/test_bench_helpers.py

test-cstd-matrix:
	@STDS="-std=c99 -std=c11 -std=c17"; \
	if echo '' | $(CC) -std=c23 -E -x c - >/dev/null 2>&1; then \
		STDS="$$STDS -std=c23"; \
	elif echo '' | $(CC) -std=c2x -E -x c - >/dev/null 2>&1; then \
		STDS="$$STDS -std=c2x"; \
	fi; \
	if echo '' | $(CC) -std=c2y -E -x c - >/dev/null 2>&1; then \
		STDS="$$STDS -std=c2y"; \
	fi; \
	for s in $$STDS; do \
		echo "=== Testing $(CC) $$s ==="; \
		$(MAKE) CC="$(CC)" CSTD="$$s" clean all test || exit 1; \
	done

test-abi-geometry:
	@for cl in 64U 128U; do \
		echo "=== Testing ABI v3 Geometry & False-Sharing (RBIPC_CACHE_LINE=$$cl) ==="; \
		$(MAKE) CC="$(CC)" EXTRA_CFLAGS="-DRBIPC_CACHE_LINE=$$cl" clean lib/librbipc.a bin/core/test_unit_abi_geometry || exit 1; \
		$(RUN_TEST) ./bin/core/test_unit_abi_geometry || exit 1; \
	done

bench: $(STATIC_LIB) $(BENCH_BINS)
	@echo "=================================================="
	@echo "           Running Benchmark Suite                "
	@echo "=================================================="
	@for b in $(BENCH_BINS); do \
		echo "--> Running $$b ..."; \
		$$b || exit 1; \
		echo ""; \
	done

bench-laptop: $(STATIC_LIB) $(BENCH_BINS)
	@echo "=================================================="
	@echo "      Running Benchmark Suite (Laptop Profile)    "
	@echo "=================================================="
	@for b in $(BENCH_BINS); do \
		echo "--> Running $$b ..."; \
		RBIPC_BENCH_PROFILE=laptop $$b || exit 1; \
		echo ""; \
	done

bench-laptop-powersave: $(STATIC_LIB) $(BENCH_BINS)
	@echo "=================================================="
	@echo " Running Benchmark Suite (Laptop Power-Save Mode) "
	@echo "=================================================="
	@for b in $(BENCH_BINS); do \
		echo "--> Running $$b ..."; \
		RBIPC_BENCH_PROFILE=laptop_powersave $$b || exit 1; \
		echo ""; \
	done

bench-home-pc: $(STATIC_LIB) $(BENCH_BINS)
	@echo "=================================================="
	@echo "    Running Benchmark Suite (Home PC Profile)     "
	@echo "=================================================="
	@for b in $(BENCH_BINS); do \
		echo "--> Running $$b ..."; \
		RBIPC_BENCH_PROFILE=home_pc $$b || exit 1; \
		echo ""; \
	done

# Benchmark environment determinism controller (scripts/bench_env.py):
# validates (check) or best-effort fixes (prepare) governor/power/load/frequency
# conditions so benchmarks stay 100% deterministic, controlled and reproducible.
bench-env-check:
	@python3 scripts/bench_env.py check

bench-env-prepare:
	@python3 scripts/bench_env.py prepare

# SLURM ADR-1 threading-study harness (ROADMAP 18.6; off-hours execution only).
# The cluster endpoint comes exclusively from the LIBRBIPC_SLURM_HOST
# environment variable — never embed or commit it anywhere in the repository.
slurm-adr1:
	@bash scripts/slurm/threads_adr1_collect.sh

# SLURM full-verification-ladder harness (AGENTS.md §2 cluster-primary policy).
# Runs the complete gate ladder (gcc/clang builds+tests, ASan, TSan,
# clang-tidy, format-check, ABI parity, docs) as parallel streams on one
# compute node. The cluster endpoint comes exclusively from the
# LIBRBIPC_SLURM_HOST environment variable — never embed or commit it.
slurm-ladder:
	@bash scripts/slurm/verify_ladder_collect.sh

RING ?= /rbipc_telemetry_demo
WATCH ?= 0

monitor: $(STATIC_LIB) $(TOOL_BINS)
	@SHM_FILE="/dev/shm/$$(echo '$(RING)' | sed 's|^/||')"; \
	if [ -e "$$SHM_FILE" ]; then \
		echo "Attaching telemetry monitor to active ring $(RING)..."; \
		if awk 'BEGIN { exit !($(WATCH) + 0 > 0) }'; then \
			$(BINDIR)/rbipc_stat $(RING) --watch $(WATCH) --slots; \
		else \
			$(BINDIR)/rbipc_stat $(RING) --slots; \
		fi; \
	else \
		echo "No active ring $(RING) detected. Launching realistic high-contention MPMC workload..."; \
		$(BINDIR)/rbipc_telemetry_stress $(RING) 2.5 > /dev/null 2>&1 & \
		STRESS_PID=$$!; \
		for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do \
			[ -e "$$SHM_FILE" ] && break; \
			sleep 0.05; \
		done; \
		$(BINDIR)/rbipc_stat $(RING) --slots; \
		wait $$STRESS_PID; \
	fi

monitor-live: $(STATIC_LIB) $(TOOL_BINS)
	@SHM_FILE="/dev/shm/$$(echo '$(RING)' | sed 's|^/||')"; \
	if [ ! -e "$$SHM_FILE" ]; then \
		echo "No active ring $(RING) detected. Launching 10s background stress workload..."; \
		$(BINDIR)/rbipc_telemetry_stress $(RING) 10.0 > /dev/null 2>&1 & \
		for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do \
			[ -e "$$SHM_FILE" ] && break; \
			sleep 0.05; \
		done; \
	fi; \
	$(BINDIR)/rbipc_stat $(RING) --watch 0.5 --slots

coverage:
	$(MAKE) clean
	$(MAKE) test \
		CFLAGS="$(CSTD) -Wall -Wextra -Wpedantic -Werror -O0 $(ARCH_FLAGS) -g --coverage -fPIC $(INCLUDE_FLAGS) -pthread -D_GNU_SOURCE $(EXTRA_CFLAGS)" \
		LDFLAGS="--coverage -pthread -lm"
	@echo "=================================================="
	@echo "           Generating Code Coverage Report        "
	@echo "=================================================="
	@rm -f *.gcov
	@for s in $(SRCS); do \
		gcov -b -l -o $$(dirname build/$${s#src/}) $$s > /dev/null; \
	done
	@python3 scripts/coverage_summary.py

valgrind: $(STATIC_LIB) $(BINDIR)/core/test_unit_lifecycle $(BINDIR)/io/test_io_basic $(BINDIR)/io/test_io_abort
	@if command -v valgrind > /dev/null 2>&1; then \
		echo "=================================================="; \
		echo "           Running Valgrind Memory Checks         "; \
		echo "=================================================="; \
		valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=1 $(BINDIR)/core/test_unit_lifecycle && \
		valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=1 $(BINDIR)/io/test_io_basic && \
		valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=1 $(BINDIR)/io/test_io_abort && \
		echo "Valgrind checks passed with 0 errors."; \
	else \
		echo "valgrind is not installed in the environment; install valgrind to run dynamic memory analysis." >&2; \
		exit 1; \
	fi

CLANG_TIDY ?= clang-tidy
CLANG_TIDY_JOBS ?= $(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)
CLANG_TIDY_SRCS ?= $(SRCS)

clang-tidy:
	@echo "=================================================="
	@echo "           Running Clang-Tidy Static Analysis     "
	@echo "=================================================="
	@printf '%s\n' $(CLANG_TIDY_SRCS) | xargs -P $(CLANG_TIDY_JOBS) -I{} $(CLANG_TIDY) --config-file=.clang-tidy {} -- $(CSTD) $(INCLUDE_FLAGS) -D_GNU_SOURCE
	@echo "Clang-Tidy analysis passed with 0 errors."

compile_commands.json: Makefile $(SRCS) $(TEST_SRCS) $(BENCH_SRCS) $(wildcard $(BENCHDIR)/*/*.c) $(TOOL_SRCS) $(wildcard $(UNITY_DIR)/*.c)
	@CSTD="$(CSTD)" CC="$(CC)" MARCH="$(MARCH)" python3 scripts/gen_compile_commands.py

compile_commands: compile_commands.json

docs: | $(BUILDDIR)
	@if command -v doxygen > /dev/null 2>&1; then \
		sed -e 's|@VERSION@|$(VERSION)|g' Doxyfile > $(BUILDDIR)/Doxyfile.generated && \
		doxygen $(BUILDDIR)/Doxyfile.generated && \
		python3 scripts/postprocess_docs.py; \
	else \
		echo "doxygen is not installed in the environment; install doxygen to generate HTML documentation." >&2; \
		exit 1; \
	fi

# Exhaustive development sanitizer profiles (auto-probed per compiler).
# Builds ALL library archives/shared objects, tools, benchmarks, Unity harness,
# and runs ALL tests with -fno-sanitize-recover=all (zero silent UB/races).
SAN_UBSAN_EXTRA = $(shell \
  out=""; \
  for f in -fsanitize=bounds-strict -fsanitize=implicit-conversion,nullability,local-bounds; do \
    if printf 'int main(void){return 0;}\n' | $(CC) -O1 $$f -x c - -o /dev/null >/dev/null 2>&1; then \
      out="$$out $$f"; \
    fi; \
  done; \
  echo "$$out")

# Probe whether -fsanitize=pointer-compare is compatible with -fsanitize=undefined
# (Clang's pointer-overflow check emits synthetic UINTPTR_MAX-N pointer comparisons
# that falsely trigger its own pointer-compare sanitizer at runtime; GCC is clean).
SAN_PTR_CMP = $(shell \
  if printf 'int main(void){char b[16]="kB";volatile int i=0;char *p=b+i;return !(p[0]==107&&p[1]==66&&p[2]==0);}\n' \
     | $(CC) -O1 -fsanitize=address,pointer-compare,undefined -x c - -o /tmp/rbipc_pcmp_$$$$ >/dev/null 2>&1 \
     && ASAN_OPTIONS=detect_invalid_pointer_pairs=2 /tmp/rbipc_pcmp_$$$$ >/dev/null 2>&1; then \
    echo ",pointer-compare"; \
  fi; \
  rm -f /tmp/rbipc_pcmp_$$$$)

SAN_UBSAN_BASE = -fsanitize=undefined,bounds,float-divide-by-zero,float-cast-overflow $(SAN_UBSAN_EXTRA) -fno-sanitize-recover=all -fno-omit-frame-pointer -fno-optimize-sibling-calls
SAN_ASAN_FLAGS = -fsanitize=address,pointer-subtract$(SAN_PTR_CMP) -fsanitize-address-use-after-scope $(SAN_UBSAN_BASE)
SAN_TSAN_FLAGS = -fsanitize=thread $(SAN_UBSAN_BASE)

tsan:
	$(MAKE) clean
	@SAN_FLAGS="$(SAN_TSAN_FLAGS)"; \
	echo "=== Development TSan+UBSan Build (CC=$(CC)): $$SAN_FLAGS ==="; \
	TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1" \
	UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
	$(MAKE) $(STATIC_LIB) $(SHARED_LIB) $(TOOL_BINS) $(BENCH_BINS) test \
		RUN_TEST="setarch $$(uname -m) -R" \
		UNITY_EXTRA_CFLAGS="$$SAN_FLAGS" \
		CFLAGS="$(CSTD) -Wall -Wextra -Wpedantic -Werror -O1 $(ARCH_FLAGS) $(CLANG_WFLAGS) -g $$SAN_FLAGS -fPIC -fvisibility=hidden $(INCLUDE_FLAGS) -pthread -D_GNU_SOURCE $(EXTRA_CFLAGS)" \
		LDFLAGS="$$SAN_FLAGS -pthread -lm"

asan:
	$(MAKE) clean
	@SAN_FLAGS="$(SAN_ASAN_FLAGS)"; \
	echo "=== Development ASan+LSan+UBSan Build (CC=$(CC)): $$SAN_FLAGS ==="; \
	ASAN_OPTIONS="detect_leaks=1:detect_stack_use_after_return=1:check_initialization_order=1:strict_init_order=1:detect_invalid_pointer_pairs=2:halt_on_error=1" \
	UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
	$(MAKE) $(STATIC_LIB) $(SHARED_LIB) $(TOOL_BINS) $(BENCH_BINS) test \
		UNITY_EXTRA_CFLAGS="$$SAN_FLAGS" \
		CFLAGS="$(CSTD) -Wall -Wextra -Wpedantic -Werror -O1 $(ARCH_FLAGS) $(CLANG_WFLAGS) -g $$SAN_FLAGS -fPIC -fvisibility=hidden $(INCLUDE_FLAGS) -pthread -D_GNU_SOURCE $(EXTRA_CFLAGS)" \
		LDFLAGS="$$SAN_FLAGS -pthread -lm"

sanitize-all: asan tsan

# Docker targets: run build/test inside the CI-matching image (ubuntu:24.04,
# gcc 13.3.0) as the invoking user. scripts/docker_build.sh maps the container
# uid/gid to the host user so build/, lib/ and bin/ artifacts are NOT left
# root-owned (the classic `docker run -v $PWD:/work` footgun).
DOCKER_IMAGE ?= librbipc-ci

docker-image:
	@docker build -t $(DOCKER_IMAGE) .

docker-build: docker-image
	@./scripts/docker_build.sh make clean all

docker-test: docker-image
	@./scripts/docker_build.sh make test

docker-matrix: docker-image
	@./scripts/docker_build.sh bash -c \
		'for cc in gcc-12 gcc-13 gcc-14 clang-17 clang-18 clang-19; do \
			if command -v "$$cc" >/dev/null 2>&1; then \
				echo "=================================================="; \
				echo "  Docker Compiler Matrix: $$cc"; \
				echo "=================================================="; \
				make CC="$$cc" test-cstd-matrix || exit 1; \
			fi; \
		done'

MUSL_DOCKER_IMAGE ?= librbipc-musl

docker-musl-image:
	@docker build -f Dockerfile.musl -t $(MUSL_DOCKER_IMAGE) .

docker-musl: docker-musl-image
	@RBIPC_DOCKER_IMAGE=$(MUSL_DOCKER_IMAGE) ./scripts/docker_build.sh bash -c \
		'make CC=gcc test-cstd-matrix && for s in -std=c99 -std=c11 -std=c17 -std=c23; do make CC=clang CSTD="$$s" clean test || exit 1; done'

FEDORA_DOCKER_IMAGE ?= librbipc-fedora

docker-fedora-image:
	@docker build -f Dockerfile.fedora -t $(FEDORA_DOCKER_IMAGE) .

docker-fedora: docker-fedora-image
	@RBIPC_DOCKER_IMAGE=$(FEDORA_DOCKER_IMAGE) ./scripts/docker_build.sh bash -c \
		'make CC=gcc test-cstd-matrix && for s in -std=c11 -std=c17 -std=c23 -std=c2y; do make CC=clang CSTD="$$s" clean test || exit 1; done'

docker-asan: docker-image
	@./scripts/docker_build.sh make asan

docker-tsan: docker-image
	@./scripts/docker_build.sh make tsan

docker-clang-tidy: docker-image
	@./scripts/docker_build.sh make clang-tidy

docker-cpp-compat: docker-image
	@./scripts/docker_build.sh bash -c 'set -e; make clean lib/librbipc.a LTO_FLAGS=; \
		for cc in gcc clang; do \
			printf "%s\n" "#include <stdatomic.h>" "#include \"rbipc.h\"" "#include \"rbipc_ipc.h\"" "#include \"rbipc_pubsub.h\"" "int main(void){ atomic_bool b = 0; rbipc_slot_t s; (void)b; (void)s; return 0; }" | $$cc -std=gnu99 -Wall -Wextra -Werror -Iinclude -fsyntax-only -x c -; \
		done; \
		for std in c++11 c++14 c++17 c++20 c++23; do \
			printf "%s\n" "#include \"rbipc.h\"" "#include \"rbipc_ipc.h\"" "#include \"rbipc_pubsub.h\"" "static_assert(sizeof(rbipc_slot_t) == RBIPC_CACHE_LINE, \"slot\");" "int main() { return 0; }" | g++ -std=$$std -Wall -Wextra -Wpedantic -Werror -Iinclude -fsyntax-only -x c++ -; \
		done; \
		printf "%s\n" "#include \"rbipc.h\"" "#include \"rbipc_ipc.h\"" "#include \"rbipc_pubsub.h\"" "#include <cassert>" "static_assert(sizeof(rbipc_slot_t) == RBIPC_CACHE_LINE);" "static_assert(sizeof(rbipc_shm_header_t) % RBIPC_CACHE_LINE == 0);" "int main() { rbipc_ring_t *r = nullptr; assert(rbipc_create(nullptr, 16, 64, &r) == RBIPC_OK && r != nullptr); const char msg[] = \"cpp-ok\"; assert(rbipc_write(r, msg, sizeof(msg)) == RBIPC_OK); char out[64] = {}; uint32_t len = 0; assert(rbipc_read(r, out, sizeof(out), &len) == RBIPC_OK && len == sizeof(msg)); rbipc_sub_t *s = nullptr; assert(rbipc_sub_create(r, &s) == RBIPC_OK && s != nullptr); rbipc_sub_destroy(s); assert(rbipc_detach(r) == RBIPC_OK); return 0; }" | g++ -std=c++20 -Wall -Wextra -Werror -Iinclude -x c++ - -x none lib/librbipc.a -pthread -lm -o /tmp/rbipc_cpp_compat && /tmp/rbipc_cpp_compat && rm -f /tmp/rbipc_cpp_compat && echo "[docker-cpp-compat] gnu99 namespace + C++11-C++23 extern \"C\" checks passed."'

docker-shell: docker-image
	@./scripts/docker_build.sh bash

# QEMU cross-architecture & ISA-emulation targets (AVX-512, WAITPKG, CLWB,
# PKU, ARM64 NEON/WFET, 128-byte cache-line geometry).
QEMU_DOCKER_IMAGE ?= librbipc-qemu

qemu-image:
	@docker build -f Dockerfile.qemu -t $(QEMU_DOCKER_IMAGE) .

qemu-x86-avx512: qemu-image
	@RBIPC_DOCKER_IMAGE=$(QEMU_DOCKER_IMAGE) ./scripts/docker_build.sh bash -c \
		'make clean all MARCH= && make test RUN_TEST="qemu-x86_64 -cpu max" MARCH='

qemu-arm64: qemu-image
	@RBIPC_DOCKER_IMAGE=$(QEMU_DOCKER_IMAGE) ./scripts/docker_build.sh bash -c \
		'make clean test CC=aarch64-linux-gnu-gcc AR=aarch64-linux-gnu-gcc-ar MARCH= RUN_TEST="qemu-aarch64 -L /usr/aarch64-linux-gnu"'

qemu-arm64-128b: qemu-image
	@RBIPC_DOCKER_IMAGE=$(QEMU_DOCKER_IMAGE) ./scripts/docker_build.sh bash -c \
		'make clean test CC=aarch64-linux-gnu-gcc AR=aarch64-linux-gnu-gcc-ar MARCH= EXTRA_CFLAGS="-DRBIPC_CACHE_LINE=128U" RUN_TEST="qemu-aarch64 -L /usr/aarch64-linux-gnu"'

librbipc.pc: librbipc.pc.in Makefile
	@echo "Generating pkg-config file from $<..."
	sed -e 's|@PREFIX@|$(PREFIX)|g' \
	    -e 's|@EXEC_PREFIX@|$(EXEC_PREFIX)|g' \
	    -e 's|@LIBDIR@|$(LIBDIR_INSTALL)|g' \
	    -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' \
	    -e 's|@VERSION@|$(VERSION)|g' \
	    $< > $@

install: $(STATIC_LIB) $(SHARED_LIB) librbipc.pc
	install -d $(DESTDIR)$(LIBDIR_INSTALL)
	install -m 644 $(STATIC_LIB) $(DESTDIR)$(LIBDIR_INSTALL)/
	install -m 755 $(SHARED_LIB) $(DESTDIR)$(LIBDIR_INSTALL)/librbipc.so.$(VERSION)
	ln -sf librbipc.so.$(VERSION) $(DESTDIR)$(LIBDIR_INSTALL)/librbipc.so.$(VERSION_MAJOR)
	ln -sf librbipc.so.$(VERSION_MAJOR) $(DESTDIR)$(LIBDIR_INSTALL)/librbipc.so
	install -d $(DESTDIR)$(INCLUDEDIR)
	install -m 644 $(INCDIR)/*.h $(DESTDIR)$(INCLUDEDIR)/
	install -d $(DESTDIR)$(PKGCONFIGDIR)
	install -m 644 librbipc.pc $(DESTDIR)$(PKGCONFIGDIR)/

uninstall:
	rm -f $(DESTDIR)$(LIBDIR_INSTALL)/librbipc.a
	rm -f $(DESTDIR)$(LIBDIR_INSTALL)/librbipc.so
	rm -f $(DESTDIR)$(LIBDIR_INSTALL)/librbipc.so.$(VERSION_MAJOR)
	rm -f $(DESTDIR)$(LIBDIR_INSTALL)/librbipc.so.$(VERSION)
	rm -f $(DESTDIR)$(INCLUDEDIR)/rbipc.h
	rm -f $(DESTDIR)$(INCLUDEDIR)/rbipc_ipc.h
	rm -f $(DESTDIR)$(INCLUDEDIR)/rbipc_pubsub.h
	rm -f $(DESTDIR)$(PKGCONFIGDIR)/librbipc.pc

CLANG_FORMAT ?= clang-format
FORMAT_FILES = $(SRCS) $(wildcard $(INCDIR)/*.h) $(HDRS) $(TEST_SRCS) $(wildcard $(TESTDIR)/framework/*.h) $(BENCH_SRCS) $(wildcard $(BENCHDIR)/*.h) $(wildcard $(BENCHDIR)/*/*.c) $(wildcard $(BENCHDIR)/*/*.h) $(TOOL_SRCS)

format:
	@if command -v $(CLANG_FORMAT) > /dev/null 2>&1; then \
		echo "Formatting source tree with $(CLANG_FORMAT)..."; \
		$(CLANG_FORMAT) -i $(FORMAT_FILES); \
		echo "Formatting completed successfully."; \
	else \
		echo "$(CLANG_FORMAT) not found; install clang-format to run automatic formatting." >&2; \
		exit 1; \
	fi

format-check:
	@if command -v $(CLANG_FORMAT) > /dev/null 2>&1; then \
		$(CLANG_FORMAT) --dry-run --Werror $(FORMAT_FILES) && \
		echo "Formatting check passed with 0 violations."; \
	else \
		echo "$(CLANG_FORMAT) not found; install clang-format to verify formatting." >&2; \
		exit 1; \
	fi

clean:
	rm -rf $(BUILDDIR) $(BINDIR) $(LIBDIR) compile_commands.json librbipc.pc *.gcda *.gcno *.gcov docs

# ---------------------------------------------------------------------------
# Release system
# ---------------------------------------------------------------------------
# VERSION is the single source of truth (default 3.0.0). The release targets
# build a source tarball, generate a changelog from conventional commits, and
# create a signed git tag. CI (.github/workflows/release.yml) turns a pushed
# v* tag into a GitHub Release with the tarball and SHA-256 checksums.

DIST_NAME = librbipc-$(VERSION)
DIST_DIR  = $(BUILDDIR)/$(DIST_NAME)
DIST_TAR  = $(DIST_NAME).tar.gz

# Files bundled into the source distribution tarball.
DIST_FILES = \
	Makefile \
	README.md \
	ARCHITECTURE.md \
	BENCHMARKS.md \
	PROFILING_ANALYSIS.md \
	CHANGELOG.md \
	ROADMAP.md \
	LICENSE \
	Doxyfile \
	Dockerfile \
	Dockerfile.qemu \
	Dockerfile.musl \
	Dockerfile.fedora \
	librbipc.pc.in \
	compile_flags.txt \
	.clang-format \
	.clang-tidy \
	.clangd \
	.editorconfig \
	$(INCDIR) \
	$(SRCDIR) \
	$(TESTDIR) \
	$(BENCHDIR) \
	$(TOOLDIR) \
	scripts \
	.github

version:
	@echo "$(VERSION)"

# Build a source distribution tarball (no build artifacts).
dist: $(DIST_TAR)

$(DIST_TAR): $(DIST_FILES)
	@echo "Building source distribution $(DIST_TAR) ..."
	@rm -rf $(DIST_DIR)
	@mkdir -p $(DIST_DIR)
	@for f in $(DIST_FILES); do \
		cp -r $$f $(DIST_DIR)/; \
	done
	@rm -rf $(DIST_DIR)/$(BUILDDIR) $(DIST_DIR)/$(BINDIR) $(DIST_DIR)/$(LIBDIR)
	@find $(DIST_DIR) \( -name '*.o' -o -name '*.d' -o -name '*.gcda' -o -name '*.gcno' -o -name '*.gcov' \) -delete
	@find $(DIST_DIR) -type d -name '__pycache__' -prune -exec rm -rf {} +
	@tar -czf $(DIST_TAR) -C $(BUILDDIR) $(DIST_NAME)
	@rm -rf $(DIST_DIR)
	@echo "Created $(DIST_TAR)"
	@sha256sum $(DIST_TAR)

# Print conventional-commit entries since the last tag without clobbering
# hand-curated CHANGELOG.md history.
changelog:
	@LAST_TAG=$$(git describe --tags --abbrev=0 2>/dev/null || echo ""); \
	if [ -n "$$LAST_TAG" ]; then \
		RANGE="$$LAST_TAG..HEAD"; \
	else \
		RANGE="HEAD"; \
	fi; \
	echo "## [Unreleased] ($$RANGE)"; \
	echo ""; \
	git log --pretty=format:'- %s' $$RANGE; \
	echo ""

# Verify the tree is clean, run the full test suite, and create a v$(VERSION) tag.
release: test
	@echo "=================================================="
	@echo "           Preparing Release v$(VERSION)          "
	@echo "=================================================="
	@if [ -n "$$(git status --porcelain)" ]; then \
		echo "ERROR: working tree is not clean. Commit or stash changes first."; \
		exit 1; \
	fi; \
	if git rev-parse "v$(VERSION)" >/dev/null 2>&1; then \
		echo "ERROR: tag v$(VERSION) already exists."; \
		exit 1; \
	fi; \
	git tag -a "v$(VERSION)" -m "librbipc v$(VERSION)"; \
	echo "Created annotated tag v$(VERSION). Push with: git push origin v$(VERSION)"
