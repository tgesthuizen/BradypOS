/*
 * Host-side test for Bug #2: floorlog2() returns garbage.
 *
 * The bug: floorlog2() uses sizeof(value) (4 bytes) instead of the bit
 * width (32), producing floorlog2(512) = 0xFFFFFFEE instead of 9.
 *
 * This test is self-contained (copies the function) because the real
 * header has ARM-specific register asm that doesn't compile on x86.
 *
 * Build: gcc -o /tmp/test_bug2 tests/host/test_bug2_floorlog2.c
 * Run:   /tmp/test_bug2
 * Exit:  0 = bug NOT present (fixed), 1 = bug present (broken)
 */

#include <stdio.h>

/* Original (buggy) implementation from include/l4/space.h */
static inline unsigned floorlog2_broken(unsigned value)
{
    return sizeof(value) - __builtin_clz(value);
}

/* Fixed implementation */
static inline unsigned floorlog2_fixed(unsigned value)
{
    return sizeof(value) * 8 - 1 - __builtin_clz(value);
}

int main(void)
{
    int bug_present = 0;

    printf("Bug #2: floorlog2() test\n");
    printf("=========================\n\n");

    struct
    {
        unsigned input;
        unsigned expected;
    } cases[] = {
        {1, 0},     {2, 1},     {4, 2},      {512, 9},
        {1024, 10}, {4096, 12}, {65536, 16}, {1u << 31, 31},
    };

    printf("Testing BROKEN implementation (current code):\n");
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        unsigned result = floorlog2_broken(cases[i].input);
        unsigned expected = cases[i].expected;
        const char *status = (result == expected) ? "PASS" : "FAIL";
        if (result != expected)
            bug_present = 1;
        printf("  [%s] floorlog2(%u) = %u (0x%x), expected %u\n", status,
               cases[i].input, result, result, expected);
    }

    printf("\nTesting FIXED implementation:\n");
    int fixed_ok = 1;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        unsigned result = floorlog2_fixed(cases[i].input);
        unsigned expected = cases[i].expected;
        const char *status = (result == expected) ? "PASS" : "FAIL";
        if (result != expected)
            fixed_ok = 0;
        printf("  [%s] floorlog2(%u) = %u, expected %u\n", status,
               cases[i].input, result, expected);
    }

    printf("\n=========================\n");
    if (bug_present)
    {
        printf("BUG PRESENT: floorlog2() returns garbage values\n");
        printf("Root cause: sizeof(value) is 4 (bytes), not 32 (bits)\n");
    }
    else
    {
        printf("BUG NOT PRESENT: floorlog2() works correctly\n");
    }
    printf("Fixed implementation: %s\n", fixed_ok ? "OK" : "ALSO BROKEN");

    return bug_present ? 1 : 0;
}
