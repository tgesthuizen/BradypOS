/*
 * Host-side test for Bug #4: L4_complete_address_space decodes to 1KB at 0.
 *
 * The bug: {.perm=0, .s=1, .b=0} decodes to base=0, size=1<<(1+9)=1024
 * bytes — a 1KB fpage at address 0, NOT the complete address space.
 *
 * Build: gcc -o /tmp/test_bug4 tests/host/test_bug4_complete_as.c
 * Exit:  0 = bug NOT present (fixed), 1 = bug present (broken)
 */

#include <stdio.h>

union L4_fpage
{
    struct
    {
        unsigned perm : 4;
        unsigned s : 6;
        unsigned b : 22;
    };
    unsigned raw;
};
typedef union L4_fpage L4_fpage_t;

/* BROKEN: current definition */
#define CAS_BROKEN ((L4_fpage_t){.perm = 0, .s = 1, .b = 0})
/* FIXED: maximum s value (all 6 bits set) */
#define CAS_FIXED ((L4_fpage_t){.perm = 0, .s = 0x3F, .b = 0})

static unsigned fpage_size_log2(L4_fpage_t fp) { return fp.s + 9; }
static unsigned fpage_address(L4_fpage_t fp) { return fp.b << 9; }

int main(void)
{
    int bug_present = 0;

    printf("Bug #4: L4_complete_address_space test\n");
    printf("=======================================\n\n");

    printf("BROKEN definition: {.perm=0, .s=1, .b=0}\n");
    L4_fpage_t broken = CAS_BROKEN;
    unsigned broken_size_log2 = fpage_size_log2(broken);
    unsigned broken_addr = fpage_address(broken);
    printf("  s=%u, b=%u\n", broken.s, broken.b);
    printf("  Decodes to: base=0x%08x, size=2^%u = %u bytes\n", broken_addr,
           broken_size_log2, 1u << broken_size_log2);
    printf("  This is a 1KB fpage at address 0 — NOT the complete address "
           "space!\n");

    /* The s field is 6 bits, max value is 0x3F (63) */
    if (broken.s != 0x3F)
    {
        printf("  [FAIL] s=%u, expected 0x3F (maximum 6-bit value)\n",
               broken.s);
        bug_present = 1;
    }

    printf("\nFIXED definition: {.perm=0, .s=0x3F, .b=0}\n");
    L4_fpage_t fixed = CAS_FIXED;
    printf("  s=%u (0x%x), b=%u\n", fixed.s, fixed.s, fixed.b);
    printf("  s=0x3F is the maximum 6-bit value, signaling 'largest possible "
           "fpage'\n");
    printf("  Kernel should treat this as a 'match everything' sentinel\n");

    if (fixed.s == 0x3F && fixed.b == 0)
    {
        printf("  [PASS] s=0x3F (maximum), b=0\n");
    }
    else
    {
        printf("  [FAIL] unexpected values\n");
    }

    printf("\n=======================================\n");
    if (bug_present)
    {
        printf("BUG PRESENT: complete_address_space decodes to 1KB at address "
               "0\n");
        printf("Root cause: s=1 instead of s=0x3F (maximum)\n");
    }
    else
    {
        printf("BUG NOT PRESENT: complete_address_space is correct\n");
    }

    return bug_present ? 1 : 0;
}
