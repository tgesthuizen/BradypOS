cmake_minimum_required(VERSION 3.20)

project(
  newlib_bradypos
  LANGUAGES C ASM
  VERSION 0.1.0
)

# BradypOS support library for standard C (newlib) programs: crt0, the
# newlib syscall layer (terminal + VFS), and mmap/malloc via root's page
# allocator. See AGENTS.md, "Writing standard C programs".

# Overlay the BradypOS <sys/dirent.h> onto the newlib sysroot: newlib's
# generic sys/dirent.h is a deliberate #error stub (real dirent support
# comes from the libc/sys/<os> ports, which this build excludes), and
# BradypOS implements dirent itself on top of the VFS readdir operation
# (see syscalls.c). The overlay must land in the SYSROOT copy: programs
# and this library see the sysroot include directory first. This
# directory is processed after lib/newlib, so the sysroot already
# exists.
#
# Use configure_file(COPYONLY), NOT file(COPY): file(COPY) skips the
# copy when source and destination mtimes are equal (a quick check that
# assumes equal mtimes mean identical files), which is exactly the
# situation in a fresh checkout where all files share the checkout
# mtime -- the overlay would silently never apply there (CI caught
# this). configure_file compares content and also re-runs CMake when
# the header is edited.
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/include/sys/dirent.h
  ${NEWLIB_SYSROOT}/include/sys/dirent.h
  COPYONLY
)

# Stack size for standard C programs, in bytes. Must be a multiple of 512
# (see data.s for the layout contract with usr/root/exec.c). newlib's
# printf needs considerably more stack than the 512 bytes the native
# programs (bsh, pl011) use.
set(BRADYPOS_PROGRAM_STACK_SIZE 4096 CACHE STRING
  "Stack size in bytes for standard C (newlib) programs (multiple of 512)")

# crt0 + program data layout, linked explicitly into every standard
# program (as an object library, so the entry point and the __sp/__utcb
# symbols are always present).
add_library(
  newlib_bradypos_crt0
  OBJECT
  crt0.c
  data.S
)
target_compile_definitions(
  newlib_bradypos_crt0
  PRIVATE
  BRADYPOS_PROGRAM_STACK_SIZE=${BRADYPOS_PROGRAM_STACK_SIZE}
)

add_library(
  newlib_bradypos
  STATIC
  syscalls.c
  memory.c
  svc.c
  locale.c
  # Out-of-line definitions of the L4 syscall wrappers: the l4 headers
  # declare most functions `inline`, which at -O0 are not inlined, so the
  # definitions from lib/l4 are needed. They are compiled here directly
  # instead of linking the `l4` target so that libstring is NOT pulled
  # in -- newlib provides its own string/memory functions and linking
  # both would cause duplicate symbols.
  ${CMAKE_SOURCE_DIR}/lib/l4/bootinfo.c
  ${CMAKE_SOURCE_DIR}/lib/l4/ipc.c
  ${CMAKE_SOURCE_DIR}/lib/l4/schedule.c
  ${CMAKE_SOURCE_DIR}/lib/l4/space.c
  ${CMAKE_SOURCE_DIR}/lib/l4/thread.c
  ${CMAKE_SOURCE_DIR}/lib/l4/utcb.c
  # Page-granular allocator for the malloc regions (the same library
  # root's SRAM page allocator uses).
  ${CMAKE_SOURCE_DIR}/lib/buddy/linked_list_alloc.c
)

# Include order matters: the newlib sysroot comes first so that newlib's
# headers (errno.h, string.h, ...) win over BradypOS' freestanding ones
# (include/errno.h, lib/string) -- newlib programs must see newlib's
# headers consistently with how newlib itself was compiled.
target_include_directories(
  newlib_bradypos
  PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  PRIVATE
  ${NEWLIB_SYSROOT}/include
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/usr/root/include
  ${CMAKE_SOURCE_DIR}/lib/vfs/include
  ${CMAKE_SOURCE_DIR}/lib/buddy/include
)
target_include_directories(
  newlib_bradypos_crt0
  PRIVATE
  ${NEWLIB_SYSROOT}/include
)
