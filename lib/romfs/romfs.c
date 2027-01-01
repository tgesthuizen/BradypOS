#include <romfs.h>

enum
{
    NAME_ALIGN = 16,
    /* The name is scanned through the block interface in chunks, so that
     * no large fixed window is required (the library must work on the
     * bootloader's fixed flash mapping). NAME_SCAN_MAX bounds the scan on
     * corrupt images where the NUL terminator is missing. */
    NAME_SCAN_CHUNK = 64,
    NAME_SCAN_MAX = 4096,
};

static inline bool is_romfs_magic(const unsigned char *data)
{
    static const char romfs_magic[] = "-rom1fs-";
    for (unsigned i = 0; i < (sizeof(romfs_magic) - 1); ++i)
        if (data[i] != romfs_magic[i])
            return false;
    return true;
}

bool is_valid_romfs(const struct romfs_block_iface *iface, void *user)
{
    /**
     * Right now we solely check whether the romfs magic is found in the header.
     * Checksums are not verified.
     */
    void *vdata = NULL;
    if (iface->map(&vdata, 0, 32, user) != 0)
        return false;
    unsigned char *data = vdata;
    const bool ret = is_romfs_magic(data);
    iface->unmap(&vdata, 32, user);
    return ret;
}

static unsigned read_big_endian(unsigned char *data)
{
    unsigned result = 0;
    result |= data[0] << 24;
    result |= data[1] << 16;
    result |= data[2] << 8;
    result |= data[3] << 0;
    return result;
}

static size_t align_name_field(size_t name_len)
{
    /* The name is NUL-terminated and padded to a 16-byte boundary. */
    return (name_len + 1 + NAME_ALIGN - 1) & ~(size_t)(NAME_ALIGN - 1);
}

/* Full length (excluding the NUL) of the name of the entry at `file`.
 * The name starts at file + ROMFS_HEADER_SIZE. Returns (size_t)-1 when
 * the name cannot be read (map failure, or no NUL within NAME_SCAN_MAX
 * bytes, i.e. a corrupt image). */
static size_t romfs_scan_name_len(const struct romfs_block_iface *iface,
                                  size_t file, void *user)
{
    for (size_t base = 0; base < NAME_SCAN_MAX;)
    {
        /* Shrink the chunk when the map fails (e.g. a block interface
         * that bounds-checks against the end of the image): try
         * progressively smaller windows instead of giving up. */
        size_t chunk = NAME_SCAN_CHUNK;
        void *vdata = NULL;
        while (chunk > 0 && iface->map(&vdata, file + ROMFS_HEADER_SIZE + base,
                                       chunk, user) != 0)
            chunk /= 2;
        if (chunk == 0)
            return (size_t)-1;
        const unsigned char *data = vdata;
        size_t i;
        for (i = 0; i < chunk; ++i)
            if (data[i] == 0)
                break;
        iface->unmap(&vdata, chunk, user);
        if (i < chunk)
            return base + i;
        base += chunk;
    }
    return (size_t)-1;
}

/* Copy the name of the entry at `file` into buf (cap bytes, always
 * NUL-terminated, truncated to cap - 1 chars when the image name is
 * longer). name_len is the full length as returned by romfs_scan_name_len. */
static bool romfs_read_name(const struct romfs_block_iface *iface, size_t file,
                            size_t name_len, char *buf, size_t cap, void *user)
{
    size_t copy = name_len;
    if (copy > cap - 1)
        copy = cap - 1;
    if (copy > 0)
    {
        void *vdata = NULL;
        if (iface->map(&vdata, file + ROMFS_HEADER_SIZE, copy, user) != 0)
            return false;
        const char *data = vdata;
        for (size_t i = 0; i < copy; ++i)
            buf[i] = data[i];
        iface->unmap(&vdata, copy, user);
    }
    buf[copy] = '\0';
    return true;
}

bool romfs_info(const struct romfs_block_iface *iface, void *user,
                struct romfs_info *info)
{
    void *vdata = NULL;
    if (iface->map(&vdata, 0, ROMFS_HEADER_SIZE, user) != 0)
        return false;
    unsigned char *data = vdata;
    // Integers are stored in big endian
    info->total_size = read_big_endian(data + 8);
    iface->unmap(&vdata, ROMFS_HEADER_SIZE, user);
    const size_t name_len = romfs_scan_name_len(iface, 0, user);
    if (name_len == (size_t)-1)
        return false;
    info->name_len = name_len;
    return romfs_read_name(iface, 0, name_len, info->name, sizeof(info->name),
                           user);
}

bool romfs_file_info(const struct romfs_block_iface *iface, size_t file,
                     struct romfs_file_info *info, void *user)
{
    void *vdata = NULL;
    if (iface->map(&vdata, file, ROMFS_HEADER_SIZE, user) != 0)
        return false;
    unsigned char *data = vdata;
    const unsigned next_file_hdr = read_big_endian(data);
    info->executable = next_file_hdr & 0b1000;
    info->type = (enum romfs_file_type)(next_file_hdr & 0b0111);
    info->info = read_big_endian(data + 4);
    info->size = read_big_endian(data + 8);
    iface->unmap(&vdata, ROMFS_HEADER_SIZE, user);
    const size_t name_len = romfs_scan_name_len(iface, file, user);
    if (name_len == (size_t)-1)
        return false;
    info->name_len = name_len;
    return romfs_read_name(iface, file, name_len, info->name,
                           sizeof(info->name), user);
}

size_t romfs_root_directory(const struct romfs_block_iface *iface, void *user)
{
    /* The volume entry is at offset 0; the first real entry follows its
     * padded volume name. */
    const size_t name_len = romfs_scan_name_len(iface, 0, user);
    if (name_len == (size_t)-1)
        return ROMFS_INVALID_FILE;
    return ROMFS_HEADER_SIZE + align_name_field(name_len);
}

size_t romfs_file_content_offset(const struct romfs_block_iface *iface,
                                 size_t file_handle, void *user)
{
    /* The content follows the header plus the padded name -- the name
     * length comes from the image, not from a fixed 16-byte field. */
    const size_t name_len = romfs_scan_name_len(iface, file_handle, user);
    if (name_len == (size_t)-1)
        return ROMFS_INVALID_FILE;
    return file_handle + ROMFS_HEADER_SIZE + align_name_field(name_len);
}

size_t romfs_next_file(const struct romfs_block_iface *iface, size_t file,
                       void *user)
{
    void *file_header;
    if (iface->map(&file_header, file, 16, user) != 0)
    {
        return ROMFS_INVALID_FILE; // TODO: Indicate an error properly here
    }
    unsigned next_field = read_big_endian((unsigned char *)file_header);

    iface->unmap(&file_header, 16, user);
    return next_field & ~0b1111;
}

__attribute__((weak)) int strcmp(const char *lhs, const char *rhs)
{
    while (*lhs && *rhs)
    {
        int diff = *lhs++ - *rhs++;
        if (diff)
            return diff;
    }
    return *lhs - *rhs;
}

size_t romfs_openat(const struct romfs_block_iface *iface, size_t file,
                    const char *name, void *user)
{
    struct romfs_file_info file_info;
    if (!romfs_file_info(iface, file, &file_info, user))
    {
        return ROMFS_INVALID_FILE;
    }
    if (file_info.type != romfs_ft_directory)
    {
        return ROMFS_INVALID_FILE;
    }
    for (size_t current_file = file_info.info;
         current_file != ROMFS_INVALID_FILE;
         current_file = romfs_next_file(iface, current_file, user))
    {
        const size_t entry_len = romfs_scan_name_len(iface, current_file, user);
        if (entry_len == (size_t)-1)
            continue;
        /* Compare the full names from the image -- a truncated copy in
         * romfs_file_info::name would never match names longer than
         * ROMFS_NAME_MAX - 1. The mapped window covers the entry's NUL,
         * so strcmp sees the complete name. */
        void *vdata = NULL;
        if (iface->map(&vdata, current_file + ROMFS_HEADER_SIZE, entry_len + 1,
                       user) != 0)
            continue;
        const bool matches = strcmp((const char *)vdata, name) == 0;
        iface->unmap(&vdata, entry_len + 1, user);
        if (!matches)
            continue;
        if (!romfs_file_info(iface, current_file, &file_info, user))
        {
            return ROMFS_INVALID_FILE;
        }
        // Resolve hard links (e.g. the ".." entries genromfs emits):
        // their info field points at the target file header.
        size_t resolved = current_file;
        while (file_info.type == romfs_ft_hard_link)
        {
            resolved = file_info.info;
            if (!romfs_file_info(iface, resolved, &file_info, user))
            {
                return ROMFS_INVALID_FILE;
            }
        }
        return resolved;
    }
    return ROMFS_INVALID_FILE;
}
