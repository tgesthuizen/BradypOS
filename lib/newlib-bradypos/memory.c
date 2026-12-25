/*
 * Dynamic memory for standard C programs: mmap via root's page-allocation
 * protocol, and malloc/calloc/realloc/free built on top of it.
 *
 * mmap (bradypos_mmap) asks the root thread for pages with the
 * ROOT_ALLOC_MEM protocol (usr/root/memory.c, constants in
 * usr/root/include/root.h): the client sends the requested size as an
 * fpage, root allocates from its SRAM page allocator and replies with a
 * GRANT ITEM (L4 X.2 §5.3, p. 57) describing the handed-over fpage.
 * munmap (bradypos_munmap) returns pages with ROOT_FREE_MEM.
 *
 * KNOWN KERNEL CONFORMANCE GAP: the reply is spec-correct (tag u=0, t=2,
 * grant item at MR 1..2 -- L4 X.2 p. 51), but the kernel's copy_payload
 * (kern/syscall/ipc.c) does not implement the grant-item case (the item
 * is skipped), so delivering the reply terminates without handing the
 * item to the receiver. This is a
 * kernel gap (tracked by the IPC payload integration tests), not something
 * userspace works around: the protocol exchange below is written to the
 * spec.
 *
 * malloc sub-allocates the mmap'd regions with lib/buddy/
 * linked_list_alloc.c (the same page-granular allocator root uses for
 * SRAM), so allocations are rounded to whole 512-byte pages. Each
 * allocation carries an 8-byte header (magic + page count) so free()
 * can find the owning region; regions that become completely free are
 * returned to root via ROOT_FREE_MEM.
 *
 * newlib's own malloc sources are NOT part of the libc build (see
 * lib/newlib/newlib/libc/stdlib/CMakeLists.txt) -- this file provides
 * malloc/calloc/realloc/free and the _..._r variants newlib internals
 * call, avoiding duplicate symbols.
 */

#include "svc.h"
#include <errno.h>
#include <l4/ipc.h>
#include <l4/space.h>
#include <l4/utcb.h>
#include <linked_list_alloc.h>
#include <root.h>
#include <stdint.h>
#include <string.h>

#undef errno
extern int errno;

/* ----- mmap / munmap via root's page-allocation protocol ----- */

static L4_thread_id root_memory_service(void)
{
    static L4_thread_id tid;
    if (L4_is_nil_thread(tid))
        tid = bradypos_wait_for_service("mem\0");
    return tid;
}

/* Map `size` bytes (rounded up to a power-of-two number of 512-byte pages,
 * minimum one page) from root's page allocator. Returns the base address
 * or NULL with errno set. */
void *bradypos_mmap(size_t size)
{
    size_t pages =
        (size + LINKED_LIST_ALLOC_PAGE_SIZE - 1) / LINKED_LIST_ALLOC_PAGE_SIZE;
    if (pages == 0)
        pages = 1;
    /* fpage sizes are powers of two. */
    size_t map_pages = 1;
    while (map_pages < pages)
        map_pages <<= 1;
    /* L4_fpage_log2 takes log2 of the size in bytes; map_pages is a power
     * of two, so log2(map_pages * 512) = 9 + log2(map_pages). */
    const unsigned size_log2 =
        LINKED_LIST_ALLOC_PAGE_SIZE_LOG2 + (unsigned)__builtin_ctz(map_pages);

    const L4_thread_id root = root_memory_service();
    const L4_fpage_t requested = L4_fpage_add_rights(
        L4_fpage_log2(0, size_log2), L4_readable | L4_writable);

    /* Accept map/grant items for the complete address space.  A nil
     * acceptor (BR0 = 0) would deny the grant item in root's reply
     * (L4 X.2 p. 66: "Nilpage denies any mapping or granting"). */
    L4_load_br(0, L4_map_grant_items(L4_complete_address_space).raw);
    L4_load_mr(
        0, (L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = ROOT_ALLOC_MEM}
               .raw);
    L4_load_mr(1, requested.raw);
    L4_load_mr(2, 0);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(root, root, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag))
    {
        errno = EIO;
        return NULL;
    }
    if (tag.label == ROOT_ERROR)
    {
        unsigned err;
        L4_store_mr(1, &err);
        errno = (int)err;
        return NULL;
    }
    if (tag.label != ROOT_ALLOC_MEM_RET)
    {
        errno = EIO;
        return NULL;
    }
    /* Spec-conformant reply: u=0, t=2, the two-word grant item at
     * MR 1..2 (L4 X.2 p. 51). */
    struct L4_grant_item grant;
    L4_store_grant_item(1, &grant);
    const L4_fpage_t granted = L4_grant_item_snd_fpage(&grant);
    if (granted.raw == L4_nilpage.raw)
    {
        errno = EIO;
        return NULL;
    }
    return (void *)L4_address(granted);
}

/* Return a region obtained from bradypos_mmap to root. `size` must be the
 * same (power-of-two) size that was mapped. */
int bradypos_munmap(void *addr, size_t size)
{
    if (size == 0 || (size & (LINKED_LIST_ALLOC_PAGE_SIZE - 1)) != 0)
    {
        errno = EINVAL;
        return -1;
    }
    const L4_thread_id root = root_memory_service();
    /* size is a power-of-two multiple of 512 (see bradypos_mmap). */
    const unsigned size_log2 =
        LINKED_LIST_ALLOC_PAGE_SIZE_LOG2 +
        (unsigned)__builtin_ctz(size / LINKED_LIST_ALLOC_PAGE_SIZE);
    const L4_fpage_t target = L4_fpage_add_rights(
        L4_fpage_log2((unsigned)addr, size_log2), L4_readable | L4_writable);
    L4_load_br(0, 0);
    L4_load_mr(
        0,
        (L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = ROOT_FREE_MEM}.raw);
    L4_load_mr(1, target.raw);
    L4_load_mr(2, 0);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(root, root, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != ROOT_FREE_MEM_RET)
    {
        errno = EIO;
        return -1;
    }
    return 0;
}

/* ----- malloc on top of mmap ----- */

enum
{
    MALLOC_MAX_REGIONS = 8,
    /** Smallest region mapped from root, in pages (8 * 512 = 4 KiB). */
    MALLOC_MIN_REGION_PAGES = 8,
};

struct malloc_region
{
    struct linked_list_alloc_state alloc;
    unsigned char *base;
    size_t num_pages;
    size_t used_pages;
    int in_use;
};

static struct malloc_region regions[MALLOC_MAX_REGIONS];

struct block_header
{
    uint32_t magic;
    uint32_t num_pages;
};

#define BLOCK_MAGIC 0x4252594au /* "BRYZ" */

static struct malloc_region *region_for(const void *ptr)
{
    for (unsigned i = 0; i < MALLOC_MAX_REGIONS; ++i)
    {
        if (!regions[i].in_use)
            continue;
        if ((const unsigned char *)ptr >= regions[i].base &&
            (const unsigned char *)ptr <
                regions[i].base +
                    regions[i].num_pages * LINKED_LIST_ALLOC_PAGE_SIZE)
            return &regions[i];
    }
    return NULL;
}

static void *malloc_from_region(struct malloc_region *region, size_t pages)
{
    void *const block = linked_list_alloc_pages(&region->alloc, pages);
    if (block == NULL)
        return NULL;
    region->used_pages += pages;
    struct block_header *const header = block;
    header->magic = BLOCK_MAGIC;
    header->num_pages = pages;
    return (unsigned char *)block + sizeof(struct block_header);
}

void *malloc(size_t size)
{
    if (size == 0)
        size = 1;
    const size_t total = size + sizeof(struct block_header);
    const size_t pages =
        (total + LINKED_LIST_ALLOC_PAGE_SIZE - 1) / LINKED_LIST_ALLOC_PAGE_SIZE;

    for (unsigned i = 0; i < MALLOC_MAX_REGIONS; ++i)
    {
        if (!regions[i].in_use)
            continue;
        if (regions[i].num_pages - regions[i].used_pages < pages)
            continue;
        void *const ret = malloc_from_region(&regions[i], pages);
        if (ret != NULL)
            return ret;
    }

    /* No existing region has room: map a new one from root. */
    struct malloc_region *region = NULL;
    for (unsigned i = 0; i < MALLOC_MAX_REGIONS; ++i)
    {
        if (!regions[i].in_use)
        {
            region = &regions[i];
            break;
        }
    }
    if (region == NULL)
    {
        errno = ENOMEM;
        return NULL;
    }
    size_t map_pages = MALLOC_MIN_REGION_PAGES;
    while (map_pages < pages)
        map_pages <<= 1;
    unsigned char *const base =
        bradypos_mmap(map_pages * LINKED_LIST_ALLOC_PAGE_SIZE);
    if (base == NULL)
        return NULL; /* errno set by bradypos_mmap */
    region->base = base;
    region->num_pages = map_pages;
    region->used_pages = 0;
    region->in_use = 1;
    init_linked_list_alloc_state(&region->alloc, base, map_pages);
    void *const ret = malloc_from_region(region, pages);
    if (ret == NULL)
    {
        /* Cannot happen: the region is fresh and large enough. */
        bradypos_munmap(base, map_pages * LINKED_LIST_ALLOC_PAGE_SIZE);
        region->in_use = 0;
        errno = ENOMEM;
    }
    return ret;
}

void free(void *ptr)
{
    if (ptr == NULL)
        return;
    struct block_header *const header =
        (struct block_header *)((unsigned char *)ptr -
                                sizeof(struct block_header));
    if (header->magic != BLOCK_MAGIC)
        return; /* invalid or double free */
    struct malloc_region *const region = region_for(header);
    if (region == NULL)
        return;
    const size_t pages = header->num_pages;
    header->magic = 0;
    linked_list_free_pages(&region->alloc, header, pages);
    region->used_pages -= pages;
    if (region->used_pages == 0)
    {
        /* Whole region free: hand it back to root. */
        bradypos_munmap(region->base,
                        region->num_pages * LINKED_LIST_ALLOC_PAGE_SIZE);
        region->in_use = 0;
    }
}

void *calloc(size_t nmemb, size_t size)
{
    if (size != 0 && nmemb > (size_t)-1 / size)
    {
        errno = ENOMEM;
        return NULL;
    }
    const size_t total = nmemb * size;
    void *const ptr = malloc(total);
    if (ptr != NULL)
        memset(ptr, 0, total);
    return ptr;
}

void *realloc(void *ptr, size_t size)
{
    if (ptr == NULL)
        return malloc(size);
    if (size == 0)
    {
        free(ptr);
        return NULL;
    }
    const struct block_header *const header =
        (const struct block_header *)((const unsigned char *)ptr -
                                      sizeof(struct block_header));
    if (header->magic != BLOCK_MAGIC)
    {
        errno = EINVAL;
        return NULL;
    }
    const size_t old_usable = header->num_pages * LINKED_LIST_ALLOC_PAGE_SIZE -
                              sizeof(struct block_header);
    if (size <= old_usable)
        return ptr; /* still fits */
    void *const fresh = malloc(size);
    if (fresh == NULL)
        return NULL;
    memcpy(fresh, ptr, old_usable < size ? old_usable : size);
    free(ptr);
    return fresh;
}

void *reallocarray(void *ptr, size_t nmemb, size_t size)
{
    if (size != 0 && nmemb > (size_t)-1 / size)
    {
        errno = ENOMEM;
        return NULL;
    }
    return realloc(ptr, nmemb * size);
}

size_t malloc_usable_size(void *ptr)
{
    if (ptr == NULL)
        return 0;
    const struct block_header *const header =
        (const struct block_header *)((const unsigned char *)ptr -
                                      sizeof(struct block_header));
    if (header->magic != BLOCK_MAGIC)
        return 0;
    return header->num_pages * LINKED_LIST_ALLOC_PAGE_SIZE -
           sizeof(struct block_header);
}

/* ----- reentrant variants newlib internals call ----- */

struct _reent;

void *_malloc_r(struct _reent *reent, size_t size)
{
    (void)reent;
    return malloc(size);
}

void _free_r(struct _reent *reent, void *ptr)
{
    (void)reent;
    free(ptr);
}

void *_calloc_r(struct _reent *reent, size_t nmemb, size_t size)
{
    (void)reent;
    return calloc(nmemb, size);
}

void *_realloc_r(struct _reent *reent, void *ptr, size_t size)
{
    (void)reent;
    return realloc(ptr, size);
}
