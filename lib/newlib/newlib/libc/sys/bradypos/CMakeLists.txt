add_library(libc_sys INTERFACE)

target_sources(
  libc_sys
  INTERFACE
  syscalls.c
)
target_link_libraries(
  libc_sys
  INTERFACE
  l4
)
