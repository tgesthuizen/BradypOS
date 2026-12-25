# init.c / fini.c provide __libc_init_array() / __libc_fini_array(), which
# the BradypOS crt0 (lib/newlib-bradypos) calls before main / after main.
target_sources(
  newlib_libc
  PRIVATE
  __dprintf.c
  unctrl.c
  ffs.c
  init.c
  fini.c
)
