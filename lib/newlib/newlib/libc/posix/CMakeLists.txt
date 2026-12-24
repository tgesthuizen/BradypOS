# Directory-functions (opendir/readdir/closedir/...) are NOT included:
# newlib's generic implementations expect a libc/sys/<os> <sys/dirent.h>
# port, which this build excludes. BradypOS implements dirent itself in
# lib/newlib-bradypos/syscalls.c on top of the VFS readdir operation
# (lib/vfs/include/vfs.h), with the platform <sys/dirent.h> overlaid
# onto the sysroot by lib/newlib-bradypos/CMakeLists.txt -- the newlib
# copies must stay excluded to avoid duplicate symbols.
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
