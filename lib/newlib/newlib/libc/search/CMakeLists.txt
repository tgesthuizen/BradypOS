add_library(libc_search INTERFACE)
target_sources(
  libc_search
  INTERFACE
  bsearch.c
  db_local.h
  extern.h
  hash.h
  ndbm.c
  page.h
  qsort.c

  hash.c
  hash_bigkey.c
  hash_buf.c
  hash_func.c
  hash_log2.c
  hash_page.c
  hcreate.c
  hcreate_r.c
  tdelete.c
  tdestroy.c
  tfind.c
  tsearch.c
  twalk.c
)
