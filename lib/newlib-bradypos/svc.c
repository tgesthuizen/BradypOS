#include "svc.h"
#include <l4/ipc.h>
#include <l4/schedule.h>
#include <l4/utcb.h>
#include <service.h>
#include <string.h>

extern L4_utcb_t __utcb;

L4_thread_id bradypos_fetch_service(const char *name)
{
    const L4_thread_id root_thread = __utcb.t_pager;
    union
    {
        char c[4];
        unsigned u;
    } v;
    memcpy(&v.c, name, sizeof(v.c));
    L4_load_mr(
        SERV_GET_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = SERV_GET}.raw);
    L4_load_mr(SERV_GET_NAME, v.u);
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(root_thread, root_thread,
                                    L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != SERV_GET_RET || tag.u != 1 ||
        tag.t != 0)
    {
        return L4_NILTHREAD;
    }
    unsigned tid;
    L4_store_mr(SERV_GET_RET_TID, &tid);
    return (L4_thread_id)tid;
}

L4_thread_id bradypos_wait_for_service(const char *name)
{
    L4_thread_id tid = bradypos_fetch_service(name);
    while (L4_is_nil_thread(tid))
    {
        L4_yield();
        tid = bradypos_fetch_service(name);
    }
    return tid;
}
