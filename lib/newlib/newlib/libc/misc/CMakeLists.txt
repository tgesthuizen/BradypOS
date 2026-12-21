add_library(libc_misc INTERFACE)
target_sources(
  libc_misc
  INTERFACE
  __dprintf.c
  unctrl.c
  ffs.c
  init.c
  fini.c
)
