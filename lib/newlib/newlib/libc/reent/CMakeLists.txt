# Reentrant syscall wrappers (_write_r, _open_r, ...). They call the
# underscored syscalls (_write, _open, ...) provided by the BradypOS
# syscall layer in lib/newlib-bradypos.
target_sources(
  newlib_libc
  PRIVATE
  closer.c
  reent.c
  impure.c
  fcntlr.c
  fstatr.c
  getentropyr.c
  getreent.c
  gettimeofdayr.c
  isattyr.c
  linkr.c
  lseekr.c
  mkdirr.c
  openr.c
  readr.c
  renamer.c
  signalr.c
  sbrkr.c
  statr.c
  timesr.c
  unlinkr.c
  writer.c
)
