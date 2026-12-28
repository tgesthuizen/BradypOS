# BradyposProgram.cmake -- helper for building standard C (newlib)
# programs on BradypOS.
#
# bradypos_add_standard_program(target [DIST_DIR dir] [LIBS lib...] sources...)
#
# Builds a standard C program against the pure-cmake newlib sysroot
# (lib/newlib) with the BradypOS program ABI:
#
#   * links the shared crt0 (lib/newlib-bradypos/crt0.c + data.s: the
#     _start ABI usr/root/exec.c sets up, __libc_init_array() before
#     main, exit path afterwards),
#   * links the newlib syscall layer (lib/newlib-bradypos: terminal I/O
#     on fds 0/1/2, VFS file I/O on the other fds, mmap/malloc via
#     root's page allocator),
#   * links any extra libraries named in LIBS (placed INSIDE the rescan
#     group, before newlib_bradypos, so their references to malloc &
#     friends resolve -- a plain target_link_libraries() call appends
#     after the group and would leave them undefined),
#   * links newlib libc/libm from the build-tree sysroot (headers from
#     sysroot/include),
#   * applies the exact standard userspace link recipe (rom_app.ld via
#     BRADYPOS_ROM_APP_LINKER_SCRIPT, usr/version.ld version script,
#     -pie, -Wl,-E,-z,text,-z,common-page-size=512,-z,max-page-size=512)
#     -- the same recipe tests/CMakeLists.txt add_itest_binary uses --
#     plus --undefined= for the block-memory functions so that LTO
#     links resolve references ltrans materializes late (see the
#     comment at the link options below),
#   * registers the component in the dist manifest
#     (cmake/DistManifest.cmake) so the program can ship in YAML
#     distributions via tools/mkdist.py.
#
# The program's stack size is BRADYPOS_PROGRAM_STACK_SIZE (cache
# variable, default 4096, multiple of 512).
#
# NOTE: standard programs must NOT link libstring (newlib provides its
# own string/memory functions -- duplicate symbols) and must not link
# the `l4` target for the same reason; the helper links everything
# needed.

function(bradypos_add_standard_program target)
  cmake_parse_arguments(PROG "" "DIST_DIR" "LIBS" ${ARGN})
  set(sources ${PROG_UNPARSED_ARGUMENTS})
  if(NOT DEFINED PROG_DIST_DIR)
    set(PROG_DIST_DIR "bin")
  endif()

  if(NOT TARGET newlib_bradypos_crt0 OR NOT TARGET newlib_bradypos OR
     NOT TARGET newlib_sysroot)
    message(FATAL_ERROR
      "bradypos_add_standard_program: the newlib build (lib/newlib, "
      "lib/newlib-bradypos) is not available; add_subdirectory(lib) "
      "must be processed first")
  endif()

  add_executable(${target} ${sources})

  # LINK_GROUP:BRADYPOS_RESCAN emits --start-group/--end-group around the
  # archives (feature defined in the top-level CMakeLists.txt): the
  # newlib archives and the BradypOS support library reference each
  # other, so the linker must rescan the group until it stabilizes.
  # newlib_sysroot only carries the sysroot include directories; the
  # archive targets are listed directly so they land inside the group.
  # Extra LIBS go first inside the group (see the header comment).
  set(_bradypos_group_libs newlib_bradypos newlib_libc newlib_libm)
  if(PROG_LIBS)
    list(PREPEND _bradypos_group_libs ${PROG_LIBS})
  endif()
  target_link_libraries(
    ${target}
    PRIVATE
    $<TARGET_OBJECTS:newlib_bradypos_crt0>
    newlib_sysroot
    "$<LINK_GROUP:BRADYPOS_RESCAN,${_bradypos_group_libs}>"
  )

  # Same link recipe as the native userspace programs (usr/*) and the
  # integration tests (tests/CMakeLists.txt add_itest_binary).
  #
  # LTO + fully static archives hazard: when a program is linked with
  # LTO (CMAKE_INTERPROCEDURAL_OPTIMIZATION=ON), GCC's ltrans codegen
  # materializes NEW references to memcpy/memset/memmove (block
  # copies and loop idioms lowered during whole-program optimization)
  # only AFTER ld has finished scanning the archives -- they show up as
  # undefined references from <artificial> ltrans objects and can never
  # be satisfied from libc.a.  (With a shared libc this is invisible:
  # late references resolve against the .so at runtime.  BradypOS links
  # everything statically, so the references die.  A second rescan
  # group does not help either: ltrans runs after all input
  # processing.)  --undefined=sym forces the archive member to be
  # pulled during the initial archive scan, so the symbol is already
  # defined when ltrans runs.  Without these flags the optimized LTO
  # CI configs fail to link standard programs with
  # "undefined reference to `memcpy'".
  #
  # The set is memcpy/memmove/memset -- the block copy/fill functions
  # GCC lowers to, and the only late references observed (locally and
  # in CI).  memcmp is deliberately NOT forced: --undefined roots the
  # member against --gc-sections, and forcing memcmp costs +152 B text
  # on programs that never compare memory (measured on usr/hello,
  # Debug).  memcpy/memmove/memset are already referenced by every
  # newlib program, so forcing them is free (verified byte-identical
  # binaries with and without the flags).  Should ltrans ever emit
  # another late reference, the linker names the symbol and it can be
  # added here.
  target_link_options(
    ${target}
    PRIVATE
    -Wl,--undefined=memcpy
    -Wl,--undefined=memmove
    -Wl,--undefined=memset
  )
  target_link_options(
    ${target}
    PRIVATE
    -Wl,-E,-z,text,-z,common-page-size=512,-z,max-page-size=512
    -T ${BRADYPOS_ROM_APP_LINKER_SCRIPT}
    -Wl,--version-script,${CMAKE_SOURCE_DIR}/usr/version.ld
    -pie
  )
  set_target_properties(
    ${target}
    PROPERTIES
    LINK_DEPENDS "${BRADYPOS_ROM_APP_LINKER_SCRIPT};${CMAKE_SOURCE_DIR}/usr/version.ld"
    INIT_TASK spawn
  )

  # Register with the distribution manifest so YAML specs
  # (dist/*.yaml, tests/dist/*.yaml) can ship the program via
  # tools/mkdist.py.
  bradypos_register_dist_component(${target} ${PROG_DIST_DIR})
endfunction()
