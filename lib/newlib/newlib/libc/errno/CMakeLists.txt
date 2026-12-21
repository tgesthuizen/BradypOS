add_library(libc_errno INTERFACE)
target_sources(
  libc_errno
  INTERFACE
  errno.c
)
