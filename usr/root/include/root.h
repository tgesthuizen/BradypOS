#ifndef BRADYPOS_ROOT_ROOT_H
#define BRADYPOS_ROOT_ROOT_H

enum root_thread_ops
{
    ROOT_ALLOC_MEM = 0x40,
    ROOT_FREE_MEM,
    ROOT_SPAWN,
    ROOT_PRIVLOAD,
};

/* Spawn requests: ROOT_SPAWN starts the program in a fresh unprivileged
 * address space, ROOT_PRIVLOAD starts it inside root's own address space
 * (L4 X.2 p.7 privileged thread) -- the IPC counterpart of the
 * inittab's `spawn`/`privload` actions. Both carry the program path as
 * untyped words in MR1..MRu (NUL-terminated, max VFS_PATH_MAX bytes)
 * and reply with the child TID in MR1 (label ROOT_SPAWN_RET) or
 * ROOT_ERROR with an errno in MR1. ROOT_PRIVLOAD is only honored from
 * requesters root itself started via a privload (privilege delegations
 * flow from the inittab as a capability); anyone else gets EPERM. */

/* Exit notification: sent by an exiting thread to its pager (root).
 * MR1 carries the exit code. Root forwards it to the thread that
 * requested the spawn via ROOT_SPAWN/ROOT_PRIVLOAD. */
#define ROOT_EXIT_NOTIFY 0x50

/* Raw thread lifecycle ops: unprivileged
 * threads may not invoke ThreadControl/SpaceControl themselves (L4 X.2
 * §2.4/§2.5 mark both [Privileged Systemcall]), so the test framework and
 * the suites that need raw children ask root -- which is privileged -- to
 * perform the narrow lifecycle operations below. Root picks every
 * protection-relevant parameter itself (fresh-AS UTCB areas come from
 * root's own page pool; the kernel still validates UTCB containment), so
 * the ops confer no privilege the requester did not already have.
 *
 * ROOT_THREAD_CREATE args: MR1 = dest thread id, MR2 = mode
 * (root_thread_create_mode), MR3 = UTCB location (caller-AS mode only).
 * Reply: MR1 = 1 on success, 0 on failure (MR2 = errno then).
 * On success MR2 = dest thread id and MR3 = the child's UTCB address
 * (fresh-AS mode; caller-AS mode leaves MR3 unset). */
#define ROOT_THREAD_CREATE 0x53

/* ROOT_THREAD_DELETE args: MR1 = dest thread id. Only honored for threads
 * root created for THIS requester via ROOT_THREAD_CREATE. Reply: MR1 = 1
 * on success, 0 on failure. */
#define ROOT_THREAD_DELETE 0x54

/* Performance metrics: ROOT_STATS takes no arguments (u = 0, t = 0) and
 * replies with label ROOT_STATS_RET and four untyped words:
 *   MR1 = threads currently allocated (KIP thread_count)
 *   MR2 = total thread budget (KIP thread_info.t)
 *   MR3 = root heap currently allocated to userspace, in bytes
 *   MR4 = root heap total size, in bytes
 * Any requester may call it; it reveals no private state. */
#define ROOT_STATS 0x55

enum root_thread_create_mode
{
    ROOT_THREAD_CREATE_CALLER_AS = 0, /* child joins the requester's AS */
    ROOT_THREAD_CREATE_FRESH_AS = 1,  /* child gets a fresh AS from root */
};

enum root_thread_create_args
{
    root_thread_create_op,   /* MR0: message tag */
    root_thread_create_dest, /* MR1 */
    root_thread_create_mode, /* MR2 */
    root_thread_create_utcb, /* MR3 */
};

enum root_thread_create_reply
{
    root_thread_create_ret_status = 1, /* MR1 */
    root_thread_create_ret_dest,       /* MR2 */
    root_thread_create_ret_utcb,       /* MR3 */
};

enum root_thread_alloc_pages_args
{
    root_thread_alloc_mem_op,
    root_thread_alloc_mem_size,
    root_thread_alloc_mem_align,
};

enum root_thread_free_pages_args
{
    root_thread_free_pages_op,
    root_thread_free_pages_ptr,
    root_thread_free_pages_size,
};

enum root_thread_return_codes
{
    ROOT_ALLOC_MEM_RET,
    ROOT_FREE_MEM_RET,
    ROOT_ERROR,
    ROOT_SPAWN_RET,
    ROOT_THREAD_CREATE_RET,
    ROOT_THREAD_DELETE_RET,
    ROOT_STATS_RET,
};

enum root_stats_reply
{
    root_stats_ret_threads_used = 1, /* MR1 */
    root_stats_ret_threads_max,      /* MR2 */
    root_stats_ret_mem_used,         /* MR3 */
    root_stats_ret_mem_total,        /* MR4 */
};

#endif
