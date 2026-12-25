#ifndef BRADYPOS_ROOT_ROOT_H
#define BRADYPOS_ROOT_ROOT_H

enum root_thread_ops
{
    ROOT_ALLOC_MEM = 0x40,
    ROOT_FREE_MEM,
    ROOT_SPAWN,
};

/* Exit notification: sent by an exiting thread to its pager (root).
 * MR1 carries the exit code. Root forwards it to the thread that
 * requested the spawn via ROOT_SPAWN. */
#define ROOT_EXIT_NOTIFY 0x50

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
};

#endif
