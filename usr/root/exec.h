#ifndef BRADYPOS_ROOT_EXEC_H
#define BRADYPOS_ROOT_EXEC_H

#include <l4/thread.h>

/* Load an ELF executable, create and start a new thread for it.
 * Returns the new thread's global ID, or L4_NILTHREAD on failure.
 * `path` is the program's romfs path (used for driver-specific MMIO
 * mappings). */
L4_thread_id load_executable(unsigned char *elf_base, const char *path);

#endif
