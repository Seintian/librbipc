# librbipc CI-matching multi-compiler build environment.
#
# This image mirrors the GitHub Actions `ubuntu-latest` toolchain (Ubuntu 24.04)
# with the full compiler matrix (GCC 12/13/14 and Clang 17/18/19) so you can
# reproduce CI builds, multi-standard sweeps, sanitizers, and static analysis
# locally. It deliberately runs as the invoking user (see scripts/docker_build.sh)
# so that build artifacts in build/, lib/ and bin/ are NOT owned by root.
#
# Build:
#   make docker-image
#
# Run (prefer Makefile targets or scripts/docker_build.sh):
#   make docker-matrix      # GCC 12/13/14 + Clang 17/18/19 x C99..C2y
#   make docker-musl        # Alpine Linux / musl libc x C99..C2y
#   make docker-cpp-compat  # C++20 extern "C" public header verification
#   make docker-asan        # ASan + UBSan
#   make docker-tsan        # TSan

FROM ubuntu:24.04

# Non-interactive apt to avoid debconf prompts.
ENV DEBIAN_FRONTEND=noninteractive

# Multi-compiler C99..C2y toolchain + analysis tools. g++ is installed solely
# for the optional `make docker-cpp-compat` extern "C" header verification
# target; the repository itself is strictly C-only.
RUN apt-get update && apt-get install -y --no-install-recommends \
        gcc \
        gcc-12 \
        gcc-13 \
        gcc-14 \
        g++ \
        clang \
        clang-17 \
        clang-18 \
        clang-19 \
        llvm \
        llvm-17 \
        llvm-18 \
        llvm-19 \
        make \
        pkg-config \
        clang-format \
        clang-tidy \
        valgrind \
        python3 \
        doxygen \
        util-linux \
    && rm -rf /var/lib/apt/lists/*

# The workspace is mounted at /work by scripts/docker_build.sh. No source is
# baked into the image so the same image works for any checkout.
WORKDIR /work

# Default command mirrors the CI "Build All Targets" step.
CMD ["make", "clean", "all"]
