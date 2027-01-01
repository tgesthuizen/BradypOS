/*
 * rootstat — print root's performance metrics to the terminal.
 *
 * Spawned from bsh via `exec /bin/rootstat` (the default image also
 * lists it in /etc/inittab, so it prints once at boot). Finds the root
 * thread through the "mem" service and sends it a ROOT_STATS request
 * (wire format in usr/root/include/root.h), then prints the reply:
 *
 *   - threads currently allocated out of the kernel's TCB budget
 *     (KIP thread_count vs thread_info.t)
 *   - root heap currently allocated to userspace out of the total
 *     heap, in KiB (512-byte pages)
 *
 * All output goes through stdout -> terminal service -> pl011 -> UART0.
 *
 * Exit code: 0 on success, 1 on any failure.
 */

#include <l4/ipc.h>
#include <l4/thread.h>
#include <root.h>
#include <stdio.h>
#include <svc.h>

enum
{
    BAR_WIDTH = 24,
};

static void print_bar(unsigned used, unsigned total)
{
    unsigned filled = 0;
    if (total != 0)
        filled = (used * BAR_WIDTH) / total;
    if (filled > BAR_WIDTH)
        filled = BAR_WIDTH;
    for (unsigned i = 0; i < BAR_WIDTH; ++i)
        putchar(i < filled ? '#' : '.');
}

static unsigned percent(unsigned used, unsigned total)
{
    return total != 0 ? (used * 100) / total : 0;
}

int main(void)
{
    /* Line-buffered stdout on a static buffer so no malloc happens
     * before the metrics request. */
    static char stdout_buf[256];
    setvbuf(stdout, stdout_buf, _IOLBF, sizeof(stdout_buf));

    const L4_thread_id root = bradypos_wait_for_service("mem\0");
    if (L4_is_nil_thread(root))
    {
        printf("rootstat: root service 'mem' not found\n");
        return 1;
    }

    L4_load_mr(
        0, (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = ROOT_STATS}.raw);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(root, root, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag))
    {
        printf("rootstat: IPC to root failed (error %u)\n", L4_error_code());
        return 1;
    }
    if (tag.label == ROOT_ERROR)
    {
        unsigned err;
        L4_store_mr(1, &err);
        printf("rootstat: root rejected the request, errno=%u\n", err);
        return 1;
    }
    if (tag.label != ROOT_STATS_RET || tag.u < 4)
    {
        printf("rootstat: unexpected reply from root (label %#x)\n",
               (unsigned)tag.label);
        return 1;
    }

    unsigned threads_used, threads_max, mem_used, mem_total;
    L4_store_mr(root_stats_ret_threads_used, &threads_used);
    L4_store_mr(root_stats_ret_threads_max, &threads_max);
    L4_store_mr(root_stats_ret_mem_used, &mem_used);
    L4_store_mr(root_stats_ret_mem_total, &mem_total);

    printf("rootstat: root performance metrics\n");
    printf("  threads: %u/%u in use [", threads_used, threads_max);
    print_bar(threads_used, threads_max);
    printf("] %u%%\n", percent(threads_used, threads_max));
    printf("  memory : %u/%u KiB heap in use [", mem_used / 1024,
           mem_total / 1024);
    print_bar(mem_used, mem_total);
    printf("] %u%%\n", percent(mem_used, mem_total));
    return 0;
}
