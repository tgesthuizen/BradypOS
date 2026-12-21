cmake_minimum_required(VERSION 3.20)

project(BradypOS
  LANGUAGES C ASM
  VERSION 0.1.1
)

add_compile_options(
  -Wall
  -Wextra
)

set(BRADYPOS_TARGET_PLATFORM "rp2040" CACHE STRING "Platform to target")
set(BRADYPOS_ROM_APP_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/rom_app.ld")

option(
  BRADYPOS_KERN_SEMIHOSTING
  "Emit kernel debug output through ARM semihosting calls (bkpt 0xab). Disable when running on emulators that do not serve semihosting calls."
  ON
)

option(
  BRADYPOS_INTEGRATION_TESTS
  "Compile the userspace integration test binaries (tests/). Which of them a distribution image contains is selected by the YAML specs in tests/dist/ via tools/mkdist.py (e.g. tests/run-integration-tests.sh)."
  OFF
)

option(
  BRADYPOS_PAYLOAD_TESTS
  "Default the compiled integration test suites (BRADYPOS_ITEST_SUITES) to the IPC payload suites (tests/itest_p*.c) instead of the standard suites. Compilation only: image content comes from the YAML specs in tests/dist/ (tests/dist/payload.yaml for the payload distribution). The payload suites assert L4 X.2 spec behavior; on kernels that deviate from the spec several cases hang or fail by design (see tests/README.md)."
  OFF
)

if(BRADYPOS_PAYLOAD_TESTS)
  set(BRADYPOS_INTEGRATION_TESTS ON)
endif()

include(GNUInstallDirs)

# Component registry for YAML-driven distribution assembly (tools/mkdist.py);
# must be included before any component registers itself.
include(cmake/DistManifest.cmake)

# Helper for building standard C (newlib) programs
# (bradypos_add_standard_program); needs the dist manifest registry.
include(cmake/BradyposProgram.cmake)

# Custom link-group feature for standard C programs: the newlib archives
# and the BradypOS support library reference each other (libc's reent
# wrappers call the underscored syscalls in lib/newlib-bradypos;
# lib/newlib-bradypos calls memcpy & friends in libc), so the linker must
# rescan the group. The Generic system name (arm-gcc.tc) does not
# predefine CMake's RESCAN feature, but the GNU linker supports
# --start-group/--end-group, so define a custom feature with the same
# effect (used by cmake/BradyposProgram.cmake).
set(CMAKE_LINK_GROUP_USING_BRADYPOS_RESCAN "LINKER:--start-group"
  "LINKER:--end-group")
set(CMAKE_LINK_GROUP_USING_BRADYPOS_RESCAN_SUPPORTED TRUE)

set(BRADYPOS_INSTALL_LIBDIR ${CMAKE_INSTALL_LIBDIR})
set(BRADYPOS_INSTALL_BINDIR ${CMAKE_INSTALL_BINDIR})
set(BRADYPOS_INSTALL_INCLUDEDIR ${CMAKE_INSTALL_INCLUDEDIR})

set(
  CMAKE_MODULE_PATH
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/platform/${BRADYPOS_TARGET_PLATFORM}"
)

add_library(
  platform
  INTERFACE
)
link_libraries(platform)
include(Init)

add_subdirectory(boot)

add_library(l4_common INTERFACE)
target_include_directories(
  l4_common
  INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_library(pie_binary INTERFACE)
target_compile_options(
  pie_binary
  INTERFACE
  -ffreestanding
  -fPIE
  -msingle-pic-base
  -mno-pic-data-is-text-relative
  -fomit-frame-pointer
)
# Some libraries are compiled with `-ffunction-sections` as they
# contain a lot of inline definitions that are needed for correctness,
# but are sparsely used.
# Make sure we only link what we use by garbage collecting sections.
# BUG: The resulting binaries do not actually have the the functions
# in question removed.
# https://stackoverflow.com/questions/56283941/why-gcc-gc-sections-and-ffunction-sections-is-not-working-cmake-build
# indicates that this is because -Wl,--gc-sections is incompatible
# with dynamic executables, even if only a selected set of symbols is
# exported.
target_link_options(
  pie_binary
  INTERFACE
  -fvisibility=hidden
  -Wl,--gc-sections
)
link_libraries(pie_binary)

add_subdirectory(kern)
# lib/ before usr/: the standard-C program helper
# (cmake/BradyposProgram.cmake) used by usr/hello needs the newlib
# targets from lib/newlib and lib/newlib-bradypos to exist already.
add_subdirectory(lib)
add_subdirectory(usr)

if(BRADYPOS_INTEGRATION_TESTS)
  add_subdirectory(tests)
endif()

add_subdirectory(dist)
file(
  CREATE_LINK
  ${CMAKE_CURRENT_BINARY_DIR}/dist/bradypos.bin
  ${CMAKE_CURRENT_BINARY_DIR}/bradypos.bin
  SYMBOLIC
)
