#ifndef BRADYPOS_ROOT_CONFIG_H
#define BRADYPOS_ROOT_CONFIG_H

#include <l4/thread.h>
#include <stdbool.h>
#include <stddef.h>

void parse_init_config(L4_thread_id romfs_server);

/* True when `name` (romfs file name) is on root's /etc/privileged list
 * and must be spawned inside root's own address space (issue #52). */
bool root_program_is_privileged(const char *name);

#endif
