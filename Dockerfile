# syntax=docker/dockerfile:1
#
# BradypOS CI builder image (arm-none-eabi cross toolchain).
#
# The cross toolchain is BUILT FROM SOURCE with toolchain/build-toolchain.sh
# (binutils 2.47 + GCC 16.2.0 release tarballs -- the versions of the
# reference toolchain installed at ~/bradypos) instead of installing
# Debian's gcc-arm-none-eabi package. Rationale:
#
#   * Debian's libgcc still carries absolute function-pointer tables in
#     divdf3/divsf3 that become dynamic relocations against read-only
#     segments in BradypOS's PIE link ("read-only segment has dynamic
#     relocations"), which breaks linking any program that pulls in the
#     float-enabled newlib vfprintf (float printf/scanf). The reference
#     toolchain's libgcc has all R_ARM_ABS32 relocations in non-allocated
#     .debug_* sections, so the link succeeds.
#   * Building from source keeps CI on the same compiler generation as
#     the reference toolchain the OS is developed and flashed with,
#     instead of a distribution package that lags behind.
#
# Multi-stage build: the toolchain is compiled in the builder stage and
# only the install prefix is copied into the final image (no build trees,
# no source tarballs, no gdb -- CI only compiles and runs the rp2040js
# emulator, it never debugs).

FROM debian:stable AS toolchain-builder
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
       build-essential bison flex texinfo \
       libgmp-dev libmpfr-dev libmpc-dev \
       curl ca-certificates xz-utils \
    && apt-get clean
COPY toolchain/build-toolchain.sh /usr/local/bin/build-toolchain.sh
# Versions match the reference toolchain at ~/bradypos (see
# toolchain/README.md). No GDB_VERSION: CI never debugs. Sources are
# downloaded from ftp.gnu.org by the script (ALLOW_DOWNLOAD defaults to 1).
ARG TC_BINUTILS_VERSION=2.47
ARG TC_GCC_VERSION=16.2.0
ARG TC_JOBS=6
RUN PREFIX=/opt/bradypos \
    BINUTILS_VERSION="$TC_BINUTILS_VERSION" GCC_VERSION="$TC_GCC_VERSION" \
    SRC_DIR=/tmp/tc-src BUILD_DIR=/tmp/tc-build JOBS="$TC_JOBS" \
    bash /usr/local/bin/build-toolchain.sh \
    && rm -rf /tmp/tc-src /tmp/tc-build \
    && /opt/bradypos/bin/arm-none-eabi-gcc --version \
    && /opt/bradypos/bin/arm-none-eabi-ld --version

FROM debian:stable
# git + curl: the release workflow (release.yaml) runs git describe /
# git log inside the job container for release notes and calls the
# Gitea/GitHub API with curl to create the release and upload assets.
RUN apt-get update \
    && apt-get -y upgrade \
    && apt-get install -y --no-install-recommends cmake ninja-build genromfs nodejs npm wget ccache python3 python3-yaml \
       git curl ca-certificates \
       libgmp10 libmpfr6 libmpc3 \
    && apt-get clean

# Cross toolchain built in the builder stage (see the header comment).
# arm-gcc.tc locates the compiler via find_program(), so putting the
# prefix on PATH covers cmake, the ccache launcher and objcopy.
# libgmp10/libmpfr6/libmpc3 above are the runtime libraries cc1 links
# against (same host-library dependency as the reference toolchain).
COPY --from=toolchain-builder /opt/bradypos /opt/bradypos
ENV PATH="/opt/bradypos/bin:${PATH}"
# Smoke test: the cross compiler must actually compile for the RP2040.
RUN echo 'int main(void){return 0;}' | arm-none-eabi-gcc -xc - -c -o /tmp/smoke.o -mcpu=cortex-m0plus -mthumb \
    && rm /tmp/smoke.o \
    && arm-none-eabi-gcc --version

# ccache configuration: compressed cache, 2G max size. The CI workflows
# set CCACHE_DIR to a actions/cache-persisted directory; these defaults
# apply when CCACHE_DIR is not overridden.
RUN ccache --set-config=compression=true \
    && ccache --set-config=compression_level=6 \
    && ccache --set-config=max_size=2G \
    && ccache --version
# The Gitea k3s runner executes JavaScript actions (actions/checkout@v4,
# actions/upload-artifact@v4) inside the job container with `node`, so the
# image must provide a node runtime (node >= 20 for actions/checkout@v4).
# node/npm are also required to run the rp2040js emulator for integration
# tests in CI.
RUN node --version

# rp2040js emulator (wokwi) for running the BradypOS integration tests in
# CI. Pinned version; the integration test runner imports the TypeScript
# sources directly via tsx, so no build step is needed. Installed at
# /opt/rp2040js, which is the default RP2040JS_HOME of the CI workflow.
ARG RPJS_VER=1.4.4
RUN wget -O /tmp/rp2040js.tar.gz "https://github.com/wokwi/rp2040js/archive/refs/tags/v${RPJS_VER}.tar.gz" \
    && mkdir -p /opt/rp2040js \
    && tar -xzf /tmp/rp2040js.tar.gz -C /opt/rp2040js --strip-components=1 \
    && rm /tmp/rp2040js.tar.gz \
    && cd /opt/rp2040js \
    && npm install --ignore-scripts \
    && npm install -g tsx \
    && npm cache clean --force \
    && tsx --version

RUN useradd -ms /bin/bash agent
USER agent
WORKDIR /home/agent
