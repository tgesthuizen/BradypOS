#ifndef BRADYPOS_KERN_SOFTIRQ_H
#define BRADYPOS_KERN_SOFTIRQ_H

enum softirq_type_t
{
    SIRQ_SVC_CALL,
    /* A user thread faulted and was parked in a kernel-generated
     * pagefault IPC (L4 X.2 §7.3); deliver the message to its pager if
     * the pager is already blocked in receive. */
    SIRQ_PAGEFAULT,

    SIRQ_LAST
};

void softirq_schedule(enum softirq_type_t type);
void softirq_execute();

#endif
