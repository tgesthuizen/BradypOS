add_library(
  libc
  STATIC
)
target_include_directories(
  libc
  PUBLIC
  include
)
target_compile_definitions(
  libc
  PRIVATE
  _LDBL_EQ_DBL
)

# POSIX, reent, stdio64, unix are disabled for now
# xdr won't be ported on purpose
set(LIBC_SUBMODULES "argz;ctype;errno;misc;search;signal;ssp;stdio;stdlib;string;syscalls;time")

foreach(component ${LIBC_SUBMODULES})
  add_subdirectory(${component})
  target_link_libraries(libc PRIVATE libc_${component})
endforeach()

add_subdirectory(sys/arm)
target_link_libraries(libc PRIVATE libc_sys)

set_target_properties(
  libc
  PROPERTIES
  OUTPUT_NAME c
)
