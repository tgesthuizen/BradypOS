add_library(libc_unix INTERFACE)
target_sources(
  libc_unix
  INTERFACE
  getcwd.c
  pread.c
  pwrite.c
  sigset.c
)
