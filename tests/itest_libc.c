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
 *   - Memory allocation (malloc/calloc/realloc/free, stdio fopen): these
 *     check the behavior required by the C standard and currently FAIL
 *     because malloc maps memory with root's ROOT_ALLOC_MEM grant-item
 *     reply, which the kernel's copy_payload does not deliver yet (known
 *     kernel conformance gap, see lib/newlib-bradypos/memory.c). The
 *     failure is clean (malloc returns NULL), so the suite reports red
 *     memory cases instead of hanging; they turn green once the kernel
 *     implements grant-item delivery. Run with:
 *         tests/run-integration-tests.sh --libc
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

/* ----- memory cases (FAIL today: kernel grant-item gap, see header) ----- */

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
        return "malloc(64) returned NULL (kernel grant-item gap)";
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
        return "calloc(16,4) returned NULL (kernel grant-item gap)";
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
        return "malloc(32) returned NULL (kernel grant-item gap)";
    memset(p, 0x5A, 32);
    char *const q = realloc(p, 200);
    if (q == NULL)
    {
        free(p);
        return "realloc to 200 returned NULL (kernel grant-item gap)";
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
    /* Memory: fail today (kernel grant-item gap), pass once fixed. */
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

    /* Returning from main runs the crt0 exit path (_exit deletes our
     * thread), the same clean-shutdown pattern romfs_server uses. */
    return 0;
}
