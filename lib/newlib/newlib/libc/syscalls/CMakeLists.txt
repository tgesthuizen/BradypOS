# Public POSIX connectors (write -> _write_r -> _write, ...). The
# underscored syscalls come from lib/newlib-bradypos.
target_sources(
  newlib_libc
  PRIVATE
  sysclose.c
  sysfcntl.c
  sysfstat.c
  sysgetentropy.c
  sysgetpid.c
  sysgettod.c
  sysisatty.c
  syskill.c
  syslink.c
  syslseek.c
  sysopen.c
  sysread.c
  syssbrk.c
  sysstat.c
  systimes.c
  sysunlink.c
  syswrite.c
)
