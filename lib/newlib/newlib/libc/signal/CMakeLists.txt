add_library(libc_signal INTERFACE)
target_sources(
  libc_signal
  INTERFACE
  psignal.c
  raise.c
  signal.c
  sig2str.c
)
