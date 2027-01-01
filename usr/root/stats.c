#include "stats.h"
#include "memory.h"
#include "variables.h"
#include <errno.h>
#include <l4/ipc.h>
#include <l4/kip.h>
#include <linked_list_alloc.h>
#include <root.h>
#include <root/service.h>

void handle_ipc_stats(L4_msg_tag_t msg_tag, L4_thread_id from)
{
    (void)from;
    if (msg_tag.u != 0 || msg_tag.t != 0)
    {
        make_service_ipc_error(EINVAL);
        return;
    }
    unsigned used_pages, total_pages;
    mem_stats(&used_pages, &total_pages);
    const L4_msg_tag_t reply = {
        .u = 4, .t = 0, .flags = 0, .label = ROOT_STATS_RET};
    L4_load_mr(0, reply.raw);
    L4_load_mr(root_stats_ret_threads_used, the_kip->thread_count);
    L4_load_mr(root_stats_ret_threads_max, the_kip->thread_info.t);
    L4_load_mr(root_stats_ret_mem_used,
               used_pages * LINKED_LIST_ALLOC_PAGE_SIZE);
    L4_load_mr(root_stats_ret_mem_total,
               total_pages * LINKED_LIST_ALLOC_PAGE_SIZE);
}
