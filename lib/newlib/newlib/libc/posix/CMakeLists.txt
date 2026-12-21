# Directory-functions (opendir/readdir/closedir/...) are NOT included:
# newlib's generic <sys/dirent.h> is a deliberate #error stub -- real
# dirent support comes from the libc/sys/<os> ports, which this build
# excludes. The BradypOS VFS protocol (lib/vfs/include/vfs.h) has no
# directory-listing operation either, so dirent cannot be implemented.
# fnmatch.c excluded: it references the GNU extensions FNM_CASEFOLD /
# FNM_LEADING_DIR, which newlib's <fnmatch.h> only exposes under
# _GNU_SOURCE.
target_sources(
  newlib_libc
  PRIVATE
  collate.c
  collcmp.c
  creat.c
  _isatty.c
  isatty.c
  regcomp.c
  regerror.c
  regexec.c
  regfree.c
  sleep.c
  usleep.c
)
