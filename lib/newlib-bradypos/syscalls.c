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
 *   - dirent (opendir/readdir/closedir/...) IS implemented on top of
 *     the VFS readdir operation, but from a STATIC pool of DIR streams
 *     (DIR_POOL_SIZE below) because malloc is unavailable until the
 *     kernel delivers grant items; scandir/alphasort are NOT provided
 *     (they need malloc);
 *   - _sbrk always fails with ENOMEM: sbrk's contiguous-growth semantics
 *     cannot be provided on this platform. Dynamic memory goes through
 *     mmap (see memory.c) and the malloc implementation built on it;
 *   - _times/_gettimeofday are ENOSYS stubs (no wall clock yet).
 */

#include "svc.h"
#include <dirent.h>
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
    /** Concurrent directory streams (static DIR pool, see the dirent
     *  section at the end of this file). */
    DIR_POOL_SIZE = 4,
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
    unsigned zero_replies = 0;
    unsigned long stall_start = 0;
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
            /* 0-byte reply is transient (TX FIFO still full -- the
             * server's TX path is non-blocking): yield and retry within
             * the time-based budget of include/term.h, before failing
             * with EIO instead of silently dropping output. */
            if (zero_replies == 0)
                stall_start = (unsigned long)L4_system_clock().raw;
            ++zero_replies;
            if (term_write_retry_exhausted(zero_replies, stall_start))
            {
                errno = EIO;
                return -1;
            }
            L4_yield();
            continue;
        }
        zero_replies = 0;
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

/* Reads the directory entry at `offset` (0 = first entry) of the
 * directory open as `fd`. On success returns 0, fills type/size/
 * next_offset and delivers the NUL-terminated entry name into `name`
 * (via the string acceptor). next_offset == 0 marks the LAST entry --
 * the client must then stop instead of requesting offset 0 again (which
 * would restart the listing). Returns -1 on error with errno set. */
static int vfs_readdir_fd(L4_thread_id server, int fd, size_t offset,
                          char *name, size_t name_size, unsigned *type,
                          size_t *size, size_t *next_offset)
{
    accept_string_item(name, name_size);
    L4_load_mr(
        VFS_READDIR_OP,
        (L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = VFS_READDIR}.raw);
    L4_load_mr(VFS_READDIR_FD, (unsigned)fd);
    L4_load_mr(VFS_READDIR_OFFSET, offset);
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
    if (tag.label != VFS_READDIR_RET || tag.u != 3 || tag.t != 2)
    {
        errno = EIO;
        return -1;
    }
    struct L4_simple_string_item item;
    L4_store_string_item(VFS_READDIR_RET_NAME, &item);
    if (item.length == 0 || item.length > name_size)
    {
        errno = EIO;
        return -1;
    }
    name[item.length - 1] = '\0'; /* the server sends the NUL; make sure */
    L4_store_mr(VFS_READDIR_RET_TYPE, type);
    L4_store_mr(VFS_READDIR_RET_SIZE, size);
    L4_store_mr(VFS_READDIR_RET_OFF_NEXT, next_offset);
    return 0;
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
    /* Notify the pager (root) of our exit so it can forward the exit code
     * to the thread that spawned us (e.g. bsh via ROOT_SPAWN).  The pager
     * TID is stored in our UTCB by the kernel at thread creation time. */
    const L4_thread_id pager = L4_my_utcb()->t_pager;
    L4_thread_id from;
    if (pager != L4_NILTHREAD)
    {
        L4_set_msg_tag((L4_msg_tag_t){
            .u = 1, .t = 0, .flags = 0, .label = ROOT_EXIT_NOTIFY});
        L4_load_mr(1, (unsigned)status);
        /* Blocking send: the exit code MUST reach root so it can forward
         * it to the spawn requester.  A non-blocking send could silently
         * fail, losing the exit code and hanging the requester. */
        L4_ipc(pager, L4_NILTHREAD, L4_timeouts(L4_never, L4_zero_time), &from);
        /* Root deletes our thread and reclaims our pages when it
         * processes the EXIT_NOTIFY (usr/root/root.c) -- we must NOT
         * delete ourselves here: root frees our stack pages as part of
         * the reclaim, and running on freed pages would corrupt them.
         * Park without burning CPU (blocked receive from ourselves;
         * nobody ever sends to us) until root deletes us. */
        while (1)
            L4_ipc(L4_NILTHREAD, L4_my_global_id(),
                   L4_timeouts(L4_never, L4_never), &from);
    }
    /* No pager to notify: nobody will delete us or reclaim our pages.
     * Park forever without burning CPU (blocked receive from ourselves;
     * nobody ever sends to us). The former self-delete fallback is
     * removed: ThreadControl is a privileged syscall (L4 X.2 p.23), so
     * an unprivileged program could not delete itself anyway, and every
     * in-tree program is spawned by root with root as pager. */
    while (1)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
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

/* ----- directory streams (dirent) ----- */

/* errno bridging: the _underscore stubs above set the GLOBAL errno and
 * newlib's _..._r wrappers copy it into the caller's reent structure.
 * The dirent functions below are called DIRECTLY by programs -- newlib's
 * libc/posix dirent files are not part of this build, so no wrapper
 * exists -- and must therefore publish errno to the reent themselves
 * (that is what the program's <errno.h> macro reads). The helpers keep
 * setting the global errno (this file's convention); the public
 * functions copy it over. */
#define DIRENT_SET_ERRNO(e) (errno = (e), *__errno() = (e))
#define DIRENT_PUBLISH_ERRNO() (*__errno() = errno)

/* Directory streams come from a STATIC pool instead of malloc: the
 * allocator depends on the kernel's grant-item delivery, which is not
 * implemented yet (see memory.c), and directory listing must work
 * without it. DIR_POOL_SIZE streams can be open concurrently; opendir
 * fails with EMFILE when the pool is exhausted. */
struct __dirstream
{
    int fd;              /* newlib fd of the directory, -1 when free */
    size_t offset;       /* VFS readdir offset of the NEXT entry */
    int eof;             /* last entry returned had next_offset == 0 */
    struct dirent entry; /* readdir() result, valid until the next call */
};

static struct __dirstream dir_pool[DIR_POOL_SIZE];

/* The pool lives in .bss (zero-initialized), but fd == 0 is a valid
 * descriptor, so "free" must be -1: initialize once on first use. */
static void dir_pool_init(void)
{
    static int initialized;
    if (initialized)
        return;
    for (unsigned i = 0; i < DIR_POOL_SIZE; ++i)
        dir_pool[i].fd = -1;
    initialized = 1;
}

static struct __dirstream *dir_pool_alloc(void)
{
    dir_pool_init();
    for (unsigned i = 0; i < DIR_POOL_SIZE; ++i)
    {
        if (dir_pool[i].fd < 0)
            return &dir_pool[i];
    }
    return NULL;
}

/* Maps a VFS file type (lib/vfs/include/vfs.h) to a dirent d_type.
 * Hardlinks are not resolved at readdir time, so they (and unknown
 * types) report DT_UNKNOWN. */
static unsigned char vfs_type_to_dt(unsigned type)
{
    switch (type)
    {
    case VFS_FT_REGULAR:
        return DT_REG;
    case VFS_FT_DIRECTORY:
        return DT_DIR;
    case VFS_FT_SYMLINK:
        return DT_LNK;
    default:
        return DT_UNKNOWN;
    }
}

/* Validates that `dirp` is an open pool slot whose fd still belongs to
 * this layer's VFS table (the caller may have close()d the fd behind
 * our back). Returns the fd_table entry, or NULL with errno set. */
static struct fd_entry *dir_fd_entry(struct __dirstream *dirp)
{
    if (dirp == NULL || dirp->fd < 0)
    {
        errno = EBADF;
        return NULL;
    }
    const int fd = dirp->fd;
    if (fd < FIRST_VFS_FD || fd >= MAX_FDS || fd_table[fd].kind != FD_VFS)
    {
        errno = EBADF;
        return NULL;
    }
    return &fd_table[fd];
}

DIR *opendir(const char *path)
{
    const int fd = _open(path, O_RDONLY, 0);
    if (fd < 0)
    {
        DIRENT_PUBLISH_ERRNO(); /* errno set by _open */
        return NULL;
    }
    struct stat st;
    if (_fstat(fd, &st) != 0)
    {
        const int saved = errno;
        _close(fd);
        DIRENT_SET_ERRNO(saved);
        return NULL;
    }
    if (!S_ISDIR(st.st_mode))
    {
        _close(fd);
        DIRENT_SET_ERRNO(ENOTDIR);
        return NULL;
    }
    struct __dirstream *const dirp = dir_pool_alloc();
    if (dirp == NULL)
    {
        _close(fd);
        DIRENT_SET_ERRNO(EMFILE);
        return NULL;
    }
    dirp->fd = fd;
    dirp->offset = 0;
    dirp->eof = 0;
    return dirp;
}

DIR *fdopendir(int fd)
{
    /* fdopendir takes ownership of `fd` only on success; on failure the
     * caller keeps it (POSIX). */
    if (fd < FIRST_VFS_FD || fd >= MAX_FDS || fd_table[fd].kind != FD_VFS)
    {
        DIRENT_SET_ERRNO(EBADF);
        return NULL;
    }
    if (!fd_table[fd].is_dir)
    {
        DIRENT_SET_ERRNO(ENOTDIR);
        return NULL;
    }
    struct __dirstream *const dirp = dir_pool_alloc();
    if (dirp == NULL)
    {
        DIRENT_SET_ERRNO(EMFILE);
        return NULL;
    }
    dirp->fd = fd;
    dirp->offset = 0;
    dirp->eof = 0;
    return dirp;
}

struct dirent *readdir(DIR *dirp)
{
    struct fd_entry *const fde = dir_fd_entry(dirp);
    if (fde == NULL)
    {
        DIRENT_PUBLISH_ERRNO(); /* set by dir_fd_entry */
        return NULL;
    }
    if (dirp->eof)
        return NULL; /* end of directory; errno stays unchanged */
    unsigned type;
    size_t size;
    size_t next;
    if (vfs_readdir_fd(fde->server, fde->vfs_fd, dirp->offset,
                       dirp->entry.d_name, sizeof(dirp->entry.d_name), &type,
                       &size, &next) != 0)
    {
        DIRENT_PUBLISH_ERRNO(); /* set by the helper */
        return NULL;
    }
    dirp->entry.d_ino = (unsigned long)dirp->offset;
    dirp->entry.d_reclen = (unsigned short)(offsetof(struct dirent, d_name) +
                                            strlen(dirp->entry.d_name) + 1);
    dirp->entry.d_type = vfs_type_to_dt(type);
    dirp->offset = next;
    if (next == 0)
        dirp->eof = 1; /* last entry; the next call returns NULL */
    /* d_off is the seekdir() cookie for the position after this entry:
     * the same value telldir() returns now. */
    dirp->entry.d_off = (off_t)(dirp->eof ? -1 : (long)dirp->offset);
    return &dirp->entry;
}

int readdir_r(DIR *dirp, struct dirent *entry, struct dirent **result)
{
    errno = 0;
    *__errno() = 0;
    struct dirent *const de = readdir(dirp);
    if (de == NULL)
    {
        *result = NULL;
        /* 0 at end of directory, the error number otherwise (readdir
         * published it to the reent). */
        return *__errno();
    }
    /* Explicit memcpy, not a struct assignment: GCC's LTO lowers a
     * struct copy to a memcpy call generated at LINK time, after the
     * archive rescan group has already run, so that late reference
     * cannot be resolved (undefined reference to memcpy when linking
     * with -flto). An explicit call is a compile-time reference and
     * resolves normally. */
    memcpy(entry, de, sizeof *entry);
    *result = entry;
    return 0;
}

void rewinddir(DIR *dirp)
{
    if (dirp == NULL || dirp->fd < 0)
        return;
    dirp->offset = 0;
    dirp->eof = 0;
}

void seekdir(DIR *dirp, long loc)
{
    if (dirp == NULL || dirp->fd < 0)
        return;
    if (loc < 0)
    {
        /* Negative cookies mean "end of directory" (see telldir). */
        dirp->offset = 0;
        dirp->eof = 1;
    }
    else
    {
        dirp->offset = (size_t)loc;
        dirp->eof = 0;
    }
}

long telldir(DIR *dirp)
{
    if (dirp == NULL || dirp->fd < 0)
    {
        DIRENT_SET_ERRNO(EBADF);
        return -1;
    }
    /* Cookie scheme: 0 = start of the directory, a positive VFS offset
     * = mid-directory, -1 = end of directory. This makes
     * seekdir(dir, telldir(dir)) an exact save/restore, including at
     * the end (offset 0 alone would alias "start" and "end"). */
    return dirp->eof ? -1 : (long)dirp->offset;
}

int closedir(DIR *dirp)
{
    if (dirp == NULL || dirp->fd < 0)
    {
        DIRENT_SET_ERRNO(EBADF);
        return -1;
    }
    const int fd = dirp->fd;
    dirp->fd = -1; /* free the pool slot even when _close fails */
    const int ret = _close(fd);
    if (ret != 0)
        DIRENT_PUBLISH_ERRNO(); /* set by _close */
    return ret;
}

int dirfd(DIR *dirp)
{
    if (dirp == NULL || dirp->fd < 0)
    {
        DIRENT_SET_ERRNO(EBADF);
        return -1;
    }
    return dirp->fd;
}

/* BSD alias declared by newlib's <dirent.h> under __BSD_VISIBLE. */
int fdclosedir(DIR *dirp) { return closedir(dirp); }
