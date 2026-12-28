/*
 * itest_libc -- libc-integration test suite for standard C (newlib)
 * programs on BradypOS.
 *
 * Unlike the native suites (itest_thread, itest_ipc, ...), this binary is
 * a STANDARD C program built through bradypos_add_standard_program()
 * (cmake/BradyposProgram.cmake) against the pure-cmake newlib and the
 * lib/newlib-bradypos syscall layer -- the exact configuration ordinary
 * standard C programs use. It therefore tests the real libc integration:
 * newlib stdio -> _write/_read -> terminal service -> pl011 -> UART0 for
 * reporting, and newlib POSIX file I/O -> the VFS client protocol in
 * lib/newlib-bradypos/syscalls.c -> the romfs server.
 *
 * Reporting uses the same UART protocol as the native suites
 * (tests/framework/itest.h), emitted via newlib printf. stdout is
 * line-buffered on a STATIC buffer (setvbuf below), so reporting never
 * needs malloc -- the file-I/O cases stay malloc-free on purpose.
 *
 * Case groups:
 *   - File I/O (open/read/write/close/lseek/stat, POSIX level): these
 *     PASS today.
 *   - Directory listing (dirent: opendir/readdir/rewinddir/seekdir/
 *     telldir/fdopendir/..., on top of the VFS readdir operation with
 *     a static DIR pool): these PASS today and need no malloc.
 *   - Memory allocation (malloc/calloc/realloc/free, stdio fopen): these
 *     check the behavior required by the C standard and PASS: malloc maps
 *     memory with root's ROOT_ALLOC_MEM grant-item reply, which the
 *     kernel's copy_payload delivers as two MR words (no MMU, so item-word
 *     delivery is the entire implementable semantics; see
 *     lib/newlib-bradypos/memory.c). Run with:
 *         tests/run-integration-tests.sh --libc
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Minimal L4 declarations for case_my_global_id. The standard-program
 * build deliberately does not add the l4 include path (the newlib
 * sysroot must come first in the include order), and only these two
 * symbols are needed; both are provided by lib/l4 sources compiled into
 * newlib_bradypos. */
typedef unsigned L4_thread_id;
extern L4_thread_id L4_my_global_id(void);
extern unsigned char __utcb[]; /* only the address is used */

/* ----- mini reporting framework (same wire protocol as itest.h) -------- */

#define SUITE "itest_libc"

struct libc_case
{
    const char *name;
    /* Returns NULL on pass, or a static detail string on failure. */
    const char *(*fn)(void);
};

/* ----- helpers ---------------------------------------------------------- */

/* Static buffers: the file-I/O cases must not malloc (see header). */
static char file_buf[512];
static char path_buf[300];

/* Reads the whole file into file_buf (max sizeof(file_buf) bytes).
 * Returns the total byte count, or -1 on error (errno set). */
static int read_whole(int fd)
{
    int total = 0;
    for (;;)
    {
        const int n =
            (int)read(fd, file_buf + total, sizeof(file_buf) - (size_t)total);
        if (n < 0)
            return -1;
        if (n == 0)
            return total;
        total += n;
        if (total == (int)sizeof(file_buf))
            return total;
    }
}

/* ----- file I/O cases (expected to PASS today) --------------------------- */

static const char *case_open_read_version(void)
{
    const int fd = open("/etc/version", O_RDONLY);
    if (fd < 0)
        return "open(/etc/version) failed";
    struct stat st;
    if (fstat(fd, &st) != 0)
    {
        close(fd);
        return "fstat failed";
    }
    if (!S_ISREG(st.st_mode))
    {
        close(fd);
        return "version is not a regular file";
    }
    if (st.st_size <= 0)
    {
        close(fd);
        return "version has size <= 0";
    }
    const int total = read_whole(fd);
    if (total < 0)
    {
        close(fd);
        return "read failed";
    }
    if (total != (int)st.st_size)
    {
        close(fd);
        return "read count != stat size";
    }
    if (total < 9 || memcmp(file_buf, "BradypOS ", 9) != 0)
    {
        close(fd);
        return "version content prefix mismatch";
    }
    /* read_whole read until EOF; one more read must return 0. */
    char c;
    if (read(fd, &c, 1) != 0)
    {
        close(fd);
        return "read at EOF did not return 0";
    }
    if (close(fd) != 0)
        return "close failed";
    return NULL;
}

static const char *case_read_chunked_match(void)
{
    /* One big read vs many small reads must yield identical content. */
    const int fd1 = open("/etc/motd.txt", O_RDONLY);
    if (fd1 < 0)
        return "open motd (big read) failed";
    const int big = read_whole(fd1);
    close(fd1);
    if (big <= 0)
        return "big read returned no data";
    static char big_buf[512];
    memcpy(big_buf, file_buf, (size_t)big);

    const int fd2 = open("/etc/motd.txt", O_RDONLY);
    if (fd2 < 0)
        return "open motd (chunked) failed";
    int total = 0;
    for (;;)
    {
        const int n = (int)read(fd2, file_buf + total, 7);
        if (n < 0)
        {
            close(fd2);
            return "chunked read failed";
        }
        if (n == 0)
            break;
        total += n;
        if (total >= (int)sizeof(file_buf))
            break;
    }
    close(fd2);
    if (total != big)
        return "chunked total != big-read total";
    if (memcmp(file_buf, big_buf, (size_t)big) != 0)
        return "chunked content != big-read content";
    return NULL;
}

static const char *case_open_nonexistent(void)
{
    errno = 0;
    const int fd = open("/etc/no-such-file", O_RDONLY);
    const int e = errno;
    if (fd >= 0)
    {
        close(fd);
        return "open of nonexistent file succeeded";
    }
    if (e != ENOENT)
        return "errno != ENOENT for nonexistent file";
    return NULL;
}

static const char *case_open_write_fails(void)
{
    static const int bad_flags[] = {O_WRONLY, O_RDWR, O_RDONLY | O_CREAT,
                                    O_RDONLY | O_TRUNC};
    for (unsigned i = 0; i < sizeof(bad_flags) / sizeof(bad_flags[0]); ++i)
    {
        errno = 0;
        const int fd = open("/etc/version", bad_flags[i], 0);
        const int e = errno;
        if (fd >= 0)
        {
            close(fd);
            return "write-mode open on read-only romfs succeeded";
        }
        if (e != EROFS)
            return "errno != EROFS for write-mode open";
    }
    return NULL;
}

static const char *case_open_bad_paths(void)
{
    errno = 0;
    if (open("", O_RDONLY) >= 0)
        return "open of empty path succeeded";
    if (errno != ENAMETOOLONG)
        return "errno != ENAMETOOLONG for empty path";

    memset(path_buf, 'a', sizeof(path_buf) - 1);
    path_buf[0] = '/';
    path_buf[sizeof(path_buf) - 1] = '\0';
    errno = 0;
    if (open(path_buf, O_RDONLY) >= 0)
        return "open of over-long path succeeded";
    if (errno != ENAMETOOLONG)
        return "errno != ENAMETOOLONG for over-long path";
    return NULL;
}

static const char *case_open_root_dir(void)
{
    const int fd = open("/", O_RDONLY);
    if (fd < 0)
        return "open(\"/\") failed";
    struct stat st;
    if (fstat(fd, &st) != 0)
    {
        close(fd);
        return "fstat of root failed";
    }
    close(fd);
    if (!S_ISDIR(st.st_mode))
        return "root is not a directory";
    return NULL;
}

static const char *case_read_dir_eisdir(void)
{
    const int fd = open("/etc", O_RDONLY);
    if (fd < 0)
        return "open(/etc) failed";
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode))
    {
        close(fd);
        return "fstat(/etc) not a directory";
    }
    char c;
    errno = 0;
    const int n = (int)read(fd, &c, 1);
    const int e = errno;
    close(fd);
    if (n != -1)
        return "read on directory did not fail";
    if (e != EISDIR)
        return "errno != EISDIR for directory read";
    return NULL;
}

static const char *case_bad_fd_errors(void)
{
    char c;
    errno = 0;
    if (read(99, &c, 1) != -1 || errno != EBADF)
        return "read on invalid fd did not return EBADF";
    errno = 0;
    if (write(99, &c, 1) != -1 || errno != EBADF)
        return "write on invalid fd did not return EBADF";
    errno = 0;
    if (write(0, &c, 1) != -1 || errno != EBADF)
        return "write on stdin did not return EBADF";
    /* read with count 0 returns 0 before fd validation (documented
     * behavior of the syscall layer). */
    if (read(99, &c, 0) != 0)
        return "zero-length read did not return 0";

    const int fd = open("/etc/version", O_RDONLY);
    if (fd < 0)
        return "open for write-test failed";
    errno = 0;
    const int w = (int)write(fd, "x", 1);
    const int e = errno;
    close(fd);
    if (w != -1 || e != EROFS)
        return "write to romfs file did not return EROFS";
    return NULL;
}

static const char *case_lseek_behavior(void)
{
    const int fd = open("/etc/version", O_RDONLY);
    if (fd < 0)
        return "open for lseek test failed";
    struct stat st;
    if (fstat(fd, &st) != 0)
    {
        close(fd);
        return "fstat for lseek test failed";
    }
    char buf[16];
    if (lseek(fd, 0, SEEK_SET) != 0)
    {
        close(fd);
        return "lseek SEEK_SET 0 failed";
    }
    if (read(fd, buf, 4) != 4 || memcmp(buf, "Brad", 4) != 0)
    {
        close(fd);
        return "read after SEEK_SET 0 wrong";
    }
    if (lseek(fd, 0, SEEK_END) != st.st_size)
    {
        close(fd);
        return "lseek SEEK_END != size";
    }
    if (read(fd, buf, 1) != 0)
    {
        close(fd);
        return "read at SEEK_END did not return 0";
    }
    if (lseek(fd, -1, SEEK_END) != st.st_size - 1)
    {
        close(fd);
        return "lseek -1 SEEK_END wrong";
    }
    if (read(fd, buf, 1) != 1)
    {
        close(fd);
        return "read at size-1 failed";
    }
    if (lseek(fd, 0, SEEK_CUR) != st.st_size)
    {
        close(fd);
        return "lseek SEEK_CUR wrong";
    }
    errno = 0;
    if (lseek(fd, -5, SEEK_SET) != -1 || errno != EINVAL)
    {
        close(fd);
        return "negative SEEK_SET did not return EINVAL";
    }
    errno = 0;
    if (lseek(fd, 0, 12345) != -1 || errno != EINVAL)
    {
        close(fd);
        return "bad whence did not return EINVAL";
    }
    errno = 0;
    if (lseek(1, 0, SEEK_SET) != -1 || errno != ESPIPE)
    {
        close(fd);
        return "lseek on terminal fd did not return ESPIPE";
    }
    errno = 0;
    if (lseek(99, 0, SEEK_SET) != -1 || errno != EBADF)
    {
        close(fd);
        return "lseek on invalid fd did not return EBADF";
    }
    close(fd);
    return NULL;
}

static const char *case_close_semantics(void)
{
    const int fd = open("/etc/version", O_RDONLY);
    if (fd < 0)
        return "open for close test failed";
    if (close(fd) != 0)
        return "close failed";
    char c;
    errno = 0;
    if (read(fd, &c, 1) != -1 || errno != EBADF)
        return "read after close did not return EBADF";
    errno = 0;
    if (close(fd) != -1 || errno != EBADF)
        return "double close did not return EBADF";
    if (close(1) != 0)
        return "close of terminal fd did not return 0";
    errno = 0;
    if (close(99) != -1 || errno != EBADF)
        return "close of invalid fd did not return EBADF";
    const int fd2 = open("/etc/version", O_RDONLY);
    if (fd2 < 0)
        return "reopen after close failed";
    close(fd2);
    return NULL;
}

static const char *case_fd_exhaustion(void)
{
    /* MAX_FDS = 8, fds 0..2 are the terminal: 5 VFS fds available. */
    int fds[5];
    for (unsigned i = 0; i < 5; ++i)
    {
        fds[i] = open("/etc/version", O_RDONLY);
        if (fds[i] < 0)
        {
            while (i > 0)
                close(fds[--i]);
            return "open failed before fd table was full";
        }
    }
    errno = 0;
    const int extra = open("/etc/version", O_RDONLY);
    const int e = errno;
    if (extra >= 0)
    {
        close(extra);
        for (unsigned i = 0; i < 5; ++i)
            close(fds[i]);
        return "6th concurrent open succeeded (EMFILE expected)";
    }
    if (e != EMFILE)
    {
        for (unsigned i = 0; i < 5; ++i)
            close(fds[i]);
        return "fd exhaustion errno != EMFILE";
    }
    close(fds[0]);
    const int again = open("/etc/version", O_RDONLY);
    if (again < 0)
    {
        for (unsigned i = 1; i < 5; ++i)
            close(fds[i]);
        return "open after freeing an fd failed";
    }
    close(again);
    for (unsigned i = 1; i < 5; ++i)
        close(fds[i]);
    return NULL;
}

static const char *case_stat_path(void)
{
    struct stat st;
    if (stat("/etc/version", &st) != 0)
        return "stat(/etc/version) failed";
    if (!S_ISREG(st.st_mode) || st.st_size <= 0)
        return "stat(/etc/version) wrong mode/size";
    if (stat("/etc", &st) != 0)
        return "stat(/etc) failed";
    if (!S_ISDIR(st.st_mode))
        return "stat(/etc) not a directory";
    errno = 0;
    if (stat("/etc/no-such-file", &st) != -1 || errno != ENOENT)
        return "stat of nonexistent path did not return ENOENT";
    return NULL;
}

/* ----- thread identity case (pager start protocol / UTCB hygiene) ------ */

/* L4_my_global_id() reads the UTCB global_id word, which the kernel
 * initializes via write_utcb() when the thread is created. Root's pager
 * start protocol (usr/root/exec.c) used to write the loaded UTCB address
 * at [&__sp] when starting a program; for standard C programs __sp ==
 * __utcb (lib/newlib-bradypos/data.S places __utcb exactly at __sp), so
 * that write clobbered the UTCB's first word -- global_id -- with the
 * UTCB address itself. Every standard C program therefore saw a garbage
 * L4_my_global_id(); its exit path then failed to delete its own thread
 * (L4_thread_control targeted a nonexistent id), leaving a zombie thread
 * spinning in the exit loop -- which is what wedged the sequential test
 * distribution after this suite ran. */
static const char *case_my_global_id(void)
{
    const L4_thread_id id = L4_my_global_id();
    /* Valid global ids are L4_global_id(number, 1) = (number << 14) | 1:
     * the version occupies the low 14 bits (bit 14 already belongs to
     * the thread number), so the low 14 bits must be exactly 1. The
     * clobbered value is the UTCB address: 512-aligned, so its low 14
     * bits are a multiple of 512 and can never be 1. */
    if ((id & 0x3fff) != 1)
        return "global_id version field != 1 (UTCB global_id clobbered?)";
    if ((id >> 14) < 0x40)
        return "global_id thread number below L4_USER_THREAD_START";
    if ((id >> 14) >= 0x1000)
        return "global_id thread number implausibly large";
    if (id == (L4_thread_id)(unsigned)&__utcb[0])
        return "global_id equals the UTCB address (clobbered)";
    return NULL;
}

/* ----- memory cases (malloc works: grant items are delivered, see header)
 * ----- */

static const char *case_free_null_noop(void)
{
    /* C standard: free(NULL) is a no-op. Passes even while malloc is
     * broken, and must keep passing. */
    free(NULL);
    return NULL;
}

static const char *case_malloc_free(void)
{
    char *const p = malloc(64);
    if (p == NULL)
        return "malloc(64) returned NULL";
    memset(p, 0xAB, 64);
    for (unsigned i = 0; i < 64; ++i)
    {
        if (p[i] != (char)0xAB)
        {
            free(p);
            return "malloc'd memory not writable/readable";
        }
    }
    free(p);
    return NULL;
}

static const char *case_calloc_zeroed(void)
{
    unsigned char *const p = calloc(16, 4);
    if (p == NULL)
        return "calloc(16,4) returned NULL";
    for (unsigned i = 0; i < 64; ++i)
    {
        if (p[i] != 0)
        {
            free(p);
            return "calloc memory not zeroed";
        }
    }
    free(p);
    return NULL;
}

static const char *case_realloc_grows(void)
{
    char *p = malloc(32);
    if (p == NULL)
        return "malloc(32) returned NULL";
    memset(p, 0x5A, 32);
    char *const q = realloc(p, 200);
    if (q == NULL)
    {
        free(p);
        return "realloc to 200 returned NULL";
    }
    for (unsigned i = 0; i < 32; ++i)
    {
        if (q[i] != 0x5A)
        {
            free(q);
            return "realloc did not preserve content";
        }
    }
    free(q);
    return NULL;
}

static const char *case_stdio_fopen_fgets(void)
{
    /* fopen allocates a FILE structure, so this case needs working
     * malloc and fails together with the memory cases until the kernel
     * delivers grant items. */
    FILE *const f = fopen("/etc/version", "r");
    if (f == NULL)
        return "fopen returned NULL (stdio needs malloc; kernel gap)";
    char line[64];
    if (fgets(line, sizeof(line), f) == NULL)
    {
        fclose(f);
        return "fgets on /etc/version failed";
    }
    fclose(f);
    if (strncmp(line, "BradypOS ", 9) != 0)
        return "fgets content prefix mismatch";
    return NULL;
}

/* ----- directory listing cases (dirent via VFS readdir; PASS today) ---- */

static int name_in(char names[][MAXNAMLEN + 1], unsigned n, const char *name)
{
    for (unsigned i = 0; i < n; ++i)
        if (strcmp(names[i], name) == 0)
            return 1;
    return 0;
}

/* /etc always holds version, inittab and motd.txt plus the genromfs "."
 * and ".." entries; images that contain privileged-main suites (issue
 * #52) additionally hold "privileged" (mkdist generates it from the
 * CMake PRIVILEGED_MAIN properties of the components in the image).
 * Returns 1 when the listing is exactly the expected set plus any
 * number of "privileged" entries (a directory cannot list the same name
 * twice, so that means at most one). */
static int etc_listing_ok(char names[][MAXNAMLEN + 1], unsigned n)
{
    static const char *const expected[] = {".", "..", "version", "inittab",
                                           "motd.txt"};
    for (unsigned i = 0; i < 5; ++i)
        if (!name_in(names, n, expected[i]))
            return 0;
    for (unsigned i = 0; i < n; ++i)
    {
        int known = 0;
        for (unsigned e = 0; e < 5; ++e)
            if (strcmp(names[i], expected[e]) == 0)
                known = 1;
        if (known)
            continue;
        if (strcmp(names[i], "privileged") != 0)
            return 0; /* unexpected entry */
    }
    return 1;
}

static const char *case_dirent_list_etc(void)
{
    DIR *const d = opendir("/etc");
    if (d == NULL)
        return "opendir(/etc) failed";
    static char names[8][MAXNAMLEN + 1];
    static unsigned char types[8];
    unsigned n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL)
    {
        if (n >= 8)
        {
            closedir(d);
            return "more than 8 entries in /etc";
        }
        strncpy(names[n], de->d_name, MAXNAMLEN);
        names[n][MAXNAMLEN] = '\0';
        types[n] = de->d_type;
        ++n;
    }
    if (!etc_listing_ok(names, n))
    {
        closedir(d);
        return "wrong entry set in /etc";
    }
    /* d_type mapping: regular files DT_REG. genromfs emits "." and
     * ".." as hardlinks in subdirectories ("." points at the directory
     * header, ".." at the parent -- see the romfs header chain), and
     * hardlinks are not resolved at readdir time, so both report
     * DT_UNKNOWN. (In the root directory "." is the root header itself
     * and reports DT_DIR -- see case_dirent_list_root_types.) */
    static char detail[128];
    for (unsigned i = 0; i < n; ++i)
    {
        unsigned char want;
        if (strcmp(names[i], ".") == 0 || strcmp(names[i], "..") == 0)
            want = DT_UNKNOWN;
        else
            want = DT_REG;
        if (types[i] != want)
        {
            snprintf(detail, sizeof(detail),
                     "wrong d_type for /etc/%s: got %u want %u", names[i],
                     (unsigned)types[i], (unsigned)want);
            closedir(d);
            return detail;
        }
    }
    /* End of directory: readdir returns NULL and leaves errno alone. */
    errno = 0;
    if (readdir(d) != NULL || errno != 0)
    {
        closedir(d);
        return "readdir at end did not return NULL with errno unchanged";
    }
    if (closedir(d) != 0)
        return "closedir failed";
    return NULL;
}

static const char *case_dirent_list_root_types(void)
{
    /* Root directory entries vary by distribution image (libc.yaml has
     * etc/sbin/bin; the sequential image adds libexec/).  Verify that
     * the entries every image must have are present, and that the
     * d_type mapping is correct for ALL entries actually found. */
    static const char *const expected[] = {".", "..", "etc", "sbin", "bin"};
    DIR *const d = opendir("/");
    if (d == NULL)
        return "opendir(/) failed";
    static char names[16][MAXNAMLEN + 1];
    static unsigned char types[16];
    unsigned n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL)
    {
        if (n >= 16)
        {
            closedir(d);
            return "more than 16 entries in /";
        }
        if (de->d_reclen !=
            offsetof(struct dirent, d_name) + strlen(de->d_name) + 1)
        {
            closedir(d);
            return "d_reclen does not match the entry name length";
        }
        strncpy(names[n], de->d_name, MAXNAMLEN);
        names[n][MAXNAMLEN] = '\0';
        types[n] = de->d_type;
        ++n;
    }
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i)
    {
        if (!name_in(names, n, expected[i]))
        {
            closedir(d);
            return "expected entry missing in / listing";
        }
    }
    /* d_type mapping: in the ROOT directory genromfs names the root
     * header itself ".", so it reports DT_DIR; ".." is a hardlink to
     * the root header and reports DT_UNKNOWN (hardlinks are not
     * resolved at readdir time); real subdirectories report DT_DIR. */
    static char detail[128];
    for (unsigned i = 0; i < n; ++i)
    {
        unsigned char want;
        if (strcmp(names[i], "..") == 0)
            want = DT_UNKNOWN;
        else
            want = DT_DIR;
        if (types[i] != want)
        {
            snprintf(detail, sizeof(detail),
                     "wrong d_type for /%s: got %u want %u", names[i],
                     (unsigned)types[i], (unsigned)want);
            closedir(d);
            return detail;
        }
    }
    if (closedir(d) != 0)
        return "closedir failed";
    return NULL;
}

static const char *case_dirent_notdir(void)
{
    errno = 0;
    DIR *const d = opendir("/etc/version");
    const int e = errno;
    if (d != NULL)
    {
        closedir(d);
        return "opendir on a regular file succeeded";
    }
    if (e != ENOTDIR)
        return "errno != ENOTDIR for opendir on a regular file";
    return NULL;
}

static const char *case_dirent_nonexistent(void)
{
    errno = 0;
    DIR *const d = opendir("/no-such-dir");
    const int e = errno;
    if (d != NULL)
    {
        closedir(d);
        return "opendir of a nonexistent path succeeded";
    }
    if (e != ENOENT)
        return "errno != ENOENT for opendir of a nonexistent path";
    return NULL;
}

static const char *case_dirent_rewind_seek_tell(void)
{
    DIR *const d = opendir("/etc");
    if (d == NULL)
        return "opendir(/etc) failed";
    struct dirent *const first = readdir(d);
    if (first == NULL)
    {
        closedir(d);
        return "first readdir failed";
    }
    static char first_name[MAXNAMLEN + 1];
    strncpy(first_name, first->d_name, MAXNAMLEN);
    first_name[MAXNAMLEN] = '\0';
    const long after_first = telldir(d);
    struct dirent *const second = readdir(d);
    if (second == NULL)
    {
        closedir(d);
        return "second readdir failed";
    }
    static char second_name[MAXNAMLEN + 1];
    strncpy(second_name, second->d_name, MAXNAMLEN);
    second_name[MAXNAMLEN] = '\0';
    /* d_off is the seekdir() cookie for the position after the entry:
     * the same value telldir() returns now. */
    if ((long)second->d_off != telldir(d))
    {
        closedir(d);
        return "d_off != telldir cookie after the entry";
    }
    /* rewinddir restarts the listing. */
    rewinddir(d);
    struct dirent *const again = readdir(d);
    if (again == NULL || strcmp(again->d_name, first_name) != 0)
    {
        closedir(d);
        return "readdir after rewinddir did not return the first entry";
    }
    /* seekdir to the cookie saved after the first entry must return the
     * second entry again. */
    seekdir(d, after_first);
    struct dirent *const third = readdir(d);
    if (third == NULL || strcmp(third->d_name, second_name) != 0)
    {
        closedir(d);
        return "seekdir(telldir) did not restore the position";
    }
    /* Drain to the end: telldir reports the end cookie (-1), seeking to
     * it keeps readdir at the end, and rewinddir recovers from it. */
    while (readdir(d) != NULL)
        ;
    if (telldir(d) != -1)
    {
        closedir(d);
        return "telldir at end of directory != -1";
    }
    seekdir(d, -1);
    errno = 0;
    if (readdir(d) != NULL || errno != 0)
    {
        closedir(d);
        return "readdir after seekdir to the end cookie did not stay at end";
    }
    rewinddir(d);
    if (readdir(d) == NULL)
    {
        closedir(d);
        return "readdir after rewinddir from the end state failed";
    }
    if (closedir(d) != 0)
        return "closedir failed";
    return NULL;
}

static const char *case_dirent_fdopendir(void)
{
    const int fd = open("/etc", O_RDONLY);
    if (fd < 0)
        return "open(/etc) for fdopendir failed";
    DIR *const d = fdopendir(fd);
    if (d == NULL)
    {
        close(fd);
        return "fdopendir on a directory fd failed";
    }
    if (dirfd(d) != fd)
    {
        closedir(d);
        return "dirfd did not return the wrapped fd";
    }
    if (readdir(d) == NULL)
    {
        closedir(d);
        return "readdir on an fdopendir stream failed";
    }
    /* closedir closes the wrapped fd. */
    if (closedir(d) != 0)
        return "closedir on an fdopendir stream failed";
    char c;
    errno = 0;
    if (read(fd, &c, 1) != -1 || errno != EBADF)
        return "fd still open after closedir of an fdopendir stream";
    /* fdopendir on a regular file fails with ENOTDIR and leaves the fd
     * open (the caller keeps ownership on failure). */
    const int fd2 = open("/etc/version", O_RDONLY);
    if (fd2 < 0)
        return "open(/etc/version) for the fdopendir failure test failed";
    errno = 0;
    DIR *const bad = fdopendir(fd2);
    const int e = errno;
    if (bad != NULL)
    {
        closedir(bad);
        close(fd2);
        return "fdopendir on a regular file succeeded";
    }
    if (e != ENOTDIR)
    {
        close(fd2);
        return "errno != ENOTDIR for fdopendir on a regular file";
    }
    if (close(fd2) != 0)
        return "fd was closed by a failed fdopendir (caller must keep it)";
    return NULL;
}

static const char *case_dirent_pool_exhaustion(void)
{
    /* DIR_POOL_SIZE = 4 static directory streams. */
    DIR *dirs[4];
    for (unsigned i = 0; i < 4; ++i)
    {
        dirs[i] = opendir("/etc");
        if (dirs[i] == NULL)
        {
            while (i > 0)
                closedir(dirs[--i]);
            return "opendir failed before the DIR pool was full";
        }
    }
    errno = 0;
    DIR *const extra = opendir("/etc");
    const int e = errno;
    if (extra != NULL)
    {
        closedir(extra);
        for (unsigned i = 0; i < 4; ++i)
            closedir(dirs[i]);
        return "5th concurrent opendir succeeded (EMFILE expected)";
    }
    if (e != EMFILE)
    {
        for (unsigned i = 0; i < 4; ++i)
            closedir(dirs[i]);
        return "DIR pool exhaustion errno != EMFILE";
    }
    /* A pool-exhausted opendir must not leak the fd it opened (4 dirs
     * hold 4 of the 5 VFS fds; one free fd must remain). */
    const int fd = open("/etc/version", O_RDONLY);
    if (fd < 0)
    {
        for (unsigned i = 0; i < 4; ++i)
            closedir(dirs[i]);
        return "open failed after a pool-exhausted opendir (fd leak?)";
    }
    close(fd);
    /* Freeing a slot makes opendir work again; a second closedir on the
     * same stream fails with EBADF. */
    if (closedir(dirs[0]) != 0)
    {
        for (unsigned i = 1; i < 4; ++i)
            closedir(dirs[i]);
        return "closedir failed";
    }
    errno = 0;
    if (closedir(dirs[0]) != -1 || errno != EBADF)
    {
        for (unsigned i = 1; i < 4; ++i)
            closedir(dirs[i]);
        return "double closedir did not return EBADF";
    }
    DIR *const again = opendir("/etc");
    if (again == NULL)
    {
        for (unsigned i = 1; i < 4; ++i)
            closedir(dirs[i]);
        return "opendir after freeing a pool slot failed";
    }
    closedir(again);
    for (unsigned i = 1; i < 4; ++i)
        closedir(dirs[i]);
    return NULL;
}

static const char *case_dirent_readdir_r(void)
{
    DIR *const d = opendir("/etc");
    if (d == NULL)
        return "opendir(/etc) for readdir_r failed";
    struct dirent entry;
    struct dirent *result;
    static char names[8][MAXNAMLEN + 1];
    unsigned n = 0;
    for (;;)
    {
        const int rc = readdir_r(d, &entry, &result);
        if (rc != 0)
        {
            closedir(d);
            return "readdir_r returned an error";
        }
        if (result == NULL)
            break; /* end of directory */
        if (result != &entry)
        {
            closedir(d);
            return "readdir_r did not return the caller's entry buffer";
        }
        if (entry.d_name[0] == '\0')
        {
            closedir(d);
            return "readdir_r returned an empty name";
        }
        if (n >= 8)
        {
            closedir(d);
            return "more than 8 entries in /etc";
        }
        strncpy(names[n], entry.d_name, MAXNAMLEN);
        names[n][MAXNAMLEN] = '\0';
        ++n;
    }
    if (!etc_listing_ok(names, n))
    {
        closedir(d);
        return "readdir_r listed a wrong entry set for /etc";
    }
    if (closedir(d) != 0)
        return "closedir failed";
    return NULL;
}

static const char *case_dirent_bad_args(void)
{
    errno = 0;
    if (readdir(NULL) != NULL || errno != EBADF)
        return "readdir(NULL) did not return NULL/EBADF";
    errno = 0;
    if (closedir(NULL) != -1 || errno != EBADF)
        return "closedir(NULL) did not return -1/EBADF";
    errno = 0;
    if (dirfd(NULL) != -1 || errno != EBADF)
        return "dirfd(NULL) did not return -1/EBADF";
    errno = 0;
    if (telldir(NULL) != -1 || errno != EBADF)
        return "telldir(NULL) did not return -1/EBADF";
    return NULL;
}

/* ----- suite runner ------------------------------------------------------ */

static const struct libc_case cases[] = {
    /* File I/O: expected to pass today. */
    {"open_read_version", case_open_read_version},
    {"read_chunked_match", case_read_chunked_match},
    {"open_nonexistent", case_open_nonexistent},
    {"open_write_fails", case_open_write_fails},
    {"open_bad_paths", case_open_bad_paths},
    {"open_root_dir", case_open_root_dir},
    {"read_dir_eisdir", case_read_dir_eisdir},
    {"bad_fd_errors", case_bad_fd_errors},
    {"lseek_behavior", case_lseek_behavior},
    {"close_semantics", case_close_semantics},
    {"fd_exhaustion", case_fd_exhaustion},
    {"stat_path", case_stat_path},
    /* Directory listing (dirent via VFS readdir): pass today, static
     * DIR pool, no malloc needed. */
    {"dirent_list_etc", case_dirent_list_etc},
    {"dirent_list_root_types", case_dirent_list_root_types},
    {"dirent_notdir", case_dirent_notdir},
    {"dirent_nonexistent", case_dirent_nonexistent},
    {"dirent_rewind_seek_tell", case_dirent_rewind_seek_tell},
    {"dirent_fdopendir", case_dirent_fdopendir},
    {"dirent_pool_exhaustion", case_dirent_pool_exhaustion},
    {"dirent_readdir_r", case_dirent_readdir_r},
    {"dirent_bad_args", case_dirent_bad_args},
    /* Thread identity: L4_my_global_id() must not be clobbered by the
     * pager start protocol (regression test for the UTCB global_id
     * clobber, see case_my_global_id). */
    {"my_global_id", case_my_global_id},
    /* Memory: malloc works (grant items delivered), see header. */
    {"free_null_noop", case_free_null_noop},
    {"malloc_free", case_malloc_free},
    {"calloc_zeroed", case_calloc_zeroed},
    {"realloc_grows", case_realloc_grows},
    {"stdio_fopen_fgets", case_stdio_fopen_fgets},
};

int main(void)
{
    /* Line-buffered stdout on a static buffer: reporting never mallocs,
     * so the file-I/O cases exercise the syscall layer without depending
     * on the (currently broken) allocator. */
    static char out_buf[512];
    setvbuf(stdout, out_buf, _IOLBF, sizeof(out_buf));

    const unsigned count = sizeof(cases) / sizeof(cases[0]);
    printf("ITEST-CASES " SUITE);
    for (unsigned i = 0; i < count; ++i)
        printf(" %s", cases[i].name);
    printf("\n");

    unsigned passed = 0, failed = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        const char *const detail = cases[i].fn();
        if (detail == NULL)
        {
            printf("TEST " SUITE ".%s PASS\n", cases[i].name);
            ++passed;
        }
        else
        {
            printf("TEST " SUITE ".%s FAIL %s\n", cases[i].name, detail);
            ++failed;
        }
    }
    printf("ITEST-DONE " SUITE " %u %u\n", passed, failed);

    /* Returning from main runs the crt0 exit path: exit(ret) -> _exit()
     * sends ROOT_EXIT_NOTIFY with this code to the pager (root), which
     * forwards it to the spawn requester (the sequential test driver).
     * The exit code MUST reflect test failures -- a sequential driver
     * relies on it to detect red suites. */
    return failed > 0 ? 1 : 0;
}
