#include "builtins.h"
#include "fileio.h"
#include "variables.h"
#include "vfs.h"
#include <l4/ipc.h>
#include <l4/utcb.h>
#include <root.h>
#include <stddef.h>
#include <string.h>
#include <vfs/client.h>

int last_exit_code;

static int open_recursive(int root_fd, const char *absolute_path)
{
    int cur_fd = root_fd;
    int next_fd = TEMP1_FD;

    const char *ptr = absolute_path;
    const char *prev_ptr = absolute_path;
    while (1)
    {
        for (; *ptr && *ptr != '/'; ++ptr)
            ;
        if (!open_at(romfs_service, cur_fd, next_fd, prev_ptr, ptr - prev_ptr))
            return -1;
        {
            const int tmp = cur_fd;
            cur_fd = next_fd;
            next_fd = tmp;
        }
        // Sort out next_fd if neccessary
        if (next_fd == root_fd)
            next_fd = TEMP2_FD;
        else
            close(romfs_service, next_fd);

        while (*ptr == '/')
            ++ptr;
        if (*ptr == '\0')
            return cur_fd;
    }
}

static void handle_cd_builtin(char **cmd)
{
    ++cmd;
    const char *const dir = *cmd++;
    if (dir == NULL || *cmd)
    {
        static const unsigned char usage[] = "Usage: cd <dir>\n";
        term_write(term_service, usage, sizeof usage);
        // TODO: Print error about usage
        last_exit_code = -1;
        return;
    }
    int ret = (*dir == '/') ? open_recursive(ROOT_FD, dir + 1)
                            : open_recursive(WD_FD, dir);
    if (ret == -1)
    {
        static const unsigned char err_msg[] =
            "Could not open target directory\n";
        term_write(term_service, err_msg, sizeof err_msg);
        last_exit_code = -1;
        return;
    }
    close(romfs_service, WD_FD);
    if (!move_fd(romfs_service, ret, WD_FD))
    {
        static const unsigned char err_msg[] =
            "Could not move to target directory\n";
        term_write(term_service, err_msg, sizeof err_msg - 1);
        last_exit_code = -1;
        return;
    }
    last_exit_code = 0;
}

static const struct bsh_builtin cd_builtin = {"cd", handle_cd_builtin};

static void handle_pwd_builtin(char **cmd)
{
    if (cmd[1] != NULL)
    {
        static const unsigned char usage[] = "Usage: pwd\n";
        term_write(term_service, usage, sizeof usage);
        last_exit_code = -1;
        return;
    }
    // TODO: Actually print parent directories
    struct vfs_stat_result stat_res =
        stat(romfs_service, WD_FD, (char *)ipc_buffer);
    if (!stat_res.success)
    {
        static const unsigned char err_msg[] =
            "Internal error: Could not stat current directory\n";
        term_write(term_service, err_msg, sizeof err_msg);
        last_exit_code = -2;
        return;
    }
    static const unsigned char newline[] = "\n";
    term_write(term_service, (unsigned char *)stat_res.file_name,
               strlen(stat_res.file_name));
    term_write(term_service, newline, sizeof newline - 1);
}

static const struct bsh_builtin pwd_builtin = {"pwd", handle_pwd_builtin};

static void handle_ls_builtin(char **cmd)
{
    // TODO: Handle cmd
    (void)cmd;
    // For now we just print the current directory
    struct vfs_stat_result stat_res =
        stat(romfs_service, WD_FD, (char *)ipc_buffer);
    if (!stat_res.success)
    {
        static const unsigned char err_msg[] =
            "Internal error: Could not stat current directory\n";
        term_write(term_service, err_msg, sizeof err_msg);
        last_exit_code = -1;
        return;
    }
    // Consistency check: PWD is a directory
    if (stat_res.type != VFS_FT_DIRECTORY)
    {
        static const unsigned char err_msg[] =
            "Internal error: Current directory is not a directory\n";
        term_write(term_service, err_msg, sizeof err_msg);
        last_exit_code = -1;
        return;
    }
    // offset 0 requests the first entry, and the last entry's next_offset is
    // also 0 (ROMFS_INVALID_FILE), so the loop must stop when the directory
    // is exhausted instead of re-requesting the first entry forever.
    struct dirent_t dirent =
        readdir(romfs_service, WD_FD, 0, (char *)ipc_buffer);
    while (dirent.success)
    {
        static const unsigned char newline[] = "\n";
        term_write(term_service, (unsigned char *)dirent.file_name,
                   strlen(dirent.file_name));
        term_write(term_service, newline, sizeof newline - 1);
        if (dirent.next_offset == 0)
        {
            break;
        }
        dirent = readdir(romfs_service, WD_FD, dirent.next_offset,
                         (char *)ipc_buffer);
    }
    last_exit_code = 0;
}

static const struct bsh_builtin ls_builtin = {"ls", handle_ls_builtin};

/* exec <path> — spawn a program via root's ROOT_SPAWN protocol and wait
 * for it to exit.  The path is sent as untyped words; root resolves it
 * via romfs, loads the ELF, and replies with the child TID.  The child's
 * _exit() sends ROOT_EXIT_NOTIFY to its pager (root), which forwards the
 * exit code to us (the original spawn requester). */
static void handle_exec_builtin(char **cmd)
{
    ++cmd;
    const char *const path = *cmd++;
    if (path == NULL || *cmd)
    {
        static const unsigned char usage[] = "Usage: exec <path>\n";
        term_write(term_service, usage, sizeof usage - 1);
        last_exit_code = -1;
        return;
    }

    const L4_thread_id root_thread = L4_my_utcb()->t_pager;
    const size_t path_len = strlen(path);
    if (path_len == 0 || path_len >= VFS_PATH_MAX)
    {
        static const unsigned char err_msg[] = "Invalid path\n";
        term_write(term_service, err_msg, sizeof err_msg - 1);
        last_exit_code = -1;
        return;
    }

    /* Send ROOT_SPAWN with path as untyped words in MR1.. */
    const unsigned num_words =
        (path_len + sizeof(unsigned) - 1) / sizeof(unsigned);
    if (num_words + 1 > L4_MR_COUNT)
    {
        static const unsigned char err_msg[] = "Path too long\n";
        term_write(term_service, err_msg, sizeof err_msg - 1);
        last_exit_code = -1;
        return;
    }

    L4_msg_tag_t tag = {
        .u = num_words, .t = 0, .flags = 0, .label = ROOT_SPAWN};
    L4_load_mr(0, tag.raw);
    /* Copy path into MRs, padded with zeros */
    char path_buf[VFS_PATH_MAX];
    memset(path_buf, 0, sizeof(path_buf));
    memcpy(path_buf, path, path_len);
    for (unsigned i = 0; i < num_words; ++i)
    {
        unsigned word;
        memcpy(&word, path_buf + i * sizeof(unsigned), sizeof(unsigned));
        L4_load_mr(1 + i, word);
    }

    L4_thread_id from;
    L4_msg_tag_t reply = L4_ipc(root_thread, root_thread,
                                L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(reply) || reply.label == ROOT_ERROR)
    {
        static const unsigned char err_msg[] = "Spawn failed\n";
        term_write(term_service, err_msg, sizeof err_msg - 1);
        last_exit_code = -1;
        return;
    }
    if (reply.label != ROOT_SPAWN_RET || reply.u < 1)
    {
        static const unsigned char err_msg[] = "Invalid spawn reply\n";
        term_write(term_service, err_msg, sizeof err_msg - 1);
        last_exit_code = -1;
        return;
    }

    unsigned child_tid;
    L4_store_mr(1, &child_tid);

    /* Wait for the exit notification forwarded by root */
    L4_msg_tag_t exit_tag = L4_ipc(L4_NILTHREAD, root_thread,
                                   L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(exit_tag) || exit_tag.label != ROOT_EXIT_NOTIFY)
    {
        static const unsigned char err_msg[] = "Exit notification failed\n";
        term_write(term_service, err_msg, sizeof err_msg - 1);
        last_exit_code = -1;
        return;
    }

    unsigned exit_code = 0;
    if (exit_tag.u >= 1)
    {
        L4_store_mr(1, &exit_code);
    }
    last_exit_code = (int)exit_code;
}

static const struct bsh_builtin exec_builtin = {"exec", handle_exec_builtin};

const struct bsh_builtin *builtins[] = {&cd_builtin, &pwd_builtin, &ls_builtin,
                                        &exec_builtin, NULL};
