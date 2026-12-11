# The build image for CI (.circleci/continue.yml): Ubuntu with what
# firmware/build.sh needs from the host, the Zephyr SDK 1.0.1 with only its
# RISC-V toolchain, and gh for releases. Published on Docker Hub as
# willtm/blikachu-build, tagged by the first twelve hex digits of this file's
# SHA-256, and rebuilt only when it changes. The west workspace and the Python
# venv are not in it: CI caches them, keyed by firmware/west.yml.
FROM ubuntu:24.04
ARG TARGETARCH
ARG SDK_VERSION=1.0.1
ENV ZEPHYR_SDK_INSTALL_DIR=/opt/zephyr-sdk-1.0.1 \
    DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates curl wget git openssh-client xz-utils file build-essential \
        cmake ninja-build gperf ccache dfu-util device-tree-compiler \
        python3 python3-dev python3-venv python3-pip libmagic1 gh \
    && rm -rf /var/lib/apt/lists/* \
    && git config --system --add safe.directory '*'

# The minimal SDK and the riscv64-zephyr-elf toolchain, checked against
# sdk-ng's sha256.sum for v1.0.1.
RUN case "$TARGETARCH" in \
      amd64) host=linux-x86_64 \
             sdk_sha=ca9bc0ff66fafca1dac9d592a36d953cf16d096a9d09b1c0357f021cf9f6a7eb \
             gcc_sha=01750834c471fbdb335c1b8b8aee17010a1968938957db85640c366235771a38 ;; \
      arm64) host=linux-aarch64 \
             sdk_sha=d79c5bfc68e679488659bea289a4026e52a64f03338875c8c9c850fff13cee30 \
             gcc_sha=7000feff1cdcf872b88bb987696035aab0807b566e9a9842881438187df6e848 ;; \
      *) echo "unsupported TARGETARCH: $TARGETARCH" >&2; exit 1 ;; \
    esac \
    && url=https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v$SDK_VERSION \
    && curl -fsSL -o /tmp/sdk.tar.xz "$url/zephyr-sdk-${SDK_VERSION}_${host}_minimal.tar.xz" \
    && echo "$sdk_sha  /tmp/sdk.tar.xz" | sha256sum -c \
    && tar xf /tmp/sdk.tar.xz -C /opt \
    && curl -fsSL -o /tmp/gcc.tar.xz "$url/toolchain_gnu_${host}_riscv64-zephyr-elf.tar.xz" \
    && echo "$gcc_sha  /tmp/gcc.tar.xz" | sha256sum -c \
    && mkdir -p "$ZEPHYR_SDK_INSTALL_DIR/gnu" \
    && tar xf /tmp/gcc.tar.xz -C "$ZEPHYR_SDK_INSTALL_DIR/gnu" \
    && rm /tmp/sdk.tar.xz /tmp/gcc.tar.xz \
    && "$ZEPHYR_SDK_INSTALL_DIR/gnu/riscv64-zephyr-elf/bin/riscv64-zephyr-elf-gcc" --version | head -1
