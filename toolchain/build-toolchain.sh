#!/usr/bin/env bash
#
# build-toolchain.sh -- Build the BradypOS ARM cross toolchain.
#
# Builds binutils and GCC for target "arm-none-eabi" (bare-metal ARM EABI,
# default CPU Cortex-M0+ as used by the RP2040, freestanding/PIE code model)
# and installs them into PREFIX.  No newlib: BradypOS is freestanding and
# provides its own runtime environment.
#
# See README.md in this directory for a detailed explanation of every
# configure flag and for the validation history of this script.
#
# All settings can be overridden via environment variables, e.g.:
#
#   PREFIX="$HOME/bradypos-next" \
#   BINUTILS_VERSION=2.47 GCC_VERSION=16.2.0 \
#     ./build-toolchain.sh
#
# Host requirements:
#   - host C and C++ compilers (CC/CXX, default: cc/c++), make, bison,
#     flex, makeinfo (texinfo).  Note: building GCC <= 15 requires a host
#     C++ compiler that defaults to pre-C++20 mode, or an explicit
#     CXX="... -std=gnu++17" (the script adds this automatically when it
#     detects the problem; see build_gcc).
#   - GMP, MPFR and MPC development files, OR in-tree copies inside the
#     GCC source directory (gmp/, mpfr/, mpc/, optionally isl/) as
#     produced by GCC's contrib/download_prerequisites.  In-tree copies
#     are detected in the *source* directory and built inside the build
#     directory (VPATH build), so the source tree is never modified.
#   - curl or wget plus network access, only if the sources have to be
#     downloaded (set ALLOW_DOWNLOAD=0 to forbid this)
#
set -euo pipefail

# ---------------------------------------------------------------------------
# Configuration (override via environment)
# ---------------------------------------------------------------------------
BINUTILS_VERSION="${BINUTILS_VERSION:-2.45}"
GCC_VERSION="${GCC_VERSION:-15.2.0}"
TARGET="${TARGET:-arm-none-eabi}"
CPU="${CPU:-cortex-m0plus}"
PREFIX="${PREFIX:-${HOME}/bradypos}"
SRC_DIR="${SRC_DIR:-${HOME}/src}"                  # source trees / tarballs
BUILD_DIR="${BUILD_DIR:-${HOME}/bradypos-build}"   # out-of-tree build dirs
JOBS="${JOBS:-6}"
ALLOW_DOWNLOAD="${ALLOW_DOWNLOAD:-1}"

BINUTILS_URL="https://ftp.gnu.org/gnu/binutils/binutils-${BINUTILS_VERSION}.tar.xz"
GCC_URL="https://ftp.gnu.org/gnu/gcc/gcc-${GCC_VERSION}/gcc-${GCC_VERSION}.tar.xz"

# --- binutils configure flags ----------------------------------------------
# Rationale (details in README.md):
#   --disable-nls        no message catalogs; the reference toolchain
#                        prefix has no share/locale either
#   --disable-gdb        gdb is built separately; the gdb that the
#                        reference binutils build installed broke when the
#                        host Python was upgraded (see README.md)
#   --disable-gdbserver  meaningless for bare-metal arm-none-eabi
#   --disable-sim        the simulator (arm-none-eabi-run) is not used by
#                        BradypOS; saves significant build time.  The
#                        reference prefix's sim artifacts date from an
#                        older binutils build, i.e. the reference
#                        binutils 2.45 build also had sim disabled.
#   --disable-gprofng    gprofng is a Linux profiler frontend, useless for
#                        bare-metal targets and requires libelf
#   --enable-gold        build the gold linker (and dwp, which lives in
#                        gold/ since binutils 2.45).  gold defaults to
#                        "no" in binutils 2.45, but the reference prefix
#                        contains arm-none-eabi-ld.gold and
#                        arm-none-eabi-dwp, so the reference build
#                        enabled it.  BradypOS links with the bfd ld.
# Append extra flags with BINUTILS_EXTRA_FLAGS, e.g.:
#   BINUTILS_EXTRA_FLAGS="--enable-install-libbfd"
BINUTILS_FLAGS=(
  --disable-nls
  --disable-gdb
  --disable-gdbserver
  --disable-sim
  --disable-gprofng
  --enable-gold
)
BINUTILS_EXTRA_FLAGS="${BINUTILS_EXTRA_FLAGS:-}"

# --- GCC configure flags ----------------------------------------------------
# These are EXACTLY the flags of the reference toolchain (binutils 2.45 +
# GCC 15.2.0) installed at /home/tibbe/bradypos, extracted from the
# "Configured with:" line of `arm-none-eabi-gcc -v` and parameterized by
# PREFIX/TARGET/CPU.  Do not change them casually: CFLAGS_FOR_TARGET makes
# libgcc use the same freestanding/PIE code model that BradypOS itself is
# compiled and linked with (see the pie_binary interface in CMakeLists.txt
# and the PIE linker script rom_app.ld).  Details in README.md.
GCC_CFLAGS_FOR_TARGET="-mcpu=${CPU} -mthumb -fvisibility=hidden -ffreestanding -fPIE -msingle-pic-base -mno-pic-data-is-text-relative -fomit-frame-pointer"
GCC_EXTRA_FLAGS="${GCC_EXTRA_FLAGS:-}"

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
log()  { printf '\n=== %s ===\n' "$*" >&2; }
die()  { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

# fetch_source <name> <version> <url>
# Sets FETCHED_SRC to the source directory and FETCHED_DID_EXTRACT to 1 if
# we downloaded/extracted it ourselves (0 if a pre-existing tree was used).
# Prefers an existing $SRC_DIR/<name>-<version> directory, then an existing
# tarball, then downloads the tarball.  Never modifies a pre-existing tree.
FETCHED_SRC=""
FETCHED_DID_EXTRACT=0
fetch_source() {
  local name="$1" version="$2" url="$3"
  local dir="${SRC_DIR}/${name}-${version}"
  local tarball="${SRC_DIR}/${name}-${version}.tar.xz"
  FETCHED_DID_EXTRACT=0
  if [[ -d "$dir" ]]; then
    log "Using existing source tree $dir"
    FETCHED_SRC="$dir"
    return
  fi
  if [[ ! -f "$tarball" ]]; then
    [[ "$ALLOW_DOWNLOAD" == "1" ]] \
      || die "No $dir and no $tarball; set ALLOW_DOWNLOAD=1 to download $url"
    log "Downloading $url"
    mkdir -p "$SRC_DIR"
    if command -v curl >/dev/null; then
      curl -fL "$url" -o "$tarball"
    else
      wget -O "$tarball" "$url"
    fi
  fi
  log "Extracting $tarball into $SRC_DIR"
  tar -C "$SRC_DIR" -xf "$tarball"
  [[ -d "$dir" ]] || die "Extraction did not produce $dir"
  FETCHED_SRC="$dir"
  FETCHED_DID_EXTRACT=1
}

# host_has_gmp_mpfr_mpc: true if the host compiler can build and link a
# program against the system GMP/MPFR/MPC.
host_has_gmp_mpfr_mpc() {
  printf '#include <gmp.h>\n#include <mpfr.h>\n#include <mpc.h>\nint main(void){return 0;}\n' \
    | "${CC:-cc}" -x c - -o /dev/null -lgmp -lmpfr -lmpc >/dev/null 2>&1
}

# ---------------------------------------------------------------------------
# binutils
# ---------------------------------------------------------------------------
build_binutils() {
  local src="$1"
  local build="${BUILD_DIR}/binutils-${BINUTILS_VERSION}"
  # shellcheck disable=SC2206 # intentional word splitting of extra flags
  local extra=( ${BINUTILS_EXTRA_FLAGS} )

  log "Configuring binutils ${BINUTILS_VERSION} (build dir: $build)"
  mkdir -p "$build"
  cd "$build"
  "$src/configure" \
    --prefix="$PREFIX" \
    --target="$TARGET" \
    "${BINUTILS_FLAGS[@]}" \
    "${extra[@]}"

  log "Building binutils ${BINUTILS_VERSION} with -j${JOBS}"
  make -j"$JOBS"

  log "Installing binutils ${BINUTILS_VERSION} into $PREFIX"
  make install
}

# host_cxx_defaults_to_cxx20: true if the default host C++ compiler
# (c++, g++ or clang++) compiles C++ in C++20 mode or later by default.
host_cxx_defaults_to_cxx20() {
  local cxx v
  for cxx in c++ g++ clang++; do
    command -v "$cxx" >/dev/null 2>&1 || continue
    v="$(printf '' | "$cxx" -dM -E -x c++ - 2>/dev/null | sed -n 's/^#define __cplusplus //p')"
    v="${v%L}"
    [[ -n "$v" ]] && (( v >= 202002 )) && return 0
    return 1
  done
  return 1
}

# ---------------------------------------------------------------------------
# GCC
# ---------------------------------------------------------------------------
build_gcc() {
  local src="$1" did_extract="$2"
  local build="${BUILD_DIR}/gcc-${GCC_VERSION}"
  # shellcheck disable=SC2206 # intentional word splitting of extra flags
  local extra=( ${GCC_EXTRA_FLAGS} )

  # GCC <= 15 cannot be built by a host C++ compiler that defaults to
  # C++20 or later: libcody's S2C() only accepts pre-C++20 u8"..."
  # literals of type const char[N], but in C++20 mode they have type
  # const char8_t[N] (fixed upstream in GCC 16).  The libcody subdir
  # configure tries to add -std=c++11 itself, but the toplevel make
  # overrides CXX when recursing, so the flag is lost.  Pin the host
  # C++ standard to gnu++17 unless the user selected CXX explicitly.
  local gcc_major="${GCC_VERSION%%.*}"
  if [[ -z "${CXX:-}" && "$gcc_major" =~ ^[0-9]+$ ]] && (( gcc_major <= 15 )) \
     && host_cxx_defaults_to_cxx20; then
    log "Host C++ compiler defaults to C++20 or later; GCC ${GCC_VERSION} needs pre-C++20 semantics in libcody."
    log "Pinning host CXX to 'c++ -std=gnu++17' for this build (set CXX explicitly to override)."
    export CXX="c++ -std=gnu++17"
  fi

  # The GCC build needs GMP/MPFR/MPC on the host.  Prefer in-tree copies
  # inside the source directory (built VPATH-style inside the build dir,
  # so the source tree stays untouched); fall back to system libraries;
  # if we extracted the sources ourselves we may fetch them with
  # contrib/download_prerequisites.
  if [[ -d "$src/gmp" && -d "$src/mpfr" && -d "$src/mpc" ]]; then
    log "Using in-tree GMP/MPFR/MPC from $src (built inside $build)"
  elif host_has_gmp_mpfr_mpc; then
    log "Using system GMP/MPFR/MPC"
  elif [[ "$did_extract" == "1" && "$ALLOW_DOWNLOAD" == "1" && -f "$src/contrib/download_prerequisites" ]]; then
    log "Fetching GMP/MPFR/MPC/isl into $src via contrib/download_prerequisites"
    ( cd "$src" && ./contrib/download_prerequisites )
  else
    die "GCC needs GMP/MPFR/MPC: install the host dev packages (e.g. libgmp-dev libmpfr-dev libmpc-dev) or place the sources in $src/{gmp,mpfr,mpc} (see GCC's contrib/download_prerequisites)"
  fi

  # The GCC build must find the just-installed target binutils (as, ld, ...)
  # in PATH.
  export PATH="${PREFIX}/bin:${PATH}"

  log "Configuring GCC ${GCC_VERSION} (build dir: $build)"
  mkdir -p "$build"
  cd "$build"
  "$src/configure" \
    --prefix="$PREFIX" \
    --target="$TARGET" \
    --with-cpu="$CPU" \
    --disable-multilib \
    --disable-nls \
    --without-headers \
    --disable-libssp \
    --enable-languages=c \
    "CFLAGS_FOR_TARGET=${GCC_CFLAGS_FOR_TARGET}" \
    "${extra[@]}"

  log "Building GCC ${GCC_VERSION} with -j${JOBS} (this takes a while)"
  make -j"$JOBS"

  log "Installing GCC ${GCC_VERSION} into $PREFIX"
  make install
}

# ---------------------------------------------------------------------------
# Smoke test: compile, link and inspect a freestanding PIE binary with the
# same code model BradypOS uses.
# ---------------------------------------------------------------------------
smoke_test() {
  local tmp
  tmp="$(mktemp -d)"

  cat >"$tmp/smoke.c" <<'EOF'
/* Freestanding PIE smoke test for the BradypOS toolchain. */
static int counter;
int *get_counter(void) { return &counter; }
void _start(void) {
  *get_counter() = 42;
  for (;;) { }
}
EOF

  log "Smoke test: compiling and linking a freestanding PIE binary"
  "${PREFIX}/bin/${TARGET}-gcc" \
    -mcpu="$CPU" -mthumb \
    -ffreestanding -fPIE -msingle-pic-base -mno-pic-data-is-text-relative \
    -fvisibility=hidden -fomit-frame-pointer \
    -nostdlib -nostartfiles \
    -c "$tmp/smoke.c" -o "$tmp/smoke.o"
  "${PREFIX}/bin/${TARGET}-gcc" \
    -mcpu="$CPU" -mthumb -nostdlib -nostartfiles \
    -Wl,-e,_start \
    "$tmp/smoke.o" -o "$tmp/smoke.elf" -lgcc
  "${PREFIX}/bin/${TARGET}-readelf" -h "$tmp/smoke.elf" | grep -E 'Class|Type|Machine'
  "${PREFIX}/bin/${TARGET}-size" "$tmp/smoke.elf"
  "${PREFIX}/bin/${TARGET}-objdump" -d "$tmp/smoke.elf" | tail -5
  rm -rf "$tmp"
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
main() {
  log "BradypOS toolchain build"
  log "  binutils ${BINUTILS_VERSION}, GCC ${GCC_VERSION}, target ${TARGET}, CPU ${CPU}"
  log "  prefix:    ${PREFIX}"
  log "  sources:   ${SRC_DIR}"
  log "  build dir: ${BUILD_DIR}"
  log "  jobs:      ${JOBS}"

  fetch_source binutils "$BINUTILS_VERSION" "$BINUTILS_URL"
  local binutils_src="$FETCHED_SRC"
  build_binutils "$binutils_src"

  fetch_source gcc "$GCC_VERSION" "$GCC_URL"
  local gcc_src="$FETCHED_SRC" gcc_did_extract="$FETCHED_DID_EXTRACT"
  build_gcc "$gcc_src" "$gcc_did_extract"

  smoke_test

  log "Done. Installed toolchain in ${PREFIX}:"
  "${PREFIX}/bin/${TARGET}-gcc" --version | head -1
  "${PREFIX}/bin/${TARGET}-ld" --version | head -1
  "${PREFIX}/bin/${TARGET}-gcc" -v 2>&1 | grep 'Configured with:' || true
  log "Add ${PREFIX}/bin to your PATH to use it."
}

main "$@"
