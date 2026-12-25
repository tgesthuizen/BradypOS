# stdlib subset.
#
# EXCLUDED on purpose (documented in AGENTS.md):
#   * the whole malloc family (malloc.c, mallocr.c, _mallocr.c, calloc.c,
#     callocr.c, cfreer.c, freer.c, mallinfor.c, mallstatsr.c, msizer.c,
#     mstats.c, mlock.c, realloc.c, reallocr.c, reallocf.c, reallocarray.c,
#     aligned_alloc.c): BradypOS provides malloc/calloc/realloc/free (and
#     the _..._r variants newlib internals call) in lib/newlib-bradypos,
#     implemented on top of mmap via root's page-allocation protocol.
#     Including newlib's own malloc sources would duplicate those symbols.
#   * the gdtoa sources (gdtoa-*.c) and ldtoa.c: legacy dtoa.c is used
#     (_WANT_USE_GDTOA undefined; long double == double on cortex-m0plus).
target_sources(
  newlib_libc
  PRIVATE
  __adjust.c
  __atexit.c
  __call_atexit.c
  __exp10.c
  __ten_mu.c
  _Exit.c
  abort.c
  abs.c
  assert.c
  atexit.c
  atof.c
  atoff.c
  atoi.c
  atol.c
  div.c
  dtoa.c
  environ.c
  envlock.c
  eprintf.c
  exit.c
  getenv.c
  getenv_r.c
  imaxabs.c
  imaxdiv.c
  itoa.c
  labs.c
  ldiv.c
  mblen.c
  mblen_r.c
  mbstowcs.c
  mbstowcs_r.c
  mbtowc.c
  mbtowc_r.c
  mprec.c
  on_exit_args.c
  quick_exit.c
  rand.c
  rand_r.c
  random.c
  sb_charsets.c
  strtod.c
  strtoimax.c
  strtol.c
  strtoul.c
  strtoumax.c
  strtold.c
  utoa.c
  wcstod.c
  wcstoimax.c
  wcstol.c
  wcstoul.c
  wcstoumax.c
  wcstombs.c
  wcstombs_r.c
  wctomb.c
  wctomb_r.c
)
