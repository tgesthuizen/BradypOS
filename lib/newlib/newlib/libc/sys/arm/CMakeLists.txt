add_library(libc_sys INTERFACE)
target_sources(
  libc_sys
  INTERFACE
  access.c
  aeabi_atexit.c
  sysconf.c
)
target_include_directories(
  libc_sys
  INTERFACE
  ../../machine/arm
)
