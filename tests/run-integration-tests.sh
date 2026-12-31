#!/bin/sh
# tests/run-integration-tests.sh
#
# Builds BradypOS ONCE with the kernel semihosting disabled (required by
# the emulator) and ALL integration test suites compiled in, then stamps
# the distribution images from that single build with tools/mkdist.py and
# the YAML specs in tests/dist/ (no reconfiguration per mode), and runs
# them in the rp2040js emulator. Exits non-zero if any test fails, if the
# emulator times out, or if no emulator is available.
#
# Usage:
#   tests/run-integration-tests.sh [--build-only] [--no-build]
#                                  [--sequential] [--payload] [--libc]
#                                  [--standard] [--per-suite] [--mpu]
#                                  [--shell-e2e]
#
# Modes:
#   (default)   sequential driver distribution: a single driver binary
#               auto-discovers all test suites from /libexec/tests/ via
#               VFS readdir and runs them one at a time via ROOT_SPAWN.
#               Image stamped from tests/dist/sequential.yaml. Runs all
#               9 suites (~47 test cases) in a single emulator run.
#               This is the recommended mode for CI.
#   --sequential  Explicitly select the sequential driver mode (same as
#               the default).
#   --standard  Old concurrent model: standard integration suites
#               (itest_thread, itest_ipc, itest_alarm) spawned at boot
#               via /etc/inittab; image stamped from tests/dist/itest.yaml.
#               Limited to 3 suites by THREAD_MAX_COUNT=16.
#   --payload   IPC payload test distribution (tests/itest_p*.c, no
#               bsh/pl011/shterm); image stamped from
#               tests/dist/payload.yaml. Several payload cases hang or
#               fail on kernels that deviate from the L4 X.2 spec -- that
#               is the intended demonstration (see tests/README.md).
#   --libc      libc-integration suite (tests/itest_libc.c, a standard C
#               program built against newlib via
#               bradypos_add_standard_program); image stamped from
#               tests/dist/libc.yaml. All cases pass, including the
#               memory-allocation cases (the kernel delivers ROOT_ALLOC_MEM
#               grant items since the map/grant rework in
#               kern/syscall/ipc.c).
#   --mpu       MPU-enforcement distribution (sequential driver +
#               tests/itest_mpu.c); image stamped from tests/dist/mpu.yaml.
#               Requires an MPU-ENFORCING target: real RP2040 hardware or
#               rp2040js with tests/emulator/rp2040js-mpu.patch applied
#               (see tests/README.md). On the unpatched emulator the
#               itest_mpu fault cases FAIL by design (the kernel degrades
#               gracefully and no fault ever occurs), so this mode is not
#               part of the default CI run.
#   --shell-e2e Host-side end-to-end shell test on the DEFAULT
#               distribution (dist/default.yaml: bsh + pl011, no guest
#               test suites). The host runner
#               (tests/emulator/run-e2e-shell-test.ts) waits for the bsh
#               prompt, verifies the pl011 UARTIFLS/UARTIMSC register
#               configuration via emulator bus reads, then feeds a byte
#               into UART0 RX and waits for bsh to echo it (and to
#               execute the resulting command line). Catches the PL011
#               UARTIFLS/RTIM sporadic-input bug (fix: adec5e135) and
#               the bsh missing-echo bug (fix: d5e829c60). REQUIRES an
#               rp2040js with tests/emulator/rp2040js-uart-ifls-rtim.patch
#               applied (see tests/README.md); on a stock emulator the
#               uartifls register check FAILs because the emulator does
#               not model UARTIFLS. A guest test binary is deliberately
#               NOT used: with bsh running it would compete with bsh for
#               fed bytes.
#   --per-suite stamp and run each suite of the selected distribution in
#               a SEPARATE emulator run (mkdist --only-suite <suite>), so
#               a kernel hang in one suite cannot mask the others. Prints
#               a per-suite result line and an aggregate verdict; exit
#               code is the worst per-suite code (3 > 2 > 1 > 0).
#               Only meaningful with --standard/--payload/--libc (the
#               sequential driver already runs suites one at a time).
#
# All modes share ONE cmake build (default build dir build-itests): the
# configure step compiles every suite the specs can select, and image
# content is chosen at stamp time by the YAML spec + --only-suite.
#
# Environment:
#   BUILD_DIR           build directory (default: <repo>/build-itests)
#   BUILD_TYPE          CMake build type (default: Debug)
#   EMULATOR_IMAGE      docker image providing node + rp2040js + tsx
#                       (default: rp2040js-emulator:1.4.4)
#   ITEST_TIMEOUT_MS    emulator wall-clock timeout per run (default: 180000)
#   ITEST_EXPECTED_FAILURES
#                       path to the expected-failures file (default:
#                       tests/dist/expected-failures.txt). Lists known kernel
#                       conformance gaps whose failures are reported but do
#                       not turn the run red. Set to empty to disable.
#   ITEST_EMULATOR_CMD  command prefix used to run
#                       tests/emulator/run-integration-tests.ts instead of
#                       the default docker invocation (the runner arguments
#                       are appended). Use this for CI images that ship
#                       node + rp2040js directly.
#   RP2040JS_HOME       rp2040js checkout used by the runner when it is
#                       executed directly (default inside the runner:
#                       /workdir/rp2040js-1.4.4)

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
BUILD_TYPE=${BUILD_TYPE:-Debug}
EMULATOR_IMAGE=${EMULATOR_IMAGE:-rp2040js-emulator:1.4.4}
ITEST_TIMEOUT_MS=${ITEST_TIMEOUT_MS:-180000}
BUILD_DIR=${BUILD_DIR:-"$REPO_ROOT/build-itests"}

# All suites (standard + payload) are always compiled in the single
# shared build, exactly like the regular usr/ programs, so every image
# (standard, payload, per-suite) can be stamped from it via
# tools/mkdist.py without reconfiguring.

DO_BUILD=1
DO_RUN=1
PAYLOAD=0
LIBC=0
STANDARD=0
MPU=0
SHELL_E2E=0
PER_SUITE=0
for arg in "$@"; do
  case "$arg" in
    --build-only) DO_RUN=0 ;;
    --no-build) DO_BUILD=0 ;;
    --sequential) ;; # default, no-op
    --standard) STANDARD=1 ;;
    --payload) PAYLOAD=1 ;;
    --libc) LIBC=1 ;;
    --mpu) MPU=1 ;;
    --shell-e2e) SHELL_E2E=1 ;;
    --per-suite) PER_SUITE=1 ;;
    *)
      echo "unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

# Mutually exclusive distribution modes
_mode_count=$((PAYLOAD + LIBC + STANDARD + MPU + SHELL_E2E))
if [ "$_mode_count" -gt 1 ]; then
  echo "error: --payload, --libc, --standard, --mpu and --shell-e2e are mutually exclusive" >&2
  exit 2
fi

# --per-suite is incompatible with the sequential driver: mkdist
# --only-suite filters the suites: list, which would remove itest_driver
# from the image, leaving nothing to spawn the remaining suite. The --mpu
# image uses the same sequential driver, so it is excluded here too.
if [ "$PER_SUITE" -eq 1 ] && [ $((STANDARD + PAYLOAD + LIBC)) -eq 0 ]; then
  echo "error: --per-suite requires --standard, --payload or --libc" >&2
  echo "       (the sequential driver already runs suites one at a time)" >&2
  exit 2
fi

if [ "$PAYLOAD" -eq 1 ]; then
  SPEC="$SCRIPT_DIR/dist/payload.yaml"
  IMAGE_BASE="$BUILD_DIR/bradypos-payload"
elif [ "$LIBC" -eq 1 ]; then
  SPEC="$SCRIPT_DIR/dist/libc.yaml"
  IMAGE_BASE="$BUILD_DIR/bradypos-libc"
elif [ "$STANDARD" -eq 1 ]; then
  SPEC="$SCRIPT_DIR/dist/itest.yaml"
  IMAGE_BASE="$BUILD_DIR/bradypos-itest"
elif [ "$MPU" -eq 1 ]; then
  # MPU-enforcement image (sequential driver + itest_mpu). MUST be run on
  # an MPU-enforcing target: real hardware, or rp2040js with
  # tests/emulator/rp2040js-mpu.patch applied (see tests/README.md). On
  # the unpatched emulator the itest_mpu fault cases fail by design.
  SPEC="$SCRIPT_DIR/dist/mpu.yaml"
  IMAGE_BASE="$BUILD_DIR/bradypos-mpu"
elif [ "$SHELL_E2E" -eq 1 ]; then
  # Host-side end-to-end shell test on the DEFAULT distribution (bsh +
  # pl011, no guest suites). MUST be run on an rp2040js with
  # tests/emulator/rp2040js-uart-ifls-rtim.patch applied (see
  # tests/README.md): the runner verifies the pl011 UARTIFLS/UARTIMSC
  # configuration via emulator bus reads and feeds UART0 RX bytes from
  # the host, which only exercises the UARTIFLS/RTIM paths on the
  # patched emulator.
  SPEC="$REPO_ROOT/dist/default.yaml"
  IMAGE_BASE="$BUILD_DIR/bradypos-shell-e2e"
else
  # Default: sequential driver (auto-discovers all suites)
  SPEC="$SCRIPT_DIR/dist/sequential.yaml"
  IMAGE_BASE="$BUILD_DIR/bradypos-sequential"
fi

# Pick up the local toolchain if it is not on PATH yet.
if ! command -v arm-none-eabi-gcc >/dev/null 2>&1 && [ -d "$HOME/bradypos/bin" ]; then
  PATH="$HOME/bradypos/bin:$PATH"
  export PATH
fi

# Prefer Ninja when available: the CI container image ships ninja-build
# but no make, and the main CI workflow uses -G Ninja as well. Only pass
# -G for a FRESH build directory: for an existing one CMake keeps the
# generator from its cache (passing a different -G would error out).
# POSIX-safe (this script runs under /bin/sh): no arrays.
CMAKE_GENERATOR=""
if [ ! -f "$BUILD_DIR/CMakeCache.txt" ] && command -v ninja >/dev/null 2>&1; then
  CMAKE_GENERATOR="-G Ninja"
fi

MKDIST="$REPO_ROOT/tools/mkdist.py"

# Use ccache when available: transparently speeds up rebuilds both
# locally and in CI. CCACHE_DIR can be set by the caller (CI sets it to
# a cached directory); otherwise ccache uses its default (~/.ccache).
CCACHE_FLAGS=""
if command -v ccache >/dev/null 2>&1; then
  CCACHE_FLAGS="-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_ASM_COMPILER_LAUNCHER=ccache"
  ccache --zero-stats >/dev/null 2>&1 || true
fi

if [ "$DO_BUILD" -eq 1 ]; then
  echo "== Configuring (BUILD_DIR=$BUILD_DIR, all suites compiled) =="
  # shellcheck disable=SC2086
  cmake -S "$REPO_ROOT" -B "$BUILD_DIR" \
    $CMAKE_GENERATOR \
    -DCMAKE_TOOLCHAIN_FILE=arm-gcc.tc \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DBRADYPOS_KERN_SEMIHOSTING=OFF \
    $CCACHE_FLAGS
  echo "== Building =="
  cmake --build "$BUILD_DIR" -j "$(nproc 2>/dev/null || echo 2)"
  if command -v ccache >/dev/null 2>&1; then
    echo "== ccache stats =="
    ccache --show-stats
  fi
fi

if [ ! -f "$BUILD_DIR/dist/manifest.json" ]; then
  echo "error: missing $BUILD_DIR/dist/manifest.json (run without --no-build first)" >&2
  exit 2
fi

# stamp_image <spec> <output-base> [extra mkdist args...]
# Stamps <output-base>.bin (+ .hex) and <output-base>.suites (the suites
# contained in the image, for the emulator runner) from the shared build.
stamp_image() {
  spec=$1
  base=$2
  shift 2
  echo "== Stamping image: $base.bin (spec: $spec) =="
  python3 "$MKDIST" --build "$BUILD_DIR" --spec "$spec" \
    -o "$base.bin" --hex --emit-suite-manifest "$base.suites" "$@"
}

# run_emulator <hex> <manifest> -- runs the runner against one image.
# Returns the runner's exit code (0 pass, 1 test FAIL, 2 timeout/missing
# report, 3 emulator fault).
#
# The expected-failures file (tests/dist/expected-failures.txt) lists known
# kernel conformance gaps whose test failures are reported but do not turn
# the run red. Set ITEST_EXPECTED_FAILURES to override the path, or to an
# empty string to disable expected-failure handling entirely.
EXPECTED_FAILURES=${ITEST_EXPECTED_FAILURES:-"$SCRIPT_DIR/dist/expected-failures.txt"}

run_emulator() {
  HEX=$1
  MANIFEST=$2
  RUNNER="$SCRIPT_DIR/emulator/run-integration-tests.ts"
  ALLOW_FAILURES_ARG=""
  if [ -n "$EXPECTED_FAILURES" ] && [ -f "$EXPECTED_FAILURES" ]; then
    ALLOW_FAILURES_ARG="--allow-failures $EXPECTED_FAILURES"
  fi
  if [ -n "${ITEST_EMULATOR_CMD:-}" ]; then
    # shellcheck disable=SC2086
    $ITEST_EMULATOR_CMD "$RUNNER" \
      --image "$HEX" --manifest "$MANIFEST" --timeout-ms "$ITEST_TIMEOUT_MS" \
      $ALLOW_FAILURES_ARG
  elif command -v docker >/dev/null 2>&1; then
    DOCKER_ALLOW_FAILURES_ARG=""
    DOCKER_ALLOW_FAILURES_MOUNT=""
    if [ -n "$ALLOW_FAILURES_ARG" ]; then
      DOCKER_ALLOW_FAILURES_MOUNT="-v $EXPECTED_FAILURES:/workdir/expected-failures.txt:ro"
      DOCKER_ALLOW_FAILURES_ARG="--allow-failures /workdir/expected-failures.txt"
    fi
    # shellcheck disable=SC2086
    docker run --rm \
      --entrypoint /workdir/rp2040js-1.4.4/node_modules/.bin/tsx \
      -v "$HEX:/workdir/bradypos.hex:ro" \
      -v "$MANIFEST:/workdir/itest-manifest.txt:ro" \
      $DOCKER_ALLOW_FAILURES_MOUNT \
      -v "$SCRIPT_DIR/emulator:/workdir/itests:ro" \
      "$EMULATOR_IMAGE" \
      /workdir/itests/run-integration-tests.ts \
      --image /workdir/bradypos.hex \
      --manifest /workdir/itest-manifest.txt \
      --timeout-ms "$ITEST_TIMEOUT_MS" \
      $DOCKER_ALLOW_FAILURES_ARG
  elif command -v tsx >/dev/null 2>&1 && [ -n "${RP2040JS_HOME:-}" ]; then
    # tsx resolves tsconfig.json from the current working directory, and
    # rp2040js relies on its own tsconfig (target es2018) for correct
    # class-field emit semantics -- running from another directory makes
    # RP2040 construction fail. Run from the rp2040js checkout.
    # shellcheck disable=SC2086
    (cd "$RP2040JS_HOME" && RP2040JS_HOME="$RP2040JS_HOME" tsx "$RUNNER" \
      --image "$HEX" --manifest "$MANIFEST" --timeout-ms "$ITEST_TIMEOUT_MS" \
      $ALLOW_FAILURES_ARG)
  else
    echo "error: no emulator available." >&2
    echo "       Install docker (image $EMULATOR_IMAGE), or set" >&2
    echo "       ITEST_EMULATOR_CMD / RP2040JS_HOME + tsx for direct execution." >&2
    return 2
  fi
}

# run_shell_e2e <hex> -- runs the host-side e2e shell test runner
# (tests/emulator/run-e2e-shell-test.ts) against the default-distribution
# image. No manifest / expected-failures handling: every verdict is
# reported by the host runner itself. Returns the runner's exit code
# (0 pass, 1 test FAIL, 2 timeout/boot failure, 3 emulator fault).
#
# REQUIREMENT: the emulator must have
# tests/emulator/rp2040js-uart-ifls-rtim.patch applied (see
# tests/README.md), e.g. by pointing EMULATOR_IMAGE at a patched image
# or ITEST_EMULATOR_CMD / RP2040JS_HOME at a patched checkout.
run_shell_e2e() {
  HEX=$1
  RUNNER="$SCRIPT_DIR/emulator/run-e2e-shell-test.ts"
  if [ -n "${ITEST_EMULATOR_CMD:-}" ]; then
    # shellcheck disable=SC2086
    $ITEST_EMULATOR_CMD "$RUNNER" \
      --image "$HEX" --timeout-ms "$ITEST_TIMEOUT_MS"
  elif command -v docker >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    docker run --rm \
      --entrypoint /workdir/rp2040js-1.4.4/node_modules/.bin/tsx \
      -v "$HEX:/workdir/bradypos.hex:ro" \
      -v "$SCRIPT_DIR/emulator:/workdir/itests:ro" \
      "$EMULATOR_IMAGE" \
      /workdir/itests/run-e2e-shell-test.ts \
      --image /workdir/bradypos.hex \
      --timeout-ms "$ITEST_TIMEOUT_MS"
  elif command -v tsx >/dev/null 2>&1 && [ -n "${RP2040JS_HOME:-}" ]; then
    # tsx resolves tsconfig.json from the current working directory, and
    # rp2040js relies on its own tsconfig (target es2018) for correct
    # class-field emit semantics -- running from another directory makes
    # RP2040 construction fail. Run from the rp2040js checkout.
    # shellcheck disable=SC2086
    (cd "$RP2040JS_HOME" && RP2040JS_HOME="$RP2040JS_HOME" tsx "$RUNNER" \
      --image "$HEX" --timeout-ms "$ITEST_TIMEOUT_MS")
  else
    echo "error: no emulator available." >&2
    echo "       Install docker (image $EMULATOR_IMAGE), or set" >&2
    echo "       ITEST_EMULATOR_CMD / RP2040JS_HOME + tsx for direct execution." >&2
    return 2
  fi
}

# --- shell-e2e mode: host-driven test on the default distribution ------
# No guest suites exist in this image, so no suite manifest is stamped
# and the per-suite machinery does not apply.
if [ "$SHELL_E2E" -eq 1 ]; then
  echo "== Stamping image: $IMAGE_BASE.bin (spec: $SPEC) =="
  python3 "$MKDIST" --build "$BUILD_DIR" --spec "$SPEC" \
    -o "$IMAGE_BASE.bin" --hex

  [ "$DO_RUN" -eq 1 ] || exit 0

  echo "== Running host-side e2e shell test in the rp2040js emulator =="
  echo "   (requires rp2040js with tests/emulator/rp2040js-uart-ifls-rtim.patch applied)"
  if run_shell_e2e "$IMAGE_BASE.hex"; then
    rc=0
  else
    rc=$?
  fi
  exit "$rc"
fi

# Stamp the full image of the selected distribution (also yields the
# suite list for --per-suite).
stamp_image "$SPEC" "$IMAGE_BASE"

[ "$DO_RUN" -eq 1 ] || exit 0

if [ "$PER_SUITE" -eq 0 ]; then
  echo "== Running integration tests in the rp2040js emulator =="
  if run_emulator "$IMAGE_BASE.hex" "$IMAGE_BASE.suites"; then
    rc=0
  else
    rc=$?
  fi
  exit "$rc"
fi

# --- per-suite mode: one stamped image + emulator run per suite, for
# --- hang isolation ----------------------------------------------------------
# A kernel hang (e.g. the copy_payload infinite loop on grant/ctrl/reserved
# items) wedges the WHOLE machine (the kernel schedules cooperatively and
# copy_payload runs on the kernel thread), so suites that would run after
# the hanging one never report. Running each suite in its own image/run
# attributes every case precisely. The single-suite images are stamped
# from the SAME build via mkdist --only-suite; nothing is recompiled.

SUITES=$(grep -v '^[[:space:]]*$' "$IMAGE_BASE.suites" | tr '\n' ' ')
echo "== Per-suite runs: $SUITES=="

worst=0
for suite in $SUITES; do
  echo "== Suite: $suite =="
  stamp_image "$SPEC" "$BUILD_DIR/bradypos-$suite" --only-suite "$suite" >/dev/null
  if run_emulator "$BUILD_DIR/bradypos-$suite.hex" "$BUILD_DIR/bradypos-$suite.suites"; then
    rc=0
  else
    rc=$?
  fi
  echo "== Suite $suite: exit $rc =="
  # aggregate worst code: 3 (emulator fault) > 2 (timeout/missing) > 1 (FAIL) > 0
  if [ "$rc" -gt "$worst" ]; then
    worst=$rc
  fi
done

case "$worst" in
  0) echo "DISTRIBUTION RESULT: PASS (all per-suite runs passed)" ;;
  1) echo "DISTRIBUTION RESULT: FAIL (at least one suite reported failing cases)" ;;
  2) echo "DISTRIBUTION RESULT: FAIL (at least one suite did not report: hang, timeout or wedge)" ;;
  3) echo "DISTRIBUTION RESULT: FAIL (emulator fault in at least one suite run)" ;;
esac
exit "$worst"
