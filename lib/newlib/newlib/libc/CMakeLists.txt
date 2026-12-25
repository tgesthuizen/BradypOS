# Curated newlib libc subset for BradypOS (cortex-m0plus).
#
# Built as a single static archive placed directly into the build-tree
# sysroot (sysroot/lib/libc.a). Each subdirectory appends its curated
# source list to this target.
#
# Subset choices (documented in AGENTS.md):
#   included: argz, ctype, errno, misc, posix, reent, search (minus ndbm/
#             hash), signal, ssp, stdio, stdlib (minus the malloc family --
#             BradypOS provides malloc in lib/newlib-bradypos on top of
#             mmap via root's page allocator), string, syscalls, time
#   excluded: locale (not needed: __HAVE_LOCALE_INFO__ is undefined, so
#             ctype uses _ctype_ directly), stdio64 (no 64-bit file
#             offsets), unix, iconv (not enabled), libc/sys/* (OS-specific
#             syscall ports -- BradypOS provides its own syscall layer),
#             libc/machine/arm (armv7/thumb2 assembly; the generic C
#             routines in libc/string are used for cortex-m0plus)
add_library(newlib_libc STATIC)

set_target_properties(
  newlib_libc
  PROPERTIES
  OUTPUT_NAME c
  ARCHIVE_OUTPUT_DIRECTORY ${NEWLIB_SYSROOT}/lib
)

# _LIBC: newlib's own sources are compiled with -D_LIBC in the autotools
# build (newlib/configure.host: newlib_cflags="-D_LIBC").
#
# NO_FLOATING_POINT: disable floating-point printf/scanf (%f & friends).
# Rationale: newlib's float printing pulls in dtoa and ultimately
# libgcc's divdf3/divsf3, which carry ABSOLUTE function-pointer tables in
# .rodata/.text. In a PIE those become dynamic relocations against
# read-only segments ("read-only segment has dynamic relocations"), and
# the BradypOS loader cannot apply them: read-only segments are mapped
# straight from the romfs image (lib/elf/elf.c), so root cannot write the
# relocated values. Float division is therefore unsupported on this
# platform (programs using it fail at link time with the ld error above);
# everything else -- integer I/O, float add/mul/compare -- works.
target_compile_definitions(
  newlib_libc
  PRIVATE
  _LIBC
  NO_FLOATING_POINT
)

target_include_directories(
  newlib_libc
  PRIVATE
  ${NEWLIB_SYSROOT}/include
  ${NEWLIB_GENERATED_PRIVATE}
)

set(LIBC_SUBMODULES
  argz
  ctype
  errno
  misc
  posix
  reent
  search
  signal
  ssp
  stdio
  stdlib
  string
  syscalls
  time
)

foreach(component ${LIBC_SUBMODULES})
  add_subdirectory(${component})
endforeach()
