#!/bin/sh
# tests/run-integration-tests.sh
#
# Builds BradypOS with -DBRADYPOS_INTEGRATION_TESTS=ON (and the kernel
# semihosting disabled, as required by the emulator) and runs the
# userspace integration tests in the rp2040js emulator. Exits non-zero if
# any test fails, if the emulator times out, or if no emulator is
# available.
#
# Usage:
#   tests/run-integration-tests.sh [--build-only] [--no-build]
#
# Environment:
#   BUILD_DIR           build directory (default: <repo>/build-itests)
#   BUILD_TYPE          CMake build type (default: Debug)
#   EMULATOR_IMAGE      docker image providing node + rp2040js + tsx
#                       (default: rp2040js-emulator:1.4.4)
#   ITEST_TIMEOUT_MS    emulator wall-clock timeout (default: 180000)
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
BUILD_DIR=${BUILD_DIR:-"$REPO_ROOT/build-itests"}
BUILD_TYPE=${BUILD_TYPE:-Debug}
EMULATOR_IMAGE=${EMULATOR_IMAGE:-rp2040js-emulator:1.4.4}
ITEST_TIMEOUT_MS=${ITEST_TIMEOUT_MS:-180000}

DO_BUILD=1
DO_RUN=1
for arg in "$@"; do
  case "$arg" in
    --build-only) DO_RUN=0 ;;
    --no-build) DO_BUILD=0 ;;
    *)
      echo "unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

# Pick up the local toolchain if it is not on PATH yet.
if ! command -v arm-none-eabi-gcc >/dev/null 2>&1 && [ -d "$HOME/bradypos/bin" ]; then
  PATH="$HOME/bradypos/bin:$PATH"
  export PATH
fi

if [ "$DO_BUILD" -eq 1 ]; then
  echo "== Configuring (BUILD_DIR=$BUILD_DIR) =="
  # Prefer Ninja when available: the CI container image ships ninja-build
  # but no make, and the main CI workflow uses -G Ninja as well.
  # POSIX-safe (this script runs under /bin/sh): no arrays.
  CMAKE_GENERATOR=""
  if command -v ninja >/dev/null 2>&1; then
    CMAKE_GENERATOR="-G Ninja"
  fi
  cmake -S "$REPO_ROOT" -B "$BUILD_DIR" \
    $CMAKE_GENERATOR \
    -DCMAKE_TOOLCHAIN_FILE=arm-gcc.tc \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DBRADYPOS_KERN_SEMIHOSTING=OFF \
    -DBRADYPOS_INTEGRATION_TESTS=ON
  echo "== Building =="
  cmake --build "$BUILD_DIR" -j "$(nproc 2>/dev/null || echo 2)"
  echo "== Converting flash image to Intel HEX =="
  arm-none-eabi-objcopy -I binary -O ihex -B arm \
    --change-addresses 0x10000000 \
    "$BUILD_DIR/bradypos.bin" "$BUILD_DIR/bradypos.hex"
fi

[ "$DO_RUN" -eq 1 ] || exit 0

HEX="$BUILD_DIR/bradypos.hex"
MANIFEST="$BUILD_DIR/tests/itest-manifest.txt"
RUNNER="$SCRIPT_DIR/emulator/run-integration-tests.ts"

if [ ! -f "$HEX" ] || [ ! -f "$MANIFEST" ]; then
  echo "error: missing $HEX or $MANIFEST (run without --no-build first)" >&2
  exit 2
fi

echo "== Running integration tests in the rp2040js emulator =="

if [ -n "${ITEST_EMULATOR_CMD:-}" ]; then
  # shellcheck disable=SC2086
  $ITEST_EMULATOR_CMD "$RUNNER" \
    --image "$HEX" --manifest "$MANIFEST" --timeout-ms "$ITEST_TIMEOUT_MS"
elif command -v docker >/dev/null 2>&1; then
  docker run --rm \
    --entrypoint /workdir/rp2040js-1.4.4/node_modules/.bin/tsx \
    -v "$HEX:/workdir/bradypos.hex:ro" \
    -v "$MANIFEST:/workdir/itest-manifest.txt:ro" \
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
    --image "$HEX" --manifest "$MANIFEST" --timeout-ms "$ITEST_TIMEOUT_MS")
else
  echo "error: no emulator available." >&2
  echo "       Install docker (image $EMULATOR_IMAGE), or set" >&2
  echo "       ITEST_EMULATOR_CMD / RP2040JS_HOME + tsx for direct execution." >&2
  exit 2
fi
