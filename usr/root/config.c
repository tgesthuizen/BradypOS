#include "config.h"
#include "exec.h"
#include <l4/ipc.h>
#include <l4/schedule.h>
#include <l4/space.h>
#include <stdbool.h>
#include <string.h>
#include <vfs/client.h>

void kill_root_thread();

/* ----- privileged program list (/etc/privileged) --------------------------
 *
 * Programs listed here are spawned inside root's own address space (L4
 * X.2 p.7 privileged threads) instead of a fresh unprivileged one. The
 * list is root's own boot configuration -- a spawn requester cannot
 * elevate itself by asking for a privileged spawn; root only honors
 * names it was configured with. Matching is by romfs file name (the
 * last path component, at most 15 characters + NUL per romfs.h), which
 * is unique for all in-tree programs. mkdist.py generates the file from
 * the CMake PRIVILEGED_MAIN target properties of the components present
 * in the image. */
#define PRIVILEGED_MAX_ENTRIES 8
#define PRIVILEGED_NAME_MAX 16

static char privileged_names[PRIVILEGED_MAX_ENTRIES][PRIVILEGED_NAME_MAX];
static unsigned privileged_count;

bool root_program_is_privileged(const char *name)
{
    for (unsigned i = 0; i < privileged_count; ++i)
    {
        if (strcmp(privileged_names[i], name) == 0)
            return true;
    }
    return false;
}

enum
{
    ROOT_FD = 3,
    ETC_FD = 4,
    INITTAB_FD = 5,
    OTHER_FD_START,
};

static void swap_fds(int *fda, int *fdb)
{
    int tmp = *fda;
    *fda = *fdb;
    *fdb = (tmp == ROOT_FD) ? OTHER_FD_START : tmp;
}

static char filename_buf[VFS_PATH_MAX];

static void parse_privileged_list(L4_thread_id romfs_server);

static void parse(L4_thread_id romfs_server, const char *str_start,
                  const char *end)
{
    enum parser_state
    {
        parse_mode,
        parse_path_slash,
        parse_path,
        parse_to_newline,
        parse_end,
        parse_error,
    } parser_state = parse_mode;
    int dir_fd = OTHER_FD_START;
    int file_fd = OTHER_FD_START + 1;
    const char *pos = str_start;
    while (parser_state != parse_end && parser_state != parse_error)
    {
        switch (parser_state)
        {
        case parse_mode:
            if (pos == end)
            {
                parser_state = (str_start == pos) ? parse_end : parse_error;
                break;
            }
            if (*pos == ':')
            {
                static const char spawn_str[] = "spawn";
                if (pos - str_start != sizeof(spawn_str) - 1 ||
                    memcmp(spawn_str, str_start, sizeof(spawn_str) - 1) != 0)
                {
                    parser_state = parse_error;
                    break;
                }
                parser_state = parse_path_slash;
                ++pos;
                str_start = pos;
                break;
            }
            ++pos;
            break;
        case parse_path_slash:
            parser_state = parse_path;
            if (pos == end || *pos != '/')
            {
                parser_state = parse_to_newline;
                ++pos;
                break;
            }
            ++pos;
            str_start = pos;
            dir_fd = ROOT_FD;
            break;
        case parse_path:
            if (pos == end || *pos == '\n')
            {
                if (open_at(romfs_server, dir_fd, file_fd, str_start,
                            pos - str_start))
                {
                    struct vfs_stat_result file_stat =
                        stat(romfs_server, file_fd, filename_buf);
                    struct map_result exe_mapping =
                        map(romfs_server, file_fd, 0, file_stat.size);
                    if (!L4_is_nil_fpage(exe_mapping.fpage))
                    {
                        /* Pass the program's file name (the last path
                         * component) for driver-specific MMIO mappings. */
                        char name_buf[VFS_PATH_MAX];
                        size_t name_len = (size_t)(pos - str_start);
                        if (name_len >= sizeof(name_buf))
                            name_len = sizeof(name_buf) - 1;
                        memcpy(name_buf, str_start, name_len);
                        name_buf[name_len] = '\0';
                        load_executable(exe_mapping.addr, name_buf,
                                        root_program_is_privileged(name_buf));
                    }
                }
                if (dir_fd != ROOT_FD)
                    close(romfs_server, dir_fd);
                close(romfs_server, file_fd);
                dir_fd = OTHER_FD_START;
                file_fd = OTHER_FD_START + 1;
                parser_state = parse_mode;
                ++pos;
                str_start = pos;
                break;
            }
            if (*pos == '/')
            {
                if (!open_at(romfs_server, dir_fd, file_fd, str_start,
                             pos - str_start))
                {
                    parser_state = parse_to_newline;
                }
                else
                {
                    if (dir_fd != ROOT_FD)
                        close(romfs_server, dir_fd);
                    swap_fds(&dir_fd, &file_fd);
                }
                ++pos;
                str_start = pos;
            }
            ++pos;
            break;
        case parse_to_newline:
            if (pos == end)
            {
                parser_state = parse_error;
                break;
            }
            if (*pos == '\n')
            {
                str_start = pos + 1;
                parser_state = parse_mode;
            }
            ++pos;
            break;
        case parse_end:
        case parse_error:
            // This should never be reached
            break;
        }
    }
}

void parse_init_config(L4_thread_id romfs_server)
{
    if (!open_root_fd(romfs_server, ROOT_FD))
        kill_root_thread();
    static const char etc_path[] = "etc";
    if (!open_at(romfs_server, ROOT_FD, ETC_FD, etc_path, sizeof(etc_path) - 1))
        kill_root_thread();
    static const char inittab_path[] = "inittab";
    if (!open_at(romfs_server, ETC_FD, INITTAB_FD, inittab_path,
                 sizeof(inittab_path) - 1))
        kill_root_thread();
    close(romfs_server, ETC_FD);
    const struct vfs_stat_result inittab_stat =
        stat(romfs_server, INITTAB_FD, filename_buf);
    if (!inittab_stat.success)
        kill_root_thread();
    const struct map_result inittab_mapping =
        map(romfs_server, INITTAB_FD, 0, inittab_stat.size);
    if (L4_is_nil_fpage(inittab_mapping.fpage))
        kill_root_thread();
    parse(romfs_server, inittab_mapping.addr,
          inittab_mapping.addr + inittab_stat.size);
    close(romfs_server, INITTAB_FD);

    /* Optional privileged-program list; absence means an empty list. */
    parse_privileged_list(romfs_server);
}

/* Read /etc/privileged (newline-separated romfs file names) into the
 * privileged-name table. Missing file, unreadable file or an over-long
 * list all degrade to "no privileged programs" rather than failing the
 * boot: privileged spawns are an opt-in test mechanism. */
static void parse_privileged_list(L4_thread_id romfs_server)
{
    privileged_count = 0;
    /* ROOT_FD still holds the romfs root from parse_init_config (parse()
     * never closes it); re-opening it would fail on the busy fd. */
    static const char etc_path[] = "etc";
    if (!open_at(romfs_server, ROOT_FD, ETC_FD, etc_path, sizeof(etc_path) - 1))
        return;
    static const char priv_path[] = "privileged";
    if (!open_at(romfs_server, ETC_FD, INITTAB_FD, priv_path,
                 sizeof(priv_path) - 1))
    {
        close(romfs_server, ETC_FD);
        return;
    }
    close(romfs_server, ETC_FD);
    const struct vfs_stat_result st =
        stat(romfs_server, INITTAB_FD, filename_buf);
    if (!st.success)
    {
        close(romfs_server, INITTAB_FD);
        return;
    }
    const struct map_result mapping = map(romfs_server, INITTAB_FD, 0, st.size);
    close(romfs_server, INITTAB_FD);
    if (L4_is_nil_fpage(mapping.fpage))
        return;

    const char *pos = mapping.addr;
    const char *const end = mapping.addr + st.size;
    while (pos < end && privileged_count < PRIVILEGED_MAX_ENTRIES)
    {
        const char *nl = pos;
        while (nl < end && *nl != '\n')
            ++nl;
        size_t len = (size_t)(nl - pos);
        if (len > 0 && pos[len - 1] == '\r')
            --len;
        if (len > 0 && len < PRIVILEGED_NAME_MAX)
        {
            memcpy(privileged_names[privileged_count], pos, len);
            privileged_names[privileged_count][len] = '\0';
            ++privileged_count;
        }
        pos = nl + 1;
    }
}
