#ifndef BRADYPOS_ROOT_EXEC_H
#define BRADYPOS_ROOT_EXEC_H

#include <l4/thread.h>
#include <stdbool.h>

/* Load an ELF executable, create and start a new thread for it.
 * Returns the new thread's global ID, or L4_NILTHREAD on failure.
 * `path` is the program's romfs path (used for driver-specific MMIO
 * mappings). When `privileged` is set, the thread is created inside
 * root's own address space (L4 X.2 p.7 privileged thread). */
L4_thread_id load_executable(unsigned char *elf_base, const char *path,
                             bool privileged);

/* Release the privileged-spawn UTCB block when the privileged main
 * exits (called on ROOT_EXIT_NOTIFY). */
void root_privileged_slot_release(L4_thread_id tid);

/* True when `tid` is a still-alive thread root started via a privload
 * (inittab line or ROOT_PRIVLOAD request). Root honors ROOT_PRIVLOAD
 * requests only from such requesters. */
bool root_thread_is_privileged(L4_thread_id tid);

/* Last path component of a romfs path (driver-MMIO matching uses file
 * names). */
const char *path_basename(const char *path);

#endif
