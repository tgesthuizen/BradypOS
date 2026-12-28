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
#
# ADDED for stdio's formatted-input path (vfscanf.c references them
# whenever scanf/sscanf/fscanf is linked, independent of float support):
#   * mbrtowc.c (_mbrtowc_r), strtoll.c (_strtoll_r), strtoull.c
#     (_strtoull_r) -- vfscanf's multibyte and long-long conversions,
#   * ../locale/locale.c (__global_locale, __locale_mb_cur_max) --
#     referenced via __get_global_locale() by strtol.c/strtoul.c and
#     directly by vfscanf.c. With _MB_CAPABLE and __HAVE_LOCALE_INFO__
#     both undefined (the curated profile) locale.c compiles to the
#     minimal single-byte "C" locale stubs.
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
  gdtoa-gethex.c
  gdtoa-hexnan.c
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
  mbrtowc.c
  mbstowcs.c
  mbstowcs_r.c
  mbtowc.c
  mbtowc_r.c
  mprec.c
  ../locale/locale.c
  # gdtoa-gethex.c/gdtoa-hexnan.c: NOT the gdtoa conversion engine --
  # just the two small helpers (__gethex, __hexnan, __match) that the
  # legacy strtod.c references for hex-float and nan() parsing. The
  # rest of the gdtoa sources stay excluded (legacy dtoa.c is used).
  on_exit_args.c
  quick_exit.c
  rand.c
  rand_r.c
  random.c
  sb_charsets.c
  strtod.c
  strtoimax.c
  strtol.c
  strtoll.c
  strtoul.c
  strtoull.c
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
