# iswspace.c: vfscanf.c references iswspace() in its (wide) skip-space
# path whenever scanf/sscanf/fscanf is linked.
target_sources(
  newlib_libc
  PRIVATE
  ctype_.c
  isalnum.c
  isalpha.c
  iscntrl.c
  isdigit.c
  islower.c
  isupper.c
  isprint.c
  ispunct.c
  isspace.c
  iswspace.c
  iswspace_l.c
  isxdigit.c
  tolower.c
  toupper.c
)
