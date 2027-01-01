#ifndef BRADYPOS_ROMFS_H
#define BRADYPOS_ROMFS_H

#include <stdbool.h>
#include <stddef.h>

struct romfs_block_iface
{
    int (*map)(void **data, size_t offset, size_t size, void *user);
    void (*unmap)(void **data, size_t size, void *user);
};

bool is_valid_romfs(const struct romfs_block_iface *iface, void *user);

/* On-disk layout (genromfs): every entry starts at a 16-byte-aligned offset
 * with a 16-byte big-endian header: [0..3] next-entry offset | type and
 * exec bits (low 4 bits), [4..7] info (first child for directories, link
 * target for hard links), [8..11] size, [12..15] checksum. The
 * NUL-terminated name follows at +16, padded with NULs to a 16-byte
 * boundary, so the file content starts at
 *   entry + ROMFS_HEADER_SIZE + align16(name_len + 1).
 * The volume entry sits at offset 0 with the "-rom1fs-" magic in the
 * first 8 header bytes and the volume name at +16.
 *
 * Names in the image may be longer than ROMFS_NAME_MAX. Parsing (content
 * offsets, directory offsets, lookup) always uses the full name from
 * the image; only the copies in romfs_info / romfs_file_info are
 * truncated to ROMFS_NAME_MAX - 1 chars plus NUL, with the full length
 * reported in name_len so callers can detect truncation. All parsing is
 * allocation-free and works on fixed-memory mappings (bootloader). */
enum
{
    ROMFS_HEADER_SIZE = 16,
    ROMFS_NAME_MAX = 64,
};

struct romfs_info
{
    size_t total_size;
    size_t name_len;           /* full volume-name length, excluding NUL */
    char name[ROMFS_NAME_MAX]; /* NUL-terminated; truncated when longer */
};

bool romfs_info(const struct romfs_block_iface *iface, void *user,
                struct romfs_info *info);

enum romfs_file_type
{
    romfs_ft_hard_link,
    romfs_ft_directory,
    romfs_ft_regular_file,
    romfs_ft_symbolic_link,
    romfs_ft_block_device,
    romfs_ft_char_device,
    romfs_ft_socket,
    romfs_ft_fifo,
};

struct romfs_file_info
{
    enum romfs_file_type type;
    bool executable;
    unsigned info;
    size_t size;
    size_t name_len;           /* full name length in the image, excl. NUL */
    char name[ROMFS_NAME_MAX]; /* NUL-terminated; truncated when longer */
};

bool romfs_file_info(const struct romfs_block_iface *iface, size_t file,
                     struct romfs_file_info *info, void *user);
size_t romfs_root_directory(const struct romfs_block_iface *iface, void *user);
size_t romfs_file_content_offset(const struct romfs_block_iface *iface,
                                 size_t file_handle, void *user);
size_t romfs_next_file(const struct romfs_block_iface *iface, size_t file,
                       void *user);

size_t romfs_openat(const struct romfs_block_iface *iface, size_t file,
                    const char *name, void *user);

enum
{
    ROMFS_INVALID_FILE = 0
};

#endif
