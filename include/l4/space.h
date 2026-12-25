#ifndef BRADYPOS_L4_SPACE_H
#define BRADYPOS_L4_SPACE_H

#include <l4/fpage.h>
#include <l4/syscalls.h>
#include <l4/thread.h>
#include <stdbool.h>

inline bool L4_is_nil_fpage(L4_fpage_t fpage) { return fpage.raw == 0; }

/* floorlog2(value) = index of the highest set bit = log2(value) rounded down.
 * FIX (bug #2): The original used sizeof(value) which is 4 (bytes) instead
 * of the bit width (32), producing garbage like floorlog2(512)=0xFFFFFFEE
 * instead of 9. Use 31 - __builtin_clz(value) for 32-bit unsigned. */
inline unsigned floorlog2(unsigned value)
{
    return 31 - __builtin_clz(value);
}

/* The s field encodes log2(size) - 9 (minimum fpage size is 512 = 2^9).
 * FIX (latent bug): The original missed the - 9, producing fpages 512x
 * too large. This function is currently unused but was clearly wrong. */
inline L4_fpage_t L4_fpage(unsigned base_address, int fpage_size)
{
    return (L4_fpage_t){
        .s = floorlog2(fpage_size) - 9, .b = base_address >> 9, .perm = 0};
}

inline L4_fpage_t L4_fpage_log2(unsigned base_address, int fpage_size_log2)
{
    return (L4_fpage_t){
        .s = fpage_size_log2 - 9, .b = base_address >> 9, .perm = 0};
}

inline unsigned L4_address(L4_fpage_t fpage) { return fpage.b << 9; }

inline unsigned L4_size(L4_fpage_t fpage) { return 1 << (fpage.s + 9); }
inline unsigned L4_size_log2(L4_fpage_t fpage) { return fpage.s + 9; }
inline unsigned L4_rights(L4_fpage_t fpage) { return fpage.perm; }
inline void L4_set_rights(L4_fpage_t *fpage, unsigned access_rights)
{
    fpage->perm = access_rights;
}
inline L4_fpage_t L4_fpage_add_rights(L4_fpage_t page, unsigned rights)
{
    page.perm |= rights;
    return page;
}
inline L4_fpage_t *L4_fpage_add_rights_to(L4_fpage_t *page, unsigned rights)
{
    page->perm |= rights;
    return page;
}
/* Remove the given rights from the fpage.
 * FIX (bug #3): The original used &= rights which KEPT only those rights
 * and stripped everything else — the exact inverse of the intended behavior.
 * Must be &= ~rights to actually remove the specified rights. */
inline L4_fpage_t L4_fpage_remove_rights(L4_fpage_t page, unsigned rights)
{
    page.perm &= ~rights;
    return page;
}
inline L4_fpage_t *L4_fpage_remove_right_from(L4_fpage_t *page, unsigned rights)
{
    page->perm &= ~rights;
    return page;
}

// Non-standard extension
union L4_unmap_control
{
    struct
    {
        unsigned k : 6;
        unsigned f : 1;
        unsigned reserved : 25;
    };
    unsigned raw;
};
typedef union L4_unmap_control L4_unmap_control_t;

inline void L4_unmap(unsigned control)
{
    register unsigned rcontrol asm("r0") = control;
    asm volatile("movs r7, %[SYS_UNMAP]\n\t"
                 "svc #0\n\t" ::[SYS_UNMAP] "i"(SYS_UNMAP),
                 "r"(rcontrol));
}

L4_fpage_t L4_unmap_fpage(L4_fpage_t f);
void L4_unmap_fpages(unsigned n, L4_fpage_t *fpages);
L4_fpage_t L4_flush_fpage(L4_fpage_t f);
void L4_flush_fpages(unsigned count, L4_fpage_t *pages);
L4_fpage_t L4_get_status(L4_fpage_t fpage);

inline bool L4_was_referenced(L4_fpage_t fpage)
{
    return (fpage.perm & L4_readable) != 0;
}

inline bool L4_was_written(L4_fpage_t fpage)
{
    return (fpage.perm & L4_writable) != 0;
}

inline bool L4_was_executed(L4_fpage_t fpage)
{
    return (fpage.perm & L4_executable) != 0;
}

// 4.3 Space Control

inline unsigned L4_space_control(L4_thread_id space_specifier, unsigned control,
                                 L4_fpage_t kip_area, L4_fpage_t utcb_area,
                                 L4_thread_id redirector, unsigned *old_control)
{
    register unsigned result asm("r0");
    register unsigned rspace_specifier asm("r0") = space_specifier;
    register unsigned rcontrol asm("r1") = control;
    register unsigned rkip_area asm("r2") = kip_area.raw;
    register unsigned rutcb_area asm("r3") = utcb_area.raw;
    register unsigned rredirector asm("r4") = redirector;
    asm volatile("movs r7, %[SYS_SPACE_CONTROL]\n\t"
                 "svc #0\n\t"
                 : "=r"(result), "=r"(control)
                 : [SYS_SPACE_CONTROL] "i"(SYS_SPACE_CONTROL),
                   "0"(rspace_specifier), "1"(rcontrol), "r"(rkip_area),
                   "r"(rutcb_area), "r"(rredirector)
                 : "r7");
    *old_control = control;
    return result;
}

#endif
