# ndbm/hash excluded: ndbm is a database library that needs headers and
# semantics BradypOS does not provide; the hcreate/tsearch family is kept.
target_sources(
  newlib_libc
  PRIVATE
  bsearch.c
  qsort.c
  hcreate.c
  hcreate_r.c
  tdelete.c
  tdestroy.c
  tfind.c
  tsearch.c
  twalk.c
)
