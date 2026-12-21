cmake_minimum_required(VERSION 3.20)

project(
  newlib
  LANGUAGES C
  VERSION 4.4.0
)

# Pure-CMake newlib build for BradypOS (cortex-m0plus / RP2040).
#
# There is NO autoconf/automake/configure anywhere in this build. The
# autotools build generates two headers that newlib cannot compile
# without:
#
#   * newlib/newlib.h        -- from newlib/newlib.hin (an autoheader
#                               feature-config template full of
#                               #undef HAVE_* / #undef _WANT_* knobs)
#   * newlib/_newlib_version.h -- from newlib/_newlib_version.hin
#
# Both are generated here with plain CMake file/REGEX operations from the
# checked-in .hin templates, using a curated embedded feature profile
# (see NEWLIB_CURATED_DEFINES below). A stub config.h (only included by
# the libc/sys/* OS ports, which this build excludes -- BradypOS provides
# its own syscall layer in lib/newlib-bradypos) is written out as well.
#
# The build produces a build-tree sysroot:
#
#   ${CMAKE_CURRENT_BINARY_DIR}/sysroot/include/  public headers
#                                                 (libc/include + the arm
#                                                 machine overlay, exactly
#                                                 like the autotools
#                                                 "make install" header
#                                                 copy, plus the generated
#                                                 newlib.h /
#                                                 _newlib_version.h)
#   ${CMAKE_CURRENT_BINARY_DIR}/sysroot/lib/      libc.a + libm.a
#
# Programs are built against this sysroot via the newlib_sysroot interface
# target (see cmake/BradyposProgram.cmake).

# --- Version numbers -------------------------------------------------------
# The authoritative source is newlib/acinclude.m4, where the autoconf
# DEF_NEWLIB_MAJOR/MINOR/PATCHLEVEL_VERSION macros live. Parse them so the
# generated _newlib_version.h cannot drift out of sync with the subtree.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/newlib/acinclude.m4 _newlib_acinclude)
foreach(_part MAJOR MINOR PATCHLEVEL)
  string(REGEX MATCH
    "DEF_NEWLIB_${_part}_VERSION\\],m4_define\\(\\[NEWLIB_${_part}_VERSION\\],\\[([0-9]+)\\]\\)"
    _newlib_ver_match "${_newlib_acinclude}")
  if(NOT _newlib_ver_match)
    message(FATAL_ERROR
      "newlib: could not parse NEWLIB_${_part}_VERSION from newlib/acinclude.m4")
  endif()
  set(NEWLIB_VERSION_${_part} "${CMAKE_MATCH_1}")
endforeach()
set(NEWLIB_VERSION_STRING
  "${NEWLIB_VERSION_MAJOR}.${NEWLIB_VERSION_MINOR}.${NEWLIB_VERSION_PATCHLEVEL}")

# --- Curated embedded feature profile ---------------------------------------
# These are the only knobs from newlib.hin that get defined; every other
# #undef in the template is commented out (exactly what config.status
# does with the autoheader template). Rationale:
#
#   _WANT_IO_C99_FORMATS            printf/scanf C99 formats (%zu, %lld, ...)
#   _WANT_IO_LONG_LONG               long long support in printf/scanf
#   _HAVE_INITFINI_ARRAY             .init_array/.fini_array constructor
#                                    support; rom_app.ld provides the
#                                    __init_array_start/end symbols and
#                                    crt0 calls __libc_init_array()
#   _HAVE_CC_INHIBIT_LOOP_TO_LIBCALL GCC 15 supports
#                                    -fno-tree-loop-distribute-patterns;
#                                    newlib uses the matching pragma so
#                                    e.g. memset() is not optimized into a
#                                    call to itself
#   _LDBL_EQ_DBL                     on cortex-m0plus long double is the
#                                    same 64-bit type as double
#                                    (arm-none-eabi AAPCS); HAVE_LONG_DOUBLE
#                                    stays undefined
#   _WANT_USE_LONG_TIME_T            32-bit time_t (embedded profile)
#
# Left undefined on purpose: _ATEXIT_DYNAMIC_ALLOC (static atexit table,
# no malloc at exit), _MB_CAPABLE/_MB_LEN_MAX (single-byte charset; the
# multibyte stdlib files compile to minimal ANSI stubs), _WIDE_ORIENT,
# all _ICONV_* (no iconv), _NANO_FORMATTED_IO/_NANO_MALLOC (full
# implementations), _WANT_USE_GDTOA (legacy dtoa), _ELIX_LEVEL,
# _WANT_REENT_SMALL, _REENT_CHECK_VERIFY, _RETARGETABLE_LOCKING,
# _WANT_REGISTER_FINI, _FSEEK_OPTIMIZATION, _FVWRITE_IN_STREAMIO,
# _UNBUF_STREAM_OPT, _WANT_IO_POS_ARGS, _WANT_IO_LONG_DOUBLE,
# _WANT_REENT_BACKWARD_BINARY_COMPAT, _WANT_REENT_THREAD_LOCAL.
set(NEWLIB_CURATED_DEFINES
  "_WANT_IO_C99_FORMATS=1"
  "_WANT_IO_LONG_LONG=1"
  "_HAVE_INITFINI_ARRAY=1"
  "_HAVE_CC_INHIBIT_LOOP_TO_LIBCALL=1"
  "_LDBL_EQ_DBL=1"
  "_WANT_USE_LONG_TIME_T=1"
)

# --- Build-tree sysroot --------------------------------------------------------
# NEWLIB_SYSROOT is set by the parent (lib/CMakeLists.txt) so that the
# sibling newlib-bradypos directory sees it too.
set(NEWLIB_GENERATED_PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated-private)
file(MAKE_DIRECTORY ${NEWLIB_SYSROOT}/include ${NEWLIB_SYSROOT}/lib
  ${NEWLIB_GENERATED_PRIVATE})

# --- Sysroot header assembly --------------------------------------------------
# Mirror what the autotools "make install" does (newlib/Makefile.am
# TARG_INCLUDE_CP_DIR steps): copy libc/include, then overlay the arm
# machine headers (libc/machine/arm/machine -> machine/,
# libc/machine/arm/sys -> sys/). This makes the arm-specific
# machine/_endian.h and machine/param.h shadow the generic defaults,
# exactly like an arm-none-eabi autotools build.
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/newlib/libc/include/
  DESTINATION ${NEWLIB_SYSROOT}/include)
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/newlib/libc/machine/arm/machine/
  DESTINATION ${NEWLIB_SYSROOT}/include/machine)
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/newlib/libc/machine/arm/sys/
  DESTINATION ${NEWLIB_SYSROOT}/include/sys)

# --- Generated headers (written after the header copy so they override
# the checked-in dummy newlib.h / _newlib_version.h stubs in libc/include)
#
# newlib.h: substitute the curated defines into newlib.hin, comment out
# every remaining #undef (config.status style). The version macros
# (_NEWLIB_VERSION, __NEWLIB__, ...) deliberately stay undefined here:
# newlib.hin includes <_newlib_version.h>, which carries them.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/newlib/newlib.hin _newlib_h)
foreach(_def ${NEWLIB_CURATED_DEFINES})
  string(REGEX REPLACE "^([A-Za-z0-9_]+)=(.*)$" "\\1" _def_name "${_def}")
  string(REGEX REPLACE "^([A-Za-z0-9_]+)=(.*)$" "\\2" _def_value "${_def}")
  string(REGEX REPLACE
    "#undef ${_def_name}\n"
    "#define ${_def_name} ${_def_value}\n"
    _newlib_h "${_newlib_h}")
endforeach()
string(REGEX REPLACE
  "#undef ([A-Za-z0-9_]+)"
  "/* #undef \\1 */"
  _newlib_h "${_newlib_h}")
string(REPLACE
  "/* newlib.hin.  Generated from configure.ac by autoheader.  */"
  "/* newlib.h -- GENERATED BY CMAKE from newlib.hin (pure-cmake build; no autoconf/autoheader/configure involved). Curated embedded profile, see lib/newlib/CMakeLists.txt. */"
  _newlib_h "${_newlib_h}")
file(WRITE ${NEWLIB_SYSROOT}/include/newlib.h "${_newlib_h}")

# _newlib_version.h: same treatment with the parsed version numbers.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/newlib/_newlib_version.hin
  _newlib_version_h)
string(REGEX REPLACE
  "#undef _NEWLIB_VERSION\n"
  "#define _NEWLIB_VERSION \"${NEWLIB_VERSION_STRING}\"\n"
  _newlib_version_h "${_newlib_version_h}")
string(REGEX REPLACE
  "#undef __NEWLIB__\n"
  "#define __NEWLIB__ ${NEWLIB_VERSION_MAJOR}\n"
  _newlib_version_h "${_newlib_version_h}")
string(REGEX REPLACE
  "#undef __NEWLIB_MINOR__\n"
  "#define __NEWLIB_MINOR__ ${NEWLIB_VERSION_MINOR}\n"
  _newlib_version_h "${_newlib_version_h}")
string(REGEX REPLACE
  "#undef __NEWLIB_PATCHLEVEL__\n"
  "#define __NEWLIB_PATCHLEVEL__ ${NEWLIB_VERSION_PATCHLEVEL}\n"
  _newlib_version_h "${_newlib_version_h}")
string(REGEX REPLACE
  "#undef ([A-Za-z0-9_]+)"
  "/* #undef \\1 */"
  _newlib_version_h "${_newlib_version_h}")
file(WRITE ${NEWLIB_SYSROOT}/include/_newlib_version.h
  "${_newlib_version_h}")

# config.h stub: only the excluded libc/sys/* OS ports include it; generate
# it anyway so nothing can accidentally fail on a missing header.
file(WRITE ${NEWLIB_GENERATED_PRIVATE}/config.h
  "/* config.h -- stub generated by CMake (pure-cmake newlib build).\n"
  " * Only newlib's libc/sys/* OS-specific ports include <config.h>;\n"
  " * those ports are not part of the BradypOS build (BradypOS provides\n"
  " * its own syscall layer in lib/newlib-bradypos). */\n"
  "#ifndef __BRADYPOS_NEWLIB_CONFIG_H__\n"
  "#define __BRADYPOS_NEWLIB_CONFIG_H__\n"
  "#endif\n")


# --- Library build ------------------------------------------------------------
add_subdirectory(newlib)

# --- Consumer interface ---------------------------------------------------------
# Programs link this target to get the sysroot headers. The archives
# themselves are linked via the LINK_GROUP in cmake/BradyposProgram.cmake
# (they must sit inside the rescan group together with
# lib/newlib-bradypos, so they are NOT attached here -- an interface
# library's link dependencies would be expanded outside the group).
add_library(newlib_sysroot INTERFACE)
target_include_directories(
  newlib_sysroot
  INTERFACE
  ${NEWLIB_SYSROOT}/include
)
