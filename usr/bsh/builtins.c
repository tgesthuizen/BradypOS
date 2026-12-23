#include "builtins.h"
#include "fileio.h"
#include "variables.h"
#include "vfs.h"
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

const struct bsh_builtin *builtins[] = {&cd_builtin, &pwd_builtin, &ls_builtin,
                                        NULL};
