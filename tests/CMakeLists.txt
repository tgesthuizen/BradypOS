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
  # build/dist/manifest.json for tools/mkdist.py). Test suites live in
  # /libexec/tests/ so the sequential driver can auto-discover them via
  # VFS readdir -- no hardcoded list needed.
  bradypos_register_dist_component(${name} libexec/tests)
endfunction()

# All test suites are always compiled, exactly like the regular programs
# in usr/. Which of them a distribution image contains -- and spawns via
# /etc/inittab -- is decided exclusively by the YAML specs in tests/dist/
# at image-assembly time via tools/mkdist.py (tests/dist/itest.yaml,
# tests/dist/payload.yaml, and mkdist --only-suite for single-suite
# images). NOTE: binary names must be at most 15 characters: the romfs
# driver (lib/romfs/romfs.c, romfs_file_info) reads only the first 16
# bytes of each filename (char name[16] in lib/romfs/include/romfs.h), so
# longer names cannot be opened and root silently skips their /etc/inittab
# spawn. tools/mkdist.py validates this limit for every spec.
set(ITEST_BINARIES
  itest_thread
  itest_ipc
  itest_alarm
  itest_payctl
  itest_pshint
  itest_pgrant
  itest_pctrl
  itest_presvd
  itest_pcomp
  itest_kthread
  itest_kipc
  itest_mpu
  itest_irq
  itest_shell
  itest_sdcard)
foreach(bin ${ITEST_BINARIES})
  add_itest_binary(${bin})
endforeach()

# Strict-spec migration: these two suites exercise
# ThreadControl/SpaceControl semantics directly, which L4 X.2 reserves
# for privileged threads (§2.4/§2.5). They therefore run as privileged
# mains inside root's own address space (spec p.7: threads of the
# initial boot-time AS are privileged); mkdist gives their inittab
# entries the `privload` action, and the sequential driver requests
# them via ROOT_PRIVLOAD (root honors that only from privload-started
# requesters). All other suites keep unprivileged mains (itest_mpu
# tests its own AS's enforcement, itest_payctl/itest_pgrant need an
# unprivileged sender for rights-intersection and grant-revocation
# semantics).
set_target_properties(itest_kthread itest_thread
  PROPERTIES PRIVILEGED_MAIN TRUE)

# libc-integration suite: a STANDARD C program built through
# bradypos_add_standard_program() (like usr/hello), NOT through
# add_itest_binary -- the native itest framework links the l4/libstring
# targets, whose symbols conflict with newlib's own. itest_libc emits the
# same UART reporting protocol via newlib printf (stdout line-buffered on
# a static buffer, so reporting needs no malloc). See the file header for
# which cases pass today and which fail at the known kernel grant-item
# gap. Image content comes from tests/dist/libc.yaml;
# tests/run-integration-tests.sh --libc stamps and runs it.
bradypos_add_standard_program(itest_libc DIST_DIR libexec/tests itest_libc.c)

# libyaml integration suite: a STANDARD C program (like itest_libc) that
# links the vendored libyaml (lib/libyaml, parser-only variant) and
# parses a boot configuration with the event-based API. See the header
# of itest_yaml.c and lib/libyaml/README.md. It needs:
#   * LIBS libyaml_parser: linked INSIDE the newlib rescan group so
#     libyaml's malloc/memcpy references resolve (see
#     cmake/BradyposProgram.cmake),
#   * the L4 headers (include/) for L4_system_clock (parse-time
#     measurement in systick ticks),
#   * BRADYPOS_PROGRAM_STACK_SIZE for the stack high-water measurement
#     (same definition the crt0 data.S gets),
#   * --wrap=malloc/free/realloc: the heap high-water accounting
#     wrappers in itest_yaml.c (only cross-object references are
#     wrapped, i.e. exactly libyaml's allocations; newlib-internal
#     _malloc_r calls are not).
# NB: sources must precede the LIBS keyword -- cmake_parse_arguments
# multi-value keywords consume every following argument.
bradypos_add_standard_program(
  itest_yaml itest_yaml.c DIST_DIR libexec/tests LIBS libyaml_parser)
target_include_directories(
  itest_yaml PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(
  itest_yaml PRIVATE BRADYPOS_PROGRAM_STACK_SIZE=${BRADYPOS_PROGRAM_STACK_SIZE})
target_link_options(
  itest_yaml PRIVATE -Wl,--wrap=malloc -Wl,--wrap=free -Wl,--wrap=realloc
    -Wl,--wrap=strdup)

# Sequential test driver: auto-discovers test binaries by listing
# /libexec/tests/ via the VFS (romfs) service, then spawns each one via
# ROOT_SPAWN, waits for ROOT_EXIT_NOTIFY, then spawns the next. Output
# goes through the term service (pl011) via IPC. This reduces the thread
# budget from sum-of-all-suites to driver + max-suite, allowing more
# tests per distribution image. The driver is a native program (like
# bsh) with its own crt0 and data.s -- it does NOT link the itest
# framework. Image content comes from tests/dist/sequential.yaml.
add_executable(
  itest_driver
  itest_driver.c
  data_driver.s
)
target_link_libraries(
  itest_driver
  PUBLIC
  l4
  libroot
  libstring
  libvfs
)
target_link_options(
  itest_driver
  PUBLIC
  -Wl,-E,-z,text,-z,common-page-size=512,-z,max-page-size=512
  -T ${BRADYPOS_USER_LINKER_SCRIPT}
  -Wl,--version-script,${BRADYPOS_USER_VERSION_SCRIPT}
  -pie
)
set_target_properties(
  itest_driver
  PROPERTIES
  OUTPUT_NAME itest_driver
  LINK_DEPENDS "${BRADYPOS_USER_LINKER_SCRIPT};${BRADYPOS_USER_VERSION_SCRIPT}"
  INIT_TASK spawn
  # The driver runs privileged (privload inittab action) so it may
  # delegate privileged spawns to the suites that need them (see
  # PRIVILEGED_MAIN below): root honors ROOT_PRIVLOAD requests only from
  # requesters it started via a privload itself.
  PRIVILEGED_MAIN TRUE
)
bradypos_register_dist_component(itest_driver bin)

# Note: itest_driver stays in /bin (it is spawned from /etc/inittab).
# Only the test suites it auto-discovers live in /libexec/tests/.
