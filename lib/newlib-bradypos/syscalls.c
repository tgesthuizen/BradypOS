/*
 * newlib syscall layer (libgloss-style stubs) for BradypOS.
 *
 * Provides the underscored syscalls newlib's reentrant wrappers call
 * (_write_r -> _write, ...): terminal I/O for fds 0/1/2 via the "term"
 * service (include/term.h protocol, the same protocol usr/bsh/bsh.c and
 * usr/pl011/pl011.c speak), and file I/O for all other fds via the VFS
 * client protocol (lib/vfs/include/vfs.h) against the romfs server
 * (usr/root/romfs_server.c).
 *
 * errno convention: like newlib's libgloss/libnosys stubs, these functions
 * set the GLOBAL errno variable (defined in newlib's libc/reent/reent.c);
 * newlib's _..._r wrappers copy it into the caller's reent structure.
 *
 * KNOWN LIMITATIONS (documented in AGENTS.md):
 *   - the romfs VFS is read-only: _open with write flags and _write on
 *     VFS fds fail with EROFS;
 *   - there is no directory listing (the VFS protocol has no readdir
 *     operation), so dirent is unsupported;
 *   - _sbrk always fails with ENOMEM: sbrk's contiguous-growth semantics
 *     cannot be provided on this platform. Dynamic memory goes through
 *     mmap (see memory.c) and the malloc implementation built on it;
 *   - _times/_gettimeofday are ENOSYS stubs (no wall clock yet).
 */

#include "svc.h"
#include <errno.h>
#include <fcntl.h>
#include <l4/ipc.h>
#include <l4/schedule.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <root.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/types.h>
#include <term.h>
#include <vfs.h>

#undef errno
extern int errno;

/* ----- tunables ----- */

enum
{
    /** Chunk size for term writes; pl011's string acceptor is 128 bytes,
     *  usr/bsh/bsh.c uses 64-byte chunks -- stay at the proven size. */
    TERM_WRITE_CHUNK = 64,
    /** Buffer for one term read IPC. */
    TERM_READ_BUF = 128,
    /** Buffer for one VFS read IPC. */
    VFS_READ_BUF = 512,
    /** Maximum length of one path component; the romfs server's string
     *  acceptor is VFS_PATH_MAX + 1 bytes (usr/root/romfs_server.c). */
    VFS_COMPONENT_MAX = VFS_PATH_MAX,
    /** Maximum total path length accepted by _open. */
    PATH_MAX_LOCAL = 256,
    /** Number of newlib file descriptors (0/1/2 are the terminal). */
    MAX_FDS = 8,
    /** First newlib fd backed by the VFS. */
    FIRST_VFS_FD = 3,
};

/* ----- file descriptor table ----- */

enum fd_kind
{
    FD_FREE,
    FD_TERM,
    FD_VFS,
};

struct fd_entry
{
    enum fd_kind kind;
    L4_thread_id server;
    int vfs_fd;    /* fd in the VFS server's per-owner table */
    size_t offset; /* current read/seek offset */
    size_t size;   /* file size, from VFS_STAT at open */
    int is_dir;
};

static struct fd_entry fd_table[MAX_FDS];

/* VFS server-side fd numbers used while walking a path in _open. The
 * server keys its file table by (owner thread, fd), so these only have to
 * be unique among our own open files. */
enum
{
    VFS_FD_ROOT = 1,
    VFS_FD_WALK_A = 2,
    VFS_FD_WALK_B = 3,
    VFS_FD_FILE_BASE = 32,
};

/* ----- service discovery (shared with memory.c, see svc.c) ----- */

static L4_thread_id term_service(void)
{
    static L4_thread_id tid;
    if (L4_is_nil_thread(tid))
        tid = bradypos_wait_for_service("term");
    return tid;
}

static L4_thread_id romfs_service(void)
{
    static L4_thread_id tid;
    if (L4_is_nil_thread(tid))
        tid = bradypos_wait_for_service("rom\0");
    return tid;
}

/* ----- IPC acceptor helpers ----- */

/* Set up the buffer-acceptor so the next IPC reply may deliver one string
 * item of up to `size` bytes into `buf`. Required by the kernel's
 * copy_payload for every string item a message carries. */
static void accept_string_item(void *buf, size_t size)
{
    const struct L4_simple_string_item item = {.c = 0,
                                               .type = L4_data_type_string_item,
                                               .compound = 0,
                                               .length = size,
                                               .ptr = (unsigned)buf};
    L4_load_br(0, L4_string_items_acceptor.raw);
    L4_load_br_string_item(1, &item);
}

/* No string items expected in the next reply; refuse them so a protocol
 * mismatch surfaces as an IPC error instead of silent corruption. */
static void accept_nothing(void) { L4_load_br(0, 0); }

/* ----- terminal service (include/term.h protocol) ----- */

static int term_write_all(const unsigned char *buf, size_t size)
{
    const L4_thread_id server = term_service();
    while (size)
    {
        size_t chunk = size;
        if (chunk > TERM_WRITE_CHUNK)
            chunk = TERM_WRITE_CHUNK;
        accept_nothing();
        L4_load_mr(
            TERM_WRITE_OP,
            (L4_msg_tag_t){.u = 1, .t = 2, .flags = 0, .label = TERM_WRITE}
                .raw);
        L4_load_mr(TERM_WRITE_FLAGS, 0);
        const struct L4_simple_string_item item = {.c = 0,
                                                   .type =
                                                       L4_data_type_string_item,
                                                   .compound = 0,
                                                   .length = chunk,
                                                   .ptr = (unsigned)buf};
        L4_load_string_item(TERM_WRITE_BUF, &item);
        L4_thread_id from;
        const L4_msg_tag_t tag =
            L4_ipc(server, server, L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(tag) || tag.label != TERM_WRITE_RET)
        {
            errno = EIO;
            return -1;
        }
        unsigned written;
        L4_store_mr(TERM_WRITE_RET_SIZE, &written);
        if (written == 0)
        {
            errno = EIO;
            return -1;
        }
        buf += written;
        size -= written;
    }
    return 0;
}

/* Returns the number of bytes read (may be 0 when the driver has no data
 * buffered), or -1 on IPC error. */
static int term_read_some(unsigned char *buf, size_t size)
{
    const L4_thread_id server = term_service();
    if (size > TERM_READ_BUF)
        size = TERM_READ_BUF;
    static unsigned char ipc_buf[TERM_READ_BUF];
    accept_string_item(ipc_buf, sizeof(ipc_buf));
    L4_load_mr(
        TERM_READ_OP,
        (L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = TERM_READ}.raw);
    L4_load_mr(TERM_READ_FLAGS, 0);
    L4_load_mr(TERM_READ_SIZE, size);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(server, server, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != TERM_READ_RET)
    {
        errno = EIO;
        return -1;
    }
    struct L4_simple_string_item item;
    L4_store_string_item(TERM_READ_RET_STR, &item);
    if (item.length > size)
        item.length = size;
    memcpy(buf, ipc_buf, item.length);
    return (int)item.length;
}

/* ----- VFS client protocol (lib/vfs/include/vfs.h) ----- */

static int vfs_open_root(L4_thread_id server, int fd)
{
    accept_nothing();
    L4_load_mr(
        VFS_OPENROOT_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = VFS_OPENROOT}.raw);
    L4_load_mr(VFS_OPENROOT_FD, (unsigned)fd);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(server, server, L4_timeouts(L4_never, L4_never), &from);
    return !L4_ipc_failed(tag) && tag.label == VFS_OPENROOT_RET ? 0 : -1;
}

static int vfs_open_at(L4_thread_id server, int dir_fd, int new_fd,
                       const char *component, size_t component_len)
{
    accept_nothing();
    const struct L4_simple_string_item item = {.c = 0,
                                               .type = L4_data_type_string_item,
                                               .compound = 0,
                                               .length = component_len,
                                               .ptr = (unsigned)component};
    L4_load_mr(
        VFS_OPENAT_OP,
        (L4_msg_tag_t){.u = 2, .t = 2, .flags = 0, .label = VFS_OPENAT}.raw);
    L4_load_mr(VFS_OPENAT_FD, (unsigned)dir_fd);
    L4_load_mr(VFS_OPENAT_NEWFD, (unsigned)new_fd);
    L4_load_string_item(VFS_OPENAT_STR, &item);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(server, server, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag))
    {
        errno = EIO;
        return -1;
    }
    if (tag.label == VFS_ERROR)
    {
        unsigned err;
        L4_store_mr(VFS_ERROR_RET_ERRNO, &err);
        errno = (int)err;
        return -1;
    }
    if (tag.label != VFS_OPENAT_RET)
    {
        errno = EIO;
        return -1;
    }
    return 0;
}

static int vfs_close_fd(L4_thread_id server, int fd)
{
    accept_nothing();
    L4_load_mr(
        VFS_CLOSE_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = VFS_CLOSE}.raw);
    L4_load_mr(VFS_CLOSE_FD, (unsigned)fd);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(server, server, L4_timeouts(L4_never, L4_never), &from);
    return !L4_ipc_failed(tag) && tag.label == VFS_CLOSE_RET ? 0 : -1;
}

static int vfs_stat_fd(L4_thread_id server, int fd, unsigned *type,
                       size_t *size)
{
    /* The stat reply carries the file name as a trailing string item
     * (tag t = 2), so the acceptor must accept string items even though
     * only type and size are needed here; without it the kernel refuses
     * the reply with a message-overflow IPC error. */
    static char name_buf[VFS_PATH_MAX];
    accept_string_item(name_buf, sizeof(name_buf));
    L4_load_mr(
        VFS_STAT_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = VFS_STAT}.raw);
    L4_load_mr(VFS_STAT_FD, (unsigned)fd);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(server, server, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != VFS_STAT_RET)
        return -1;
    L4_store_mr(VFS_STAT_RET_TYPE, type);
    L4_store_mr(VFS_STAT_RET_SIZE, size);
    return 0;
}

/* Returns bytes read (0 at end of file), or -1 on error. */
static int vfs_read_fd(L4_thread_id server, int fd, size_t offset,
                       unsigned char *buf, size_t size)
{
    static unsigned char ipc_buf[VFS_READ_BUF];
    if (size > sizeof(ipc_buf))
        size = sizeof(ipc_buf);
    accept_string_item(ipc_buf, sizeof(ipc_buf));
    L4_load_mr(
        VFS_READ_OP,
        (L4_msg_tag_t){.u = 3, .t = 0, .flags = 0, .label = VFS_READ}.raw);
    L4_load_mr(VFS_READ_FD, (unsigned)fd);
    L4_load_mr(VFS_READ_OFFSET, offset);
    L4_load_mr(VFS_READ_SIZE, size);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(server, server, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag))
    {
        errno = EIO;
        return -1;
    }
    if (tag.label == VFS_ERROR)
    {
        unsigned err;
        L4_store_mr(VFS_ERROR_RET_ERRNO, &err);
        errno = (int)err;
        return -1;
    }
    if (tag.label != VFS_READ_RET)
    {
        errno = EIO;
        return -1;
    }
    struct L4_simple_string_item item;
    L4_store_string_item(VFS_READ_RET_CONTENT, &item);
    if (item.length > size)
        item.length = size;
    memcpy(buf, ipc_buf, item.length);
    return (int)item.length;
}

/* ----- newlib syscall stubs ----- */

int _write(int fd, const void *buf, size_t count)
{
    if (fd >= 0 && fd < FIRST_VFS_FD)
    {
        if (fd == 0)
        {
            errno = EBADF;
            return -1;
        }
        if (term_write_all(buf, count) != 0)
            return -1;
        return (int)count;
    }
    if (fd >= FIRST_VFS_FD && fd < MAX_FDS && fd_table[fd].kind == FD_VFS)
    {
        /* The romfs VFS is read-only; the server answers VFS_WRITE with
         * EROFS for every file, so short-circuit here. */
        errno = EROFS;
        return -1;
    }
    errno = EBADF;
    return -1;
}

int _read(int fd, void *buf, size_t count)
{
    if (count == 0)
        return 0;
    if (fd == 0)
    {
        /* Blocking read: wait until at least one byte arrives. */
        int n;
        do
        {
            n = term_read_some(buf, count);
            if (n < 0)
                return -1;
            if (n == 0)
                L4_yield();
        } while (n == 0);
        return n;
    }
    if (fd >= FIRST_VFS_FD && fd < MAX_FDS && fd_table[fd].kind == FD_VFS)
    {
        struct fd_entry *const entry = &fd_table[fd];
        if (entry->is_dir)
        {
            errno = EISDIR;
            return -1;
        }
        size_t total = 0;
        while (total < count)
        {
            const int n =
                vfs_read_fd(entry->server, entry->vfs_fd, entry->offset,
                            (unsigned char *)buf + total, count - total);
            if (n < 0)
                return -1;
            if (n == 0)
                break; /* end of file */
            entry->offset += (size_t)n;
            total += (size_t)n;
        }
        return (int)total;
    }
    errno = EBADF;
    return -1;
}

int _open(const char *path, int flags, int mode)
{
    (void)mode;
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC)) != 0)
    {
        /* The romfs VFS is read-only. */
        errno = EROFS;
        return -1;
    }
    int slot = -1;
    for (int i = FIRST_VFS_FD; i < MAX_FDS; ++i)
    {
        if (fd_table[i].kind == FD_FREE)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        errno = EMFILE;
        return -1;
    }
    const size_t path_len = strlen(path);
    if (path_len == 0 || path_len >= PATH_MAX_LOCAL)
    {
        errno = ENAMETOOLONG;
        return -1;
    }
    const L4_thread_id server = romfs_service();

    /* Walk the path component by component; the VFS openat operation
     * resolves exactly one component per call (lib/romfs/romfs.c
     * romfs_openat strcmp()s the whole name against one directory entry). */
    char component[VFS_COMPONENT_MAX + 1];
    int cur_fd = VFS_FD_ROOT;
    int next_fd = VFS_FD_WALK_A;
    if (vfs_open_root(server, cur_fd) != 0)
    {
        errno = EIO;
        return -1;
    }
    const char *p = path;
    while (*p == '/')
        ++p;
    int final_fd = -1;
    while (*p)
    {
        const char *slash = strchr(p, '/');
        const size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0 || len > VFS_COMPONENT_MAX)
        {
            errno = ENAMETOOLONG;
            vfs_close_fd(server, cur_fd);
            return -1;
        }
        memcpy(component, p, len);
        const int is_last = slash == NULL;
        const int target = is_last ? VFS_FD_FILE_BASE + slot : next_fd;
        if (vfs_open_at(server, cur_fd, target, component, len) != 0)
        {
            vfs_close_fd(server, cur_fd);
            return -1;
        }
        if (!is_last)
        {
            vfs_close_fd(server, cur_fd);
            cur_fd = next_fd;
            next_fd =
                (next_fd == VFS_FD_WALK_A) ? VFS_FD_WALK_B : VFS_FD_WALK_A;
            p = slash + 1;
            while (*p == '/')
                ++p;
            continue;
        }
        final_fd = target;
        vfs_close_fd(server, cur_fd);
        break;
    }
    if (final_fd < 0)
    {
        /* Path was "/" (or all slashes): the root directory itself. */
        final_fd = cur_fd;
    }

    unsigned type;
    size_t size;
    if (vfs_stat_fd(server, final_fd, &type, &size) != 0)
    {
        vfs_close_fd(server, final_fd);
        errno = EIO;
        return -1;
    }
    fd_table[slot] = (struct fd_entry){.kind = FD_VFS,
                                       .server = server,
                                       .vfs_fd = final_fd,
                                       .offset = 0,
                                       .size = size,
                                       .is_dir = type == VFS_FT_DIRECTORY};
    return slot;
}

int _close(int fd)
{
    if (fd >= 0 && fd < FIRST_VFS_FD)
        return 0; /* never close the terminal fds */
    if (fd >= FIRST_VFS_FD && fd < MAX_FDS && fd_table[fd].kind == FD_VFS)
    {
        const struct fd_entry entry = fd_table[fd];
        fd_table[fd].kind = FD_FREE;
        if (vfs_close_fd(entry.server, entry.vfs_fd) != 0)
        {
            errno = EIO;
            return -1;
        }
        return 0;
    }
    errno = EBADF;
    return -1;
}

off_t _lseek(int fd, off_t offset, int whence)
{
    if (fd >= FIRST_VFS_FD && fd < MAX_FDS && fd_table[fd].kind == FD_VFS)
    {
        struct fd_entry *const entry = &fd_table[fd];
        long base;
        switch (whence)
        {
        case SEEK_SET:
            base = 0;
            break;
        case SEEK_CUR:
            base = (long)entry->offset;
            break;
        case SEEK_END:
            base = (long)entry->size;
            break;
        default:
            errno = EINVAL;
            return -1;
        }
        const long new_offset = base + (long)offset;
        if (new_offset < 0)
        {
            errno = EINVAL;
            return -1;
        }
        entry->offset = (size_t)new_offset;
        return (off_t)new_offset;
    }
    if (fd >= 0 && fd < FIRST_VFS_FD)
    {
        errno = ESPIPE;
        return -1;
    }
    errno = EBADF;
    return -1;
}

int _fstat(int fd, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    if (fd >= 0 && fd < FIRST_VFS_FD)
    {
        st->st_mode = S_IFCHR | 0666;
        st->st_blksize = TERM_READ_BUF;
        return 0;
    }
    if (fd >= FIRST_VFS_FD && fd < MAX_FDS && fd_table[fd].kind == FD_VFS)
    {
        const struct fd_entry *const entry = &fd_table[fd];
        st->st_mode = (entry->is_dir ? S_IFDIR | 0555 : S_IFREG | 0444);
        st->st_size = (off_t)entry->size;
        st->st_blksize = 512;
        return 0;
    }
    errno = EBADF;
    return -1;
}

int _stat(const char *path, struct stat *st)
{
    const int fd = _open(path, O_RDONLY, 0);
    if (fd < 0)
        return -1;
    const int ret = _fstat(fd, st);
    const int saved_errno = errno;
    _close(fd);
    errno = saved_errno;
    return ret;
}

/* _isatty is intentionally NOT defined here: newlib's libc provides it
 * (libc/posix/_isatty.c, a fstat-based implementation that works through
 * this layer's _fstat). */

__attribute__((noreturn)) void _exit(int status)
{
    (void)status;
    /* Delete our own thread; same pattern as usr/root/romfs_server.c
     * delete_romfs_thread(). */
    L4_thread_control(L4_my_global_id(), L4_NILTHREAD, (L4_thread_id)-1,
                      (L4_thread_id)-1, (void *)-1);
    while (1)
        L4_yield();
}

int _kill(int pid, int sig)
{
    if (pid == (int)L4_my_global_id())
        _exit(sig);
    errno = ESRCH;
    return -1;
}

int _getpid(void) { return (int)L4_my_global_id(); }

void *_sbrk(ptrdiff_t incr)
{
    (void)incr;
    /* sbrk's contiguous-growth semantics cannot be provided on this
     * platform; dynamic memory goes through mmap (memory.c) and the
     * malloc implementation built on top of it. */
    errno = ENOMEM;
    return (void *)-1;
}

clock_t _times(struct tms *buf)
{
    (void)buf;
    errno = ENOSYS;
    return (clock_t)-1;
}

int _gettimeofday(struct timeval *tv, void *tz)
{
    (void)tv;
    (void)tz;
    errno = ENOSYS;
    return -1;
}

int _link(const char *oldpath, const char *newpath)
{
    (void)oldpath;
    (void)newpath;
    errno = EROFS;
    return -1;
}

int _unlink(const char *path)
{
    (void)path;
    errno = EROFS;
    return -1;
}

int _mkdir(const char *path, mode_t mode)
{
    (void)path;
    (void)mode;
    errno = EROFS;
    return -1;
}

int _rename(const char *oldpath, const char *newpath)
{
    (void)oldpath;
    (void)newpath;
    errno = EROFS;
    return -1;
}

int _fcntl(int fd, int cmd, int arg)
{
    (void)fd;
    (void)cmd;
    (void)arg;
    errno = ENOSYS;
    return -1;
}

int _getentropy(void *buf, size_t buflen)
{
    (void)buf;
    (void)buflen;
    errno = ENOSYS;
    return -1;
}
