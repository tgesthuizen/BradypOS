#ifndef L4_UTCB_H
#define L4_UTCB_H

#include <l4/thread.h>

// These symbols are not standardized
enum
{
    L4_MR_COUNT = 16,
    L4_BR_COUNT = 8,
};

/* Required UTCB location alignment, published in the KIP UtcbInfo field
 * (alignment log2, kern/kip.s) and enforced by ThreadControl
 * (kern/syscall/thread_control.c). Must be at least 6: a thread's local
 * ID is its UTCB address (L4 X.2 p.14 identifies local IDs by the 6
 * lowermost bits being 0), so every UTCB address must be 64-byte aligned
 * to be a valid local ID. */
#define L4_UTCB_ALIGN_LOG2 6
#define L4_UTCB_ALIGN (1u << L4_UTCB_ALIGN_LOG2)

struct L4_utcb
{
    L4_thread_id global_id;
    unsigned processor_no;
    unsigned user_defined_handle;
    L4_thread_id t_pager;
    unsigned exception_handler;
    unsigned flags;
    unsigned error;

    L4_thread_id intended_receiver;
    L4_thread_id sender;
    unsigned thread_word_1;
    unsigned thread_word_2;
    unsigned mr[16];
    unsigned br[8];
};

typedef struct L4_utcb L4_utcb_t;

#define L4_UTCB_SIZE (sizeof(L4_utcb_t))

// Non-standard extension
__attribute__((const)) L4_utcb_t *L4_my_utcb();

#endif
