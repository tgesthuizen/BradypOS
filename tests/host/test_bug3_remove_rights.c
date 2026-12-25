/*
 * Host-side test for Bug #3: L4_fpage_remove_rights() is inverted.
 *
 * The bug: remove_rights() uses &= rights which KEEPS only those rights
 * and strips everything else — the exact inverse of the intended behavior.
 *
 * Build: gcc -o /tmp/test_bug3 tests/host/test_bug3_remove_rights.c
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

enum
{
    L4_readable = 0b0100,
    L4_writable = 0b0010,
    L4_executable = 0b0001,
};

/* Original (buggy) implementation */
static inline L4_fpage_t remove_rights_broken(L4_fpage_t page, unsigned rights)
{
    page.perm &= rights;
    return page;
}

/* Fixed implementation */
static inline L4_fpage_t remove_rights_fixed(L4_fpage_t page, unsigned rights)
{
    page.perm &= ~rights;
    return page;
}

static L4_fpage_t make_fpage(unsigned perm)
{
    L4_fpage_t fp = {.raw = 0};
    fp.perm = perm;
    fp.s = 0;
    fp.b = 0x100000; /* 0x20000000 >> 9 */
    return fp;
}

int main(void)
{
    int bug_present = 0;
    int fixed_ok = 1;

    printf("Bug #3: L4_fpage_remove_rights() test\n");
    printf("=====================================\n\n");

    L4_fpage_t rwx = make_fpage(L4_readable | L4_writable | L4_executable);

    struct
    {
        const char *name;
        unsigned remove;
        unsigned expected_after;
    } cases[] = {
        {"remove W from RWX", L4_writable, L4_readable | L4_executable},
        {"remove R from RWX", L4_readable, L4_writable | L4_executable},
        {"remove X from RWX", L4_executable, L4_readable | L4_writable},
        {"remove RW from RWX", L4_readable | L4_writable, L4_executable},
        {"remove RWX from RWX", L4_readable | L4_writable | L4_executable, 0},
        {"remove nothing", 0, L4_readable | L4_writable | L4_executable},
    };

    printf("Testing BROKEN implementation (current code):\n");
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        L4_fpage_t result = remove_rights_broken(rwx, cases[i].remove);
        const char *status =
            (result.perm == cases[i].expected_after) ? "PASS" : "FAIL";
        if (result.perm != cases[i].expected_after)
            bug_present = 1;
        printf("  [%s] %s: got 0x%x, expected 0x%x\n", status, cases[i].name,
               result.perm, cases[i].expected_after);
    }

    printf("\nTesting FIXED implementation:\n");
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        L4_fpage_t result = remove_rights_fixed(rwx, cases[i].remove);
        const char *status =
            (result.perm == cases[i].expected_after) ? "PASS" : "FAIL";
        if (result.perm != cases[i].expected_after)
            fixed_ok = 0;
        printf("  [%s] %s: got 0x%x, expected 0x%x\n", status, cases[i].name,
               result.perm, cases[i].expected_after);
    }

    printf("\n=====================================\n");
    if (bug_present)
    {
        printf("BUG PRESENT: remove_rights() is inverted (keeps rights instead "
               "of removing)\n");
        printf(
            "Root cause: page.perm &= rights should be page.perm &= ~rights\n");
    }
    else
    {
        printf("BUG NOT PRESENT: remove_rights() works correctly\n");
    }
    printf("Fixed implementation: %s\n", fixed_ok ? "OK" : "ALSO BROKEN");

    return bug_present ? 1 : 0;
}
