cmake_minimum_required(VERSION 3.20)

project(
  bradypos_integration_tests
  LANGUAGES C ASM
  VERSION 0.1.1
)

# Same user-space link setup as the programs in usr/ (those variables are
# set in usr/CMakeLists.txt, which is not visible from here).
set(BRADYPOS_USER_LINKER_SCRIPT ${BRADYPOS_ROM_APP_LINKER_SCRIPT})
set(BRADYPOS_USER_VERSION_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/../usr/version.ld)

# Small test framework shared by all integration test binaries: UART0
# reporting protocol, per-thread UTCB/stack management and child thread
# helpers. See framework/itest.h for the protocol and thread model.
add_library(
  itest_framework
  STATIC
  framework/itest.c
  framework/data.s
)
target_include_directories(
  itest_framework
  PUBLIC
  framework
)
target_link_libraries(
  itest_framework
  PUBLIC
  l4
  libstring
)

# Test binaries are ordinary userspace programs (like usr/bsh): PIE
# executables linked against rom_app.ld that root spawns via /etc/inittab.
function(add_itest_binary name)
  add_executable(
    ${name}
    ${name}.c
  )
  target_link_libraries(
    ${name}
    PUBLIC
    itest_framework
    l4
    libstring
  )
  target_link_options(
    ${name}
    PUBLIC
    -Wl,-E,-z,text,-z,common-page-size=512,-z,max-page-size=512
    -T ${BRADYPOS_USER_LINKER_SCRIPT}
    -Wl,--version-script,${BRADYPOS_USER_VERSION_SCRIPT}
    -pie
  )
  set_target_properties(
    ${name}
    PROPERTIES
    OUTPUT_NAME ${name}
    LINK_DEPENDS "${BRADYPOS_USER_LINKER_SCRIPT};${BRADYPOS_USER_VERSION_SCRIPT}"
    INIT_TASK spawn
  )
  # Register with the distribution manifest (dist/CMakeLists.txt emits
  # build/dist/manifest.json for tools/mkdist.py). Which suites a
  # distribution image contains is decided by the YAML specs in
  # tests/dist/, not here.
  bradypos_register_dist_component(${name} bin)
endfunction()

# Suite selection (COMPILATION only). Default: the standard integration
# suites, or the IPC payload suites when BRADYPOS_PAYLOAD_TESTS=ON. The
# cache variable BRADYPOS_ITEST_SUITES overrides the list entirely
# (semicolon-separated). Which of the compiled suites end up in an image
# -- and in /etc/inittab -- is decided by the YAML distribution specs
# (tests/dist/itest.yaml, tests/dist/payload.yaml) at image-assembly time
# via tools/mkdist.py, so tests/run-integration-tests.sh builds ALL suites
# it may need once and stamps per-suite images with mkdist --only-suite
# without reconfiguring. Always pass -D or -U for this variable explicitly
# when reconfiguring: a stale cache entry would otherwise persist.
if(BRADYPOS_PAYLOAD_TESTS)
  # NOTE: binary names must be at most 15 characters: the romfs driver
  # (lib/romfs/romfs.c, romfs_file_info) reads only the first 16 bytes of
  # each filename (char name[16] in lib/romfs/include/romfs.h), so longer
  # names cannot be opened and root silently skips their /etc/inittab spawn.
  # tools/mkdist.py validates this limit for every spec.
  set(_itest_default_suites
    itest_payctl
    itest_pshint
    itest_pgrant
    itest_pctrl
    itest_presvd
    itest_pcomp)
else()
  set(_itest_default_suites itest_thread itest_ipc itest_alarm)
endif()
set(BRADYPOS_ITEST_SUITES "${_itest_default_suites}" CACHE STRING
  "Semicolon-separated list of integration test suites to COMPILE (image content is selected by the YAML specs in tests/dist/ via tools/mkdist.py)")
set(ITEST_BINARIES ${BRADYPOS_ITEST_SUITES})
foreach(bin ${ITEST_BINARIES})
  add_itest_binary(${bin})
endforeach()
