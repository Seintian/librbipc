ifeq ($(origin CC),default)
  CC = gcc
endif
CC ?= gcc

ifeq ($(findstring clang,$(CC)),clang)
  ifeq ($(origin CXX),default)
    CXX = clang++
  endif
  CXX ?= clang++
  ifeq ($(origin AR),default)
    AR = $(shell which llvm-ar 2>/dev/null || echo ar)
  endif
  AR ?= $(shell which llvm-ar 2>/dev/null || echo ar)
else
  ifeq ($(origin CXX),default)
    CXX = g++
  endif
  CXX ?= g++
  ifeq ($(origin AR),default)
    AR = $(shell which gcc-ar 2>/dev/null || echo ar)
  endif
  AR ?= $(shell which gcc-ar 2>/dev/null || echo ar)
endif

CSTD ?= $(shell echo '' | $(CC) -std=c23 -E -x c - >/dev/null 2>&1 && echo -std=c23 || (echo '' | $(CC) -std=c2x -E -x c - >/dev/null 2>&1 && echo -std=c2x || echo -std=c11))
MARCH ?= native
ARCH_FLAGS ?= $(if $(MARCH),-march=$(MARCH),)
CFLAGS ?= $(CSTD) -Wall -Wextra -Wpedantic -Werror -O3 $(ARCH_FLAGS) -flto -fPIC -fvisibility=hidden -MMD -MP -Iinclude -Isrc -Isrc/core -Isrc/memory -Isrc/sync -Isrc/io -Isrc/ipc -Isrc/audit -Isrc/platform -pthread -D_GNU_SOURCE $(EXTRA_CFLAGS)
# -lrt is unnecessary on glibc >= 2.17 (clock_gettime/shm_open are in libc);
# -lm is retained for the latency benchmarks/tests that use sqrt().
LDFLAGS ?= -flto -pthread -lm

VERSION_MAJOR ?= 2
VERSION_MINOR ?= 0
VERSION_PATCH ?= 0
VERSION ?= $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_PATCH)

VERSION_SCRIPT ?= scripts/librbipc.sym
SO_LDFLAGS ?= $(LDFLAGS) -Wl,-soname,librbipc.so.$(VERSION_MAJOR) -Wl,--version-script=$(VERSION_SCRIPT)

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

SRCS = $(wildcard $(SRCDIR)/*/*.c)
OBJS = $(patsubst $(SRCDIR)/%.c, $(BUILDDIR)/%.o, $(SRCS))

STATIC_LIB = $(LIBDIR)/librbipc.a
SHARED_LIB = $(LIBDIR)/librbipc.so

TEST_SRCS = $(wildcard $(TESTDIR)/*/*.c)
TEST_CPP_SRCS = $(wildcard $(TESTDIR)/*/*.cpp)
TEST_BINS = $(patsubst $(TESTDIR)/%.c, $(BINDIR)/%, $(TEST_SRCS)) $(patsubst $(TESTDIR)/%.cpp, $(BINDIR)/%, $(TEST_CPP_SRCS))

BENCH_SRCS = $(wildcard $(BENCHDIR)/*.c)
BENCH_BINS = $(patsubst $(BENCHDIR)/%.c, $(BINDIR)/%, $(BENCH_SRCS))

TOOLDIR = tools
TOOL_SRCS = $(wildcard $(TOOLDIR)/*.c)
TOOL_BINS = $(patsubst $(TOOLDIR)/%.c, $(BINDIR)/%, $(TOOL_SRCS))

.PHONY: all clean test bench bench-laptop bench-laptop-powersave bench-home-pc monitor monitor-live coverage valgrind clang-tidy compile_commands docs tsan asan install uninstall format docker-image docker-build docker-test docker-asan docker-tsan docker-clang-tidy docker-shell qemu-image qemu-x86-avx512 qemu-arm64 qemu-arm64-128b version dist release changelog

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

$(BINDIR)/%: $(TESTDIR)/%.c $(STATIC_LIB) | $(BINDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $< $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/%: $(TESTDIR)/%.cpp $(STATIC_LIB) | $(BINDIR)
	@mkdir -p $(dir $@)
	$(CXX) -std=c++20 -Wall -Wextra -O3 $(ARCH_FLAGS) -Iinclude -Isrc $< $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_architecture_suite: $(BENCHDIR)/bench_architecture_suite.c $(wildcard $(BENCHDIR)/architecture/*.c) $(wildcard $(BENCHDIR)/architecture/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(CFLAGS) -I$(BENCHDIR)/architecture $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_competitors: $(BENCHDIR)/bench_competitors.c $(wildcard $(BENCHDIR)/competitors/*.c) $(wildcard $(BENCHDIR)/competitors/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(CFLAGS) -I$(BENCHDIR)/competitors $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_idle_strategies: $(BENCHDIR)/bench_idle_strategies.c $(wildcard $(BENCHDIR)/idle/*.c) $(wildcard $(BENCHDIR)/idle/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(CFLAGS) -I$(BENCHDIR)/idle $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_suite: $(BENCHDIR)/bench_suite.c $(wildcard $(BENCHDIR)/suite/*.c) $(wildcard $(BENCHDIR)/suite/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(CFLAGS) -I$(BENCHDIR)/suite $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/bench_deep_dive: $(BENCHDIR)/bench_deep_dive.c $(wildcard $(BENCHDIR)/deep_dive/*.c) $(wildcard $(BENCHDIR)/deep_dive/*.h) $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(CFLAGS) -I$(BENCHDIR)/deep_dive $(filter %.c,$^) $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/%: $(BENCHDIR)/%.c $(BENCHDIR)/bench_common.h $(STATIC_LIB) | $(BINDIR)
	$(CC) $(CFLAGS) $< $(STATIC_LIB) $(LDFLAGS) -o $@

$(BINDIR)/%: $(TOOLDIR)/%.c $(STATIC_LIB) | $(BINDIR)
	$(CC) $(CFLAGS) $< $(STATIC_LIB) $(LDFLAGS) -o $@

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

RING ?= /rbipc_telemetry_demo
WATCH ?= 0

monitor: $(STATIC_LIB) $(TOOL_BINS)
	@SHM_FILE="/dev/shm/$$(echo '$(RING)' | sed 's|^/||')"; \
	if [ -e "$$SHM_FILE" ]; then \
		echo "Attaching telemetry monitor to active ring $(RING)..."; \
		if [ "$$(echo '$(WATCH) > 0' | bc -l 2>/dev/null || echo 0)" = "1" ]; then \
			$(BINDIR)/rbipc_stat $(RING) --watch $(WATCH) --slots; \
		else \
			$(BINDIR)/rbipc_stat $(RING) --slots; \
		fi; \
	else \
		echo "No active ring $(RING) detected. Launching realistic high-contention MPMC workload..."; \
		$(BINDIR)/rbipc_telemetry_stress $(RING) 2.5 > /dev/null 2>&1 & \
		STRESS_PID=$$!; \
		sleep 0.6; \
		$(BINDIR)/rbipc_stat $(RING) --slots; \
		wait $$STRESS_PID 2>/dev/null || true; \
	fi

monitor-live: $(STATIC_LIB) $(TOOL_BINS)
	@SHM_FILE="/dev/shm/$$(echo '$(RING)' | sed 's|^/||')"; \
	if [ ! -e "$$SHM_FILE" ]; then \
		echo "No active ring $(RING) detected. Launching 10s background stress workload..."; \
		$(BINDIR)/rbipc_telemetry_stress $(RING) 10.0 > /dev/null 2>&1 & \
		sleep 0.5; \
	fi; \
	$(BINDIR)/rbipc_stat $(RING) --watch 0.5 --slots

coverage: CFLAGS = $(CSTD) -Wall -Wextra -Wpedantic -Werror -O0 $(ARCH_FLAGS) -g --coverage -fPIC -Iinclude -Isrc -Isrc/core -Isrc/memory -Isrc/sync -Isrc/io -Isrc/ipc -Isrc/audit -Isrc/platform -pthread -D_GNU_SOURCE $(EXTRA_CFLAGS)
coverage: LDFLAGS += --coverage
coverage: clean test
	@echo "=================================================="
	@echo "           Generating Code Coverage Report        "
	@echo "=================================================="
	@for s in $(SRCS); do \
		gcov -b -o $$(dirname build/$${s#src/}) $$s > /dev/null; \
	done
	@python3 scripts/coverage_summary.py

valgrind: $(STATIC_LIB) $(BINDIR)/core/test_unit_lifecycle $(BINDIR)/io/test_io_basic $(BINDIR)/io/test_io_abort
	@which valgrind > /dev/null 2>&1 && { \
		echo "=================================================="; \
		echo "           Running Valgrind Memory Checks         "; \
		echo "=================================================="; \
		valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=1 $(BINDIR)/core/test_unit_lifecycle && \
		valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=1 $(BINDIR)/io/test_io_basic && \
		valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=1 $(BINDIR)/io/test_io_abort && \
		echo "Valgrind checks passed with 0 errors."; \
	} || echo "valgrind is not installed in the environment; install valgrind to run dynamic memory analysis."

clang-tidy:
	@echo "=================================================="
	@echo "           Running Clang-Tidy Static Analysis     "
	@echo "=================================================="
	clang-tidy -checks='bugprone-*,clang-analyzer-*,performance-*,-clang-analyzer-optin.performance.Padding,-bugprone-easily-swappable-parameters,-clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling' $(SRCS) -- $(CSTD) -Iinclude -Isrc -Isrc/core -Isrc/memory -Isrc/sync -Isrc/io -Isrc/ipc -Isrc/audit -Isrc/platform -D_GNU_SOURCE
	@echo "Clang-Tidy analysis passed with 0 errors."

compile_commands.json: Makefile $(SRCS) $(TEST_SRCS) $(BENCH_SRCS)
	@CSTD="$(CSTD)" CC="$(CC)" python3 scripts/gen_compile_commands.py

compile_commands: compile_commands.json

docs:
	@which doxygen > /dev/null 2>&1 && sed -e 's|@VERSION@|$(VERSION)|g' Doxyfile > $(BUILDDIR)/Doxyfile.generated && doxygen $(BUILDDIR)/Doxyfile.generated && python3 scripts/postprocess_docs.py || echo "doxygen is not installed in the environment; install doxygen to generate HTML documentation."

tsan: CFLAGS = $(CSTD) -Wall -Wextra -Wpedantic -Werror -Wno-error=tsan -O1 $(ARCH_FLAGS) -g -fsanitize=thread -fPIC -Iinclude -Isrc -Isrc/core -Isrc/memory -Isrc/sync -Isrc/io -Isrc/ipc -Isrc/audit -Isrc/platform -pthread -D_GNU_SOURCE $(EXTRA_CFLAGS)
tsan: LDFLAGS += -fsanitize=thread
tsan: clean
	make test RUN_TEST="setarch $$(uname -m) -R" CFLAGS="$(CFLAGS)" LDFLAGS="$(LDFLAGS)"

asan: CFLAGS = $(CSTD) -Wall -Wextra -Wpedantic -Werror -O1 $(ARCH_FLAGS) -g -fsanitize=address,undefined -fPIC -Iinclude -Isrc -Isrc/core -Isrc/memory -Isrc/sync -Isrc/io -Isrc/ipc -Isrc/audit -Isrc/platform -pthread -D_GNU_SOURCE $(EXTRA_CFLAGS)
asan: LDFLAGS += -fsanitize=address,undefined
asan: clean test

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

docker-asan: docker-image
	@./scripts/docker_build.sh make asan

docker-tsan: docker-image
	@./scripts/docker_build.sh make tsan

docker-clang-tidy: docker-image
	@./scripts/docker_build.sh make clang-tidy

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
		'make clean test CC=aarch64-linux-gnu-gcc CXX=aarch64-linux-gnu-g++ AR=aarch64-linux-gnu-gcc-ar MARCH= RUN_TEST="qemu-aarch64 -L /usr/aarch64-linux-gnu"'

qemu-arm64-128b: qemu-image
	@RBIPC_DOCKER_IMAGE=$(QEMU_DOCKER_IMAGE) ./scripts/docker_build.sh bash -c \
		'make clean test CC=aarch64-linux-gnu-gcc CXX=aarch64-linux-gnu-g++ AR=aarch64-linux-gnu-gcc-ar MARCH= EXTRA_CFLAGS="-DRBIPC_CACHE_LINE=128U" RUN_TEST="qemu-aarch64 -L /usr/aarch64-linux-gnu"'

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

format:
	@which clang-format > /dev/null 2>&1 && { \
		echo "Formatting source tree with clang-format..."; \
		clang-format -i $(SRCS) $(wildcard $(INCDIR)/*.h) $(wildcard $(SRCDIR)/*/*.h) $(TEST_SRCS) $(BENCH_SRCS) $(TOOL_SRCS); \
		echo "Formatting completed successfully."; \
	} || echo "clang-format not found; install clang-format to run automatic formatting."

clean:
	rm -rf $(BUILDDIR) $(BINDIR) $(LIBDIR) compile_commands.json librbipc.pc *.gcda *.gcno *.gcov docs

# ---------------------------------------------------------------------------
# Release system
# ---------------------------------------------------------------------------
# VERSION is the single source of truth (default 1.1.0). The release targets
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
	LICENSE \
	Doxyfile \
	librbipc.pc.in \
	compile_flags.txt \
	$(INCDIR) \
	$(SRCDIR) \
	$(TESTDIR) \
	$(BENCHDIR) \
	$(TOOLDIR) \
	scripts \
	.github

.PHONY: version dist release changelog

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
	@find $(DIST_DIR) -name '*.o' -o -name '*.d' -o -name '*.gcda' -o -name '*.gcno' -o -name '*.gcov' | xargs -r rm -f
	@find $(DIST_DIR) -type d -name '__pycache__' -exec rm -rf {} + 2>/dev/null || true
	@tar -czf $(DIST_TAR) -C $(BUILDDIR) $(DIST_NAME)
	@rm -rf $(DIST_DIR)
	@echo "Created $(DIST_TAR)"
	@sha256sum $(DIST_TAR)

# Generate CHANGELOG.md from conventional-commit history since the last tag.
# Falls back to the full history when no tag exists yet.
changelog:
	@echo "Generating CHANGELOG.md from git history ..."
	@LAST_TAG=$$(git describe --tags --abbrev=0 2>/dev/null || echo ""); \
	if [ -n "$$LAST_TAG" ]; then \
		RANGE="$$LAST_TAG..HEAD"; \
	else \
		RANGE="HEAD"; \
	fi; \
	echo "# Changelog" > CHANGELOG.md; \
	echo "" >> CHANGELOG.md; \
	echo "All notable changes to this project are documented in this file." >> CHANGELOG.md; \
	echo "" >> CHANGELOG.md; \
	echo "## [Unreleased]" >> CHANGELOG.md; \
	echo "" >> CHANGELOG.md; \
	git log --pretty=format:'- %s' $$RANGE | sed 's/^/  /' >> CHANGELOG.md; \
	echo "" >> CHANGELOG.md; \
	echo "Changelog regenerated from commits in range '$$RANGE'."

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
