#ifndef BRADYPOS_ROOT_SPAWN_H
#define BRADYPOS_ROOT_SPAWN_H

#include <l4/ipc.h>
#include <l4/thread.h>
#include <stdbool.h>

void init_spawn_tracking(void);
void handle_ipc_spawn(L4_msg_tag_t msg_tag, L4_thread_id from, bool privileged);
L4_thread_id handle_ipc_exit_notify(L4_msg_tag_t msg_tag, L4_thread_id from,
                                    unsigned *exit_code_out);

/* Raw thread lifecycle ops: root performs narrow
 * ThreadControl/SpaceControl operations on behalf of unprivileged
 * requesters. See usr/root/include/root.h for the wire format. */
void handle_ipc_thread_create(L4_msg_tag_t msg_tag, L4_thread_id from);
void handle_ipc_thread_delete(L4_msg_tag_t msg_tag, L4_thread_id from);

#endif
