#include "spawn.h"
#include "exec.h"
#include "memory.h"
#include "variables.h"
#include <errno.h>
#include <l4/errors.h>
#include <l4/ipc.h>
#include <l4/schedule.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <root.h>
#include <string.h>
#include <vfs/client.h>

/* Table mapping spawned child TIDs to the thread that requested the spawn.
 * Used to forward ROOT_EXIT_NOTIFY from the child (which sends it to its
 * pager, root) to the original requester (e.g. bsh). */
#define MAX_SPAWN_TRACKED 16
static struct
{
    L4_thread_id child;
    L4_thread_id requester;
} spawn_table[MAX_SPAWN_TRACKED];

static int spawn_table_find(L4_thread_id child)
{
    for (int i = 0; i < MAX_SPAWN_TRACKED; ++i)
    {
        if (spawn_table[i].child == child)
            return i;
    }
    return -1;
}
static int spawn_table_add(L4_thread_id child, L4_thread_id requester)
{
    for (int i = 0; i < MAX_SPAWN_TRACKED; ++i)
    {
        if (spawn_table[i].child == L4_NILTHREAD)
        {
            spawn_table[i].child = child;
            spawn_table[i].requester = requester;
            return 0;
        }
    }
    return -1;
}

static void spawn_table_remove(int idx)
{
    spawn_table[idx].child = L4_NILTHREAD;
    spawn_table[idx].requester = L4_NILTHREAD;
}

/* Table mapping raw-lifecycle child TIDs (ROOT_THREAD_CREATE) to their
 * requester, used to authorize ROOT_THREAD_DELETE. Defined here so
 * init_spawn_tracking() can clear it; the helpers live with the
 * handlers below. */
#define THREAD_OP_MAX_TRACKED 16
static struct
{
    L4_thread_id child;
    L4_thread_id requester;
} thread_op_table[THREAD_OP_MAX_TRACKED];

void init_spawn_tracking(void)
{
    for (int i = 0; i < MAX_SPAWN_TRACKED; ++i)
    {
        spawn_table[i].child = L4_NILTHREAD;
        spawn_table[i].requester = L4_NILTHREAD;
    }
    for (int i = 0; i < THREAD_OP_MAX_TRACKED; ++i)
    {
        thread_op_table[i].child = L4_NILTHREAD;
        thread_op_table[i].requester = L4_NILTHREAD;
    }
}

/* Handle a ROOT_SPAWN/ROOT_PRIVLOAD request.  The requester sends the
 * program path as untyped words in MR1..MRu (NUL-terminated, max
 * VFS_PATH_MAX bytes).  We resolve the path via the romfs server, load
 * the executable, record the requester for exit forwarding, and reply
 * with the child TID.
 *
 * ROOT_SPAWN loads the program into a fresh unprivileged address space;
 * ROOT_PRIVLOAD loads it into root's own address space (privileged
 * thread, L4 X.2 p.7).  A privileged spawn is only honored when the
 * requester is itself a thread root started via a privload -- privilege
 * delegations flow from the inittab's privload lines as a capability,
 * so an unprivileged requester cannot elevate itself or others.
 *
 * Path format: "bin/hello", "/bin/hello", or nested paths like
 * "libexec/tests/itest_thread" (arbitrary depth supported).
 */
void handle_ipc_spawn(L4_msg_tag_t msg_tag, L4_thread_id from, bool privileged)
{
    char path[VFS_PATH_MAX];
    unsigned path_len = 0;

    if (privileged && !root_thread_is_privileged(from))
    {
        L4_msg_tag_t reply = {.u = 1, .t = 0, .flags = 0, .label = ROOT_ERROR};
        L4_load_mr(0, reply.raw);
        L4_load_mr(1, EPERM);
        return;
    }

    path[0] = '\0';
    /* Read path from untyped words MR1..MRu */
    for (unsigned i = 1; i <= msg_tag.u && path_len < VFS_PATH_MAX - 1; ++i)
    {
        unsigned word;
        L4_store_mr(i, &word);
        memcpy(path + path_len, &word, sizeof(word));
        path_len += sizeof(word);
    }
    path[VFS_PATH_MAX - 1] = '\0';

    /* Find actual string length (NUL-terminated) */
    path_len = strlen(path);
    if (path_len == 0)
    {
        goto error;
    }

    /* Skip leading slash if present */
    const char *component = path;
    if (*component == '/')
        ++component;

    /* Walk path components iteratively, ping-ponging between two fds.
     * fds 6 and 7 are used (OTHER_FD_START from config.c; fds 3-5 are
     * ROOT_FD/ETC_FD/INITTAB_FD). */
    int cur_fd = 6;
    int next_fd = 7;
    if (!open_root_fd(romfs_thread_id, cur_fd))
        goto error;

    const char *ptr = component;
    while (1)
    {
        /* Find end of current component */
        const char *end = ptr;
        while (*end != '\0' && *end != '/')
            ++end;
        const size_t comp_len = (size_t)(end - ptr);
        if (comp_len == 0)
        {
            close(romfs_thread_id, cur_fd);
            goto error;
        }

        /* Open this component relative to cur_fd */
        if (!open_at(romfs_thread_id, cur_fd, next_fd, ptr, comp_len))
        {
            close(romfs_thread_id, cur_fd);
            goto error;
        }

        /* Move to the newly opened fd */
        close(romfs_thread_id, cur_fd);
        const int tmp = cur_fd;
        cur_fd = next_fd;
        next_fd = tmp;

        /* Advance past any slashes */
        ptr = end;
        while (*ptr == '/')
            ++ptr;
        if (*ptr == '\0')
            break; /* done: cur_fd is the target file */
    }

    const int result_fd = cur_fd;
    static char filename_buf[VFS_PATH_MAX];
    struct vfs_stat_result file_stat =
        stat(romfs_thread_id, result_fd, filename_buf);
    if (!file_stat.success)
    {
        close(romfs_thread_id, result_fd);
        goto error;
    }

    struct map_result exe_mapping =
        map(romfs_thread_id, result_fd, 0, file_stat.size);
    close(romfs_thread_id, result_fd);
    if (L4_is_nil_fpage(exe_mapping.fpage))
    {
        goto error;
    }

    L4_thread_id child = load_executable(exe_mapping.addr, path, privileged);
    if (child == L4_NILTHREAD)
    {
        goto error;
    }

    /* Record requester for exit forwarding */
    spawn_table_add(child, from);

    /* Reply with child TID */
    L4_msg_tag_t reply = {.u = 1, .t = 0, .flags = 0, .label = ROOT_SPAWN_RET};
    L4_load_mr(0, reply.raw);
    L4_load_mr(1, (unsigned)child);
    return;

error:
    {
        L4_msg_tag_t reply = {.u = 1, .t = 0, .flags = 0, .label = ROOT_ERROR};
        L4_load_mr(0, reply.raw);
        L4_load_mr(1, ENOENT);
    }
}

/* Handle a ROOT_EXIT_NOTIFY from an exiting child.  MR1 carries the exit
 * code.  Look up the original spawn requester and forward the exit code
 * to them.  Returns the requester TID (to send the reply to) or
 * L4_NILTHREAD if no requester is tracked. */
L4_thread_id handle_ipc_exit_notify(L4_msg_tag_t msg_tag, L4_thread_id from,
                                    unsigned *exit_code_out)
{
    unsigned exit_code = 0;
    if (msg_tag.u >= 1)
    {
        L4_store_mr(1, &exit_code);
    }
    *exit_code_out = exit_code;

    int idx = spawn_table_find(from);
    if (idx < 0)
    {
        return L4_NILTHREAD;
    }
    L4_thread_id requester = spawn_table[idx].requester;
    spawn_table_remove(idx);
    return requester;
}

/* ----- raw thread lifecycle ops -----------------------------------------
 *
 * Unprivileged threads may not invoke ThreadControl/SpaceControl
 * themselves (L4 X.2 §2.4/§2.5: both [Privileged Systemcall]), so the
 * test framework and suites that need raw children ask root to perform
 * the narrow lifecycle operations below. Root picks every
 * protection-relevant parameter itself: in fresh-AS mode the child's
 * UTCB area comes from root's own page pool (no requester-supplied
 * fpages, so the ops cannot become a confused-deputy mapping or
 * kernel-write primitive), and in caller-AS mode the kernel validates
 * the UTCB location against the requester's own UTCB area. Root also
 * enforces that the destination thread does not exist yet and is
 * numbered above the requester (the framework's id convention:
 * own thread no + stride * slot). */

static int thread_op_find(L4_thread_id child, L4_thread_id requester)
{
    for (int i = 0; i < THREAD_OP_MAX_TRACKED; ++i)
    {
        if (thread_op_table[i].child == child &&
            (requester == L4_NILTHREAD ||
             thread_op_table[i].requester == requester))
            return i;
    }
    return -1;
}

static int thread_op_add(L4_thread_id child, L4_thread_id requester)
{
    for (int i = 0; i < THREAD_OP_MAX_TRACKED; ++i)
    {
        if (thread_op_table[i].child == L4_NILTHREAD)
        {
            thread_op_table[i].child = child;
            thread_op_table[i].requester = requester;
            return 0;
        }
    }
    return -1;
}

static void thread_op_remove(int idx)
{
    thread_op_table[idx].child = L4_NILTHREAD;
    thread_op_table[idx].requester = L4_NILTHREAD;
}

static void thread_create_error(unsigned err)
{
    L4_msg_tag_t reply = {.u = 1, .t = 0, .flags = 0, .label = ROOT_ERROR};
    L4_load_mr(0, reply.raw);
    L4_load_mr(1, err);
}

/* True when no thread with id `dest` exists (read-only Schedule probe:
 * a nonexistent dest fails with L4_tstate_error + invalid_thread). */
static bool thread_id_free(L4_thread_id dest)
{
    unsigned old_ctrl;
    const unsigned tstate = L4_schedule(dest, (unsigned)-1, (unsigned)-1,
                                        (unsigned)-1, (unsigned)-1, &old_ctrl);
    return tstate == L4_tstate_error &&
           L4_error_code() == L4_error_invalid_thread;
}

void handle_ipc_thread_create(L4_msg_tag_t msg_tag, L4_thread_id from)
{
    if (msg_tag.u != 3 || msg_tag.t != 0)
    {
        thread_create_error(EINVAL);
        return;
    }
    unsigned dest_raw, mode, utcb_loc;
    L4_store_mr(root_thread_create_dest, &dest_raw);
    L4_store_mr(root_thread_create_mode, &mode);
    L4_store_mr(root_thread_create_utcb, &utcb_loc);
    const L4_thread_id dest = (L4_thread_id)dest_raw;

    if (L4_is_nil_thread(dest) || L4_thread_no(dest) <= L4_thread_no(from) ||
        !thread_id_free(dest))
    {
        thread_create_error(EPERM);
        return;
    }
    if (mode != ROOT_THREAD_CREATE_CALLER_AS &&
        mode != ROOT_THREAD_CREATE_FRESH_AS)
    {
        thread_create_error(EINVAL);
        return;
    }

    if (mode == ROOT_THREAD_CREATE_CALLER_AS)
    {
        /* The child joins the requester's address space; the kernel
         * validates the UTCB location against that AS's UTCB area.
         * Scheduler and pager are the requester. The create path does
         * not initialize the UTCB, so re-invoke thread-control: the
         * modify path calls write_utcb(). */
        if (L4_thread_control(dest, from, from, from, (void *)utcb_loc) != 1 ||
            L4_thread_control(dest, from, from, from, (void *)utcb_loc) != 1)
        {
            thread_create_error(EFAULT);
            return;
        }
        if (thread_op_add(dest, from) != 0)
        {
            L4_thread_control(dest, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                              (void *)-1);
            thread_create_error(ENOMEM);
            return;
        }
        L4_msg_tag_t reply = {
            .u = 2, .t = 0, .flags = 0, .label = ROOT_THREAD_CREATE_RET};
        L4_load_mr(0, reply.raw);
        L4_load_mr(root_thread_create_ret_status, 1);
        L4_load_mr(root_thread_create_ret_dest, (unsigned)dest);
        return;
    }

    /* Fresh-AS mode: root picks the UTCB area from its own page pool
     * and configures the new address space itself (privileged
     * SpaceControl). The kernel pins the KIP area to its own KIP
     * fpage; the UTCB area is mapped with fixed R|W rights into the
     * fresh (unprivileged) AS. */
    void *const page = alloc_pages_aligned(1, 9);
    if (page == NULL)
    {
        thread_create_error(ENOMEM);
        return;
    }
    if (mem_record_add(dest, page, 1, MEM_RECORD_SEGMENT) != 0)
    {
        free_pages(page, 1);
        thread_create_error(ENOMEM);
        return;
    }
    if (L4_thread_control(dest, dest, from, from, page) != 1)
    {
        mem_reclaim_owner(dest);
        thread_create_error(EFAULT);
        return;
    }
    unsigned old_ctrl;
    const L4_fpage_t kip_area =
        L4_fpage_add_rights(L4_fpage_log2((unsigned)the_kip, 10), L4_readable);
    const L4_fpage_t utcb_area = L4_fpage_add_rights(
        L4_fpage_log2((unsigned)page, 9), L4_readable | L4_writable);
    if (L4_space_control(dest, 0, kip_area, utcb_area, L4_NILTHREAD,
                         &old_ctrl) != 1)
    {
        L4_thread_control(dest, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1);
        mem_reclaim_owner(dest);
        thread_create_error(EFAULT);
        return;
    }
    if (thread_op_add(dest, from) != 0)
    {
        L4_thread_control(dest, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1);
        mem_reclaim_owner(dest);
        thread_create_error(ENOMEM);
        return;
    }
    L4_msg_tag_t reply = {
        .u = 3, .t = 0, .flags = 0, .label = ROOT_THREAD_CREATE_RET};
    L4_load_mr(0, reply.raw);
    L4_load_mr(root_thread_create_ret_status, 1);
    L4_load_mr(root_thread_create_ret_dest, (unsigned)dest);
    L4_load_mr(root_thread_create_ret_utcb, (unsigned)page);
}

void handle_ipc_thread_delete(L4_msg_tag_t msg_tag, L4_thread_id from)
{
    if (msg_tag.u != 1 || msg_tag.t != 0)
    {
        thread_create_error(EINVAL);
        return;
    }
    unsigned dest_raw;
    L4_store_mr(1, &dest_raw);
    const L4_thread_id dest = (L4_thread_id)dest_raw;

    /* Only honor deletes of threads root created for THIS requester. */
    const int idx = thread_op_find(dest, from);
    if (idx < 0)
    {
        thread_create_error(EPERM);
        return;
    }
    if (L4_thread_control(dest, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1) != 1)
    {
        thread_create_error(EFAULT);
        return;
    }
    /* Reclaim what root handed out for the child (the fresh-AS UTCB
     * pool page; no-op for caller-AS children, which hold no records)
     * and drop the ownership record. The kernel frees the child's
     * address space itself when its last thread dies. */
    mem_reclaim_owner(dest);
    thread_op_remove(idx);
    L4_msg_tag_t reply = {
        .u = 1, .t = 0, .flags = 0, .label = ROOT_THREAD_DELETE_RET};
    L4_load_mr(0, reply.raw);
    L4_load_mr(1, 1);
}
