#include "spawn.h"
#include "exec.h"
#include "variables.h"
#include <errno.h>
#include <l4/ipc.h>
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

void init_spawn_tracking(void)
{
    for (int i = 0; i < MAX_SPAWN_TRACKED; ++i)
    {
        spawn_table[i].child = L4_NILTHREAD;
        spawn_table[i].requester = L4_NILTHREAD;
    }
}

/* Handle a ROOT_SPAWN request.  The requester sends the program path as
 * untyped words in MR1..MRu (NUL-terminated, max VFS_PATH_MAX bytes).
 * We resolve the path via the romfs server, load the executable, record
 * the requester for exit forwarding, and reply with the child TID.
 *
 * Path format: "bin/hello" or "/bin/hello" (absolute from romfs root).
 * Only single-level paths are supported for now (no nested directories).
 */
void handle_ipc_spawn(L4_msg_tag_t msg_tag, L4_thread_id from)
{
    char path[VFS_PATH_MAX];
    unsigned path_len = 0;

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

    /* Find the first path component (up to next slash or end) */
    const char *slash = component;
    while (*slash != '\0' && *slash != '/')
        ++slash;
    const size_t first_len = (size_t)(slash - component);

    /* For now, only support single-component paths (e.g. "bin/hello"
     * becomes: open "bin", then open "hello" inside it).
     * Two-level paths: dir/file */
    int dir_fd = 3;  /* ROOT_FD */
    int file_fd = 5; /* spare fd */
    if (!open_root_fd(romfs_thread_id, dir_fd))
        goto error;

    int result_fd = -1;

    if (*slash == '/')
    {
        /* Two-level path: dir/file */
        const char *file_component = slash + 1;
        const char *end = file_component;
        while (*end != '\0' && *end != '/')
            ++end;
        const size_t file_len = (size_t)(end - file_component);
        if (file_len == 0)
        {
            close(romfs_thread_id, dir_fd);
            goto error;
        }
        int subdir_fd = file_fd;
        if (!open_at(romfs_thread_id, dir_fd, subdir_fd, component, first_len))
        {
            close(romfs_thread_id, dir_fd);
            goto error;
        }
        int target_fd = file_fd + 1;
        if (!open_at(romfs_thread_id, subdir_fd, target_fd, file_component,
                     file_len))
        {
            close(romfs_thread_id, subdir_fd);
            close(romfs_thread_id, dir_fd);
            goto error;
        }
        close(romfs_thread_id, subdir_fd);
        close(romfs_thread_id, dir_fd);
        result_fd = target_fd;
    }
    else
    {
        /* Single-level path: file at root */
        if (!open_at(romfs_thread_id, dir_fd, file_fd, component, first_len))
        {
            close(romfs_thread_id, dir_fd);
            goto error;
        }
        close(romfs_thread_id, dir_fd);
        result_fd = file_fd;
    }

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

    L4_thread_id child = load_executable(exe_mapping.addr);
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
