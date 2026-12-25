/* BradypOS <sys/dirent.h> for the pure-cmake newlib build.
 *
 * newlib's generic libc/include/sys/dirent.h is a deliberate #error
 * stub: dirent support is supposed to come from a libc/sys/<os> port,
 * and this build excludes those ports. BradypOS implements dirent
 * itself on top of the VFS readdir operation
 * (lib/newlib-bradypos/syscalls.c), so this header is overlaid onto the
 * build-tree sysroot by lib/newlib-bradypos/CMakeLists.txt and shadows
 * the stub.
 *
 * Contract notes (deviations from the usual Unix headers, all deliberate):
 * - MAXNAMLEN matches VFS_PATH_MAX (lib/vfs/include/vfs.h): the VFS
 *   protocol limits one path component to 64 bytes. Keep in sync.
 * - d_ino is unsigned long, not ino_t: newlib's default ino_t is 16-bit
 *   on ARM, too small for romfs file offsets. d_ino carries the romfs
 *   offset the entry was read at (stable within one boot image); the
 *   first entry of a directory is read at the VFS "first entry"
 *   sentinel offset 0, so its d_ino is 0.
 * - d_off is the seekdir() cookie for the position AFTER this entry --
 *   the same value telldir() returns once readdir() has returned this
 *   entry. -1 marks the end of the directory.
 */
#ifndef BRADYPOS_SYS_DIRENT_H
#define BRADYPOS_SYS_DIRENT_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C"
{
#endif

#ifndef MAXNAMLEN
#define MAXNAMLEN 64 /* = VFS_PATH_MAX, see the header comment */
#endif

/* d_type values (BSD/Linux numbering). */
#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12
#define DT_WHT 14

struct dirent
{
    unsigned long d_ino;     /* romfs offset of this entry (0 for the first) */
    off_t d_off;             /* seekdir() cookie AFTER this entry; -1 = end */
    unsigned short d_reclen; /* length of this record */
    unsigned char d_type;    /* DT_* file type */
    char d_name[MAXNAMLEN + 1]; /* NUL-terminated entry name */
};

typedef struct __dirstream DIR;

#ifdef __cplusplus
}
#endif

#endif /* BRADYPOS_SYS_DIRENT_H */
