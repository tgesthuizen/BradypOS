#ifndef L4_THREAD_H
#define L4_THREAD_H

#include <l4/syscalls.h>
#include <stdbool.h>

// Non-standard
enum L4_thread_number_bounds
{
    L4_SYSTEM_THREAD_START = 0x30,
    L4_USER_THREAD_START = 0x40,
    L4_THREAD_COUNT = (1 << 16),
};

typedef unsigned L4_thread_id;

enum
{
    L4_NILTHREAD = 0,
    L4_ANYTHREAD = 0xFFFFFFFF,
    /* L4 X.2 p.14: anylocalthread is -1 with the 6 lowermost bits 0. */
    L4_ANYLOCALTHREAD = 0xFFFFFFC0,
};

inline L4_thread_id L4_global_id(unsigned number, unsigned version)
{
    return (number << 14) | version;
}
/* L4 X.2 p.14: a global thread ID is thread number (bits 14+) | version
 * (low 14 bits); L4_global_id packs number << 14 | version and
 * L4_thread_no shifts by 14, so the version field is exactly 14 bits.
 * Masking 15 bits wrongly included bit 14 -- the thread number's low
 * bit -- and read a wrong version for odd thread numbers. */
inline unsigned L4_version(L4_thread_id tid) { return tid & ((1 << 14) - 1); }
inline unsigned L4_thread_no(L4_thread_id tid) { return tid >> 14; }
inline bool L4_same_threads(L4_thread_id lhs, L4_thread_id rhs)
{
    return L4_thread_no(lhs) == L4_thread_no(rhs);
}
inline bool L4_is_nil_thread(L4_thread_id tid) { return tid == L4_NILTHREAD; }
/* Required UTCB location alignment, published in the KIP UtcbInfo field
 * (alignment log2, kern/kip.s) and enforced by ThreadControl
 * (kern/syscall/thread_control.c). A thread's local ID is its UTCB
 * address (L4 X.2 p.14 identifies local IDs by the lowermost
 * L4_UTCB_ALIGN_LOG2 bits being 0), so every UTCB address must be
 * L4_UTCB_ALIGN-byte aligned to be a valid local ID; the same mask
 * classifies local vs global IDs below. Defined here (not in utcb.h,
 * which includes this header) so the classifiers can use it. */
#define L4_UTCB_ALIGN_LOG2 6
#define L4_UTCB_ALIGN (1u << L4_UTCB_ALIGN_LOG2)
/* L4 X.2 p.14: local thread IDs are identified by the lowermost
 * L4_UTCB_ALIGN_LOG2 bits being 0; a global ID must have at least one of
 * those version bits set. (The kernel formerly tested 7 bits, which
 * misclassified aligned UTCB addresses -- valid local IDs -- as global
 * IDs and made every same-address-space IPC reply to them fail with
 * nonexistent_partner.) */
inline bool L4_is_local_id(L4_thread_id tid)
{
    return (tid & (L4_UTCB_ALIGN - 1)) == 0;
}
inline bool L4_is_global_id(L4_thread_id tid)
{
    return (tid & (L4_UTCB_ALIGN - 1)) != 0;
}
L4_thread_id L4_local_id_of(L4_thread_id tid);
L4_thread_id L4_global_id_of(L4_thread_id tid);
L4_thread_id L4_my_global_id();
L4_thread_id L4_my_local_id();

/*
 * All L4 syscall wrappers (here and in the other l4/*.h headers) declare
 * a "memory" clobber on their asm volatile("svc #0"), even where the
 * handler merely returns values in registers. A syscall can alter memory
 * in non-obvious ways: most kernel handlers write the caller's UTCB
 * (error codes read back via L4_error_code(), message registers for
 * L4_ipc), and L4_unmap changes the address space mappings. Without the
 * clobber, optimizing builds (-Os/LTO) can cache memory reads across the
 * svc and return stale values. Keep the clobber on every wrapper,
 * including new ones; dropping it requires auditing what the kernel
 * handler writes.
 */
inline unsigned L4_thread_control(L4_thread_id dest,
                                  L4_thread_id space_specifier,
                                  L4_thread_id scheduler, L4_thread_id pager,
                                  void *utcb_location)
{
    register L4_thread_id rdest asm("r0") = dest;
    register L4_thread_id rss asm("r1") = space_specifier;
    register L4_thread_id rs asm("r2") = scheduler;
    register L4_thread_id rp asm("r3") = pager;
    register void *rul asm("r4") = utcb_location;
    register unsigned ret asm("r0");
    asm volatile("movs r7, %[SYS_THREAD_CONTROL]\n\t"
                 "svc #0\n\t"
                 : "=r"(ret)
                 : [SYS_THREAD_CONTROL] "i"(SYS_THREAD_CONTROL), "0"(rdest),
                   "r"(rss), "r"(rs), "r"(rp), "r"(rul)
                 : "r7", "memory");
    return ret;
}

#endif
