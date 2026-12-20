#!/bin/sh
# tests/run-integration-tests.sh
#
# Builds BradypOS with the kernel semihosting disabled (required by the
# emulator) and runs the userspace integration tests in the rp2040js
# emulator. Exits non-zero if any test fails, if the emulator times out,
# or if no emulator is available.
#
# Usage:
#   tests/run-integration-tests.sh [--build-only] [--no-build]
#                                  [--payload] [--per-suite]
#
# Modes:
#   (default)   standard integration suites (itest_thread, itest_ipc,
#               itest_alarm); configures with -DBRADYPOS_INTEGRATION_TESTS=ON
#   --payload   IPC payload test distribution (tests/itest_p*.c); configures
#               with -DBRADYPOS_PAYLOAD_TESTS=ON (implies INTEGRATION_TESTS).
#               Several payload cases hang or fail on kernels that deviate
#               from the L4 X.2 spec — that is the intended demonstration
#               (see tests/README.md).
#   --per-suite build and run each suite in a SEPARATE emulator run
#               (single-suite image via -DBRADYPOS_ITEST_SUITES=<suite>), so
#               a kernel hang in one suite cannot mask the others. Prints a
#               per-suite result line and an aggregate verdict; exit code is
#               the worst per-suite code (3 > 2 > 1 > 0).
#
# Environment:
#   BUILD_DIR           build directory (default: <repo>/build-itests, or
#                       <repo>/build-payload with --payload)
#   BUILD_TYPE          CMake build type (default: Debug)
#   EMULATOR_IMAGE      docker image providing node + rp2040js + tsx
#                       (default: rp2040js-emulator:1.4.4)
#   ITEST_TIMEOUT_MS    emulator wall-clock timeout per run (default: 180000)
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

DO_BUILD=1
DO_RUN=1
PAYLOAD=0
PER_SUITE=0
for arg in "$@"; do
  case "$arg" in
    --build-only) DO_RUN=0 ;;
    --no-build) DO_BUILD=0 ;;
    --payload) PAYLOAD=1 ;;
    --per-suite) PER_SUITE=1 ;;
    *)
      echo "unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

if [ "$PAYLOAD" -eq 1 ]; then
  BUILD_DIR=${BUILD_DIR:-"$REPO_ROOT/build-payload"}
else
  BUILD_DIR=${BUILD_DIR:-"$REPO_ROOT/build-itests"}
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

# configure_build <extra cmake args...>
# Reconfigures BUILD_DIR. Always passes -U BRADYPOS_ITEST_SUITES unless the
# caller explicitly sets it, so a stale cache entry from a previous
# --per-suite run cannot leak into a normal run.
configure_build() {
  set -- "$@"
  # shellcheck disable=SC2086
  cmake -S "$REPO_ROOT" -B "$BUILD_DIR" \
    $CMAKE_GENERATOR \
    -DCMAKE_TOOLCHAIN_FILE=arm-gcc.tc \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DBRADYPOS_KERN_SEMIHOSTING=OFF \
    "$@"
}

build_and_convert() {
  echo "== Building =="
  cmake --build "$BUILD_DIR" -j "$(nproc 2>/dev/null || echo 2)"
  echo "== Converting flash image to Intel HEX =="
  arm-none-eabi-objcopy -I binary -O ihex -B arm \
    --change-addresses 0x10000000 \
    "$BUILD_DIR/bradypos.bin" "$BUILD_DIR/bradypos.hex"
}

# run_emulator <manifest> — runs the runner against the current hex image.
# Returns the runner's exit code (0 pass, 1 test FAIL, 2 timeout/missing
# report, 3 emulator fault).
run_emulator() {
  manifest=$1
  HEX="$BUILD_DIR/bradypos.hex"
  RUNNER="$SCRIPT_DIR/emulator/run-integration-tests.ts"
  if [ -n "${ITEST_EMULATOR_CMD:-}" ]; then
    # shellcheck disable=SC2086
    $ITEST_EMULATOR_CMD "$RUNNER" \
      --image "$HEX" --manifest "$manifest" --timeout-ms "$ITEST_TIMEOUT_MS"
  elif command -v docker >/dev/null 2>&1; then
    docker run --rm \
      --entrypoint /workdir/rp2040js-1.4.4/node_modules/.bin/tsx \
      -v "$HEX:/workdir/bradypos.hex:ro" \
      -v "$manifest:/workdir/itest-manifest.txt:ro" \
      -v "$SCRIPT_DIR/emulator:/workdir/itests:ro" \
      "$EMULATOR_IMAGE" \
      /workdir/itests/run-integration-tests.ts \
      --image /workdir/bradypos.hex \
      --manifest /workdir/itest-manifest.txt \
      --timeout-ms "$ITEST_TIMEOUT_MS"
  elif command -v tsx >/dev/null 2>&1 && [ -n "${RP2040JS_HOME:-}" ]; then
    # tsx resolves tsconfig.json from the current working directory, and
    # rp2040js relies on its own tsconfig (target es2018) for correct
    # class-field emit semantics -- running from another directory makes
    # RP2040 construction fail. Run from the rp2040js checkout.
    (cd "$RP2040JS_HOME" && RP2040JS_HOME="$RP2040JS_HOME" tsx "$RUNNER" \
      --image "$HEX" --manifest "$manifest" --timeout-ms "$ITEST_TIMEOUT_MS")
  else
    echo "error: no emulator available." >&2
    echo "       Install docker (image $EMULATOR_IMAGE), or set" >&2
    echo "       ITEST_EMULATOR_CMD / RP2040JS_HOME + tsx for direct execution." >&2
    return 2
  fi
}

if [ "$DO_BUILD" -eq 1 ]; then
  echo "== Configuring (BUILD_DIR=$BUILD_DIR, payload=$PAYLOAD) =="
  if [ "$PAYLOAD" -eq 1 ]; then
    configure_build -DBRADYPOS_PAYLOAD_TESTS=ON -U BRADYPOS_ITEST_SUITES
  else
    configure_build -DBRADYPOS_INTEGRATION_TESTS=ON -U BRADYPOS_ITEST_SUITES
  fi
  build_and_convert
fi

[ "$DO_RUN" -eq 1 ] || exit 0

HEX="$BUILD_DIR/bradypos.hex"
MANIFEST="$BUILD_DIR/tests/itest-manifest.txt"

if [ ! -f "$HEX" ] || [ ! -f "$MANIFEST" ]; then
  echo "error: missing $HEX or $MANIFEST (run without --no-build first)" >&2
  exit 2
fi

if [ "$PER_SUITE" -eq 0 ]; then
  echo "== Running integration tests in the rp2040js emulator =="
  if run_emulator "$MANIFEST"; then
    rc=0
  else
    rc=$?
  fi
  exit "$rc"
fi

# --- per-suite mode: one emulator run per suite, for hang isolation -------
# A kernel hang (e.g. the copy_payload infinite loop on grant/ctrl/reserved
# items) wedges the WHOLE machine (the kernel schedules cooperatively and
# copy_payload runs on the kernel thread), so suites that would run after
# the hanging one never report. Running each suite in its own image/run
# attributes every case precisely.

SUITES=$(grep -v '^[[:space:]]*$' "$MANIFEST" | tr '\n' ' ')
echo "== Per-suite runs: $SUITES=="

worst=0
for suite in $SUITES; do
  echo "== Suite: $suite =="
  # Reconfigure the same build dir for a single-suite image. Keep the
  # payload/standard mode of the outer invocation.
  if [ "$PAYLOAD" -eq 1 ]; then
    configure_build -DBRADYPOS_PAYLOAD_TESTS=ON "-DBRADYPOS_ITEST_SUITES=$suite"
  else
    configure_build -DBRADYPOS_INTEGRATION_TESTS=ON "-DBRADYPOS_ITEST_SUITES=$suite"
  fi
  build_and_convert >/dev/null
  SUITE_MANIFEST="$BUILD_DIR/tests/itest-manifest.txt"
  if run_emulator "$SUITE_MANIFEST"; then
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

# Restore the full default suite list in the cache so a later plain run of
# this build dir does not inherit the last single-suite configuration.
if [ "$PAYLOAD" -eq 1 ]; then
  configure_build -DBRADYPOS_PAYLOAD_TESTS=ON -U BRADYPOS_ITEST_SUITES >/dev/null
else
  configure_build -DBRADYPOS_INTEGRATION_TESTS=ON -U BRADYPOS_ITEST_SUITES >/dev/null
fi

case "$worst" in
  0) echo "DISTRIBUTION RESULT: PASS (all per-suite runs passed)" ;;
  1) echo "DISTRIBUTION RESULT: FAIL (at least one suite reported failing cases)" ;;
  2) echo "DISTRIBUTION RESULT: FAIL (at least one suite did not report: hang, timeout or wedge)" ;;
  3) echo "DISTRIBUTION RESULT: FAIL (emulator fault in at least one suite run)" ;;
esac
exit "$worst"
