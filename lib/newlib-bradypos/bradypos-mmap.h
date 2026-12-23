/*
 * mmap-style dynamic memory for standard C programs on BradypOS.
 *
 * bradypos_mmap() obtains pages from the root thread's page allocator
 * (ROOT_ALLOC_MEM protocol, usr/root/memory.c); bradypos_munmap()
 * returns them (ROOT_FREE_MEM). malloc() and friends (memory.c) are
 * implemented on top of these.
 *
 * NOTE (known kernel conformance gap): root's spec-correct reply carries
 * a grant item (L4 X.2 §5.3), which the current kernel's copy_payload
 * does not deliver (kern/syscall/ipc.c grant case is unimplemented;
 * the item is skipped). See memory.c for details.
 */
#ifndef BRADYPOS_NEWLIB_MMAP_H
#define BRADYPOS_NEWLIB_MMAP_H

#include <stddef.h>

/* Map at least `size` bytes (rounded up to a power-of-two number of
 * 512-byte pages) from root's page allocator. Returns the base address
 * or NULL with errno set. */
void *bradypos_mmap(size_t size);

/* Return a region obtained from bradypos_mmap() to root. `size` must be
 * the same size that was mapped. */
int bradypos_munmap(void *addr, size_t size);

#endif
