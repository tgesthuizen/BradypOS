#ifndef BRADYPOS_ROOT_STATS_H
#define BRADYPOS_ROOT_STATS_H

#include <l4/ipc.h>
#include <l4/thread.h>

/* ROOT_STATS handler (wire format in usr/root/include/root.h): replies
 * with the live thread count and thread budget from the KIP and the
 * heap usage from the page allocator. */
void handle_ipc_stats(L4_msg_tag_t msg_tag, L4_thread_id from);

#endif
