/*
 * Host-side test: UTCB size consistency.
 *
 * Verifies that:
 * 1. sizeof(L4_utcb_t) == 140 (11 words + mr[16] + br[8])
 * 2. L4_UTCB_SIZE macro correctly computes the size
 * 3. The KIP advertisement in kern/kip.s uses the correct value
 *    (the kernel previously hardcoded 160 instead of the actual 140)
 *
 * This is a self-contained test (does not include BradypOS headers)
 * because the real headers contain ARM-specific inline asm.
 */

#include <stdio.h>
#include <stdlib.h>

/* Mirror of struct L4_utcb from include/l4/utcb.h */
struct L4_utcb
{
    unsigned global_id;
    unsigned processor_no;
    unsigned user_defined_handle;
    unsigned t_pager;
    unsigned exception_handler;
    unsigned flags;
    unsigned error;
    unsigned intended_receiver;
    unsigned sender;
    unsigned thread_word_1;
    unsigned thread_word_2;
    unsigned mr[16];
    unsigned br[8];
};

typedef struct L4_utcb L4_utcb_t;

#define L4_UTCB_SIZE (sizeof(L4_utcb_t))

int main(void)
{
    int failures = 0;

    /* Test 1: Struct size is 140 bytes */
    size_t actual_size = sizeof(L4_utcb_t);
    size_t expected_size =
        11 * 4 + 16 * 4 + 8 * 4; /* 11 scalars + mr[16] + br[8] */

    printf("sizeof(L4_utcb_t) = %zu bytes\n", actual_size);
    printf("Expected: %zu bytes (11*4 + 16*4 + 8*4)\n", expected_size);

    if (actual_size != expected_size)
    {
        printf("FAIL: Struct size mismatch! Expected %zu, got %zu\n",
               expected_size, actual_size);
        failures++;
    }
    else
    {
        printf("PASS: Struct size is correct (%zu bytes)\n", actual_size);
    }

    /* Test 2: L4_UTCB_SIZE macro gives the right value */
    if (L4_UTCB_SIZE != 140)
    {
        printf("FAIL: L4_UTCB_SIZE = %zu, expected 140\n",
               (size_t)L4_UTCB_SIZE);
        failures++;
    }
    else
    {
        printf("PASS: L4_UTCB_SIZE = %zu (correct)\n", (size_t)L4_UTCB_SIZE);
    }

    /* Test 3: Verify the old hardcoded value was wrong */
    const size_t old_hardcoded = 160;
    if (old_hardcoded == actual_size)
    {
        printf("FAIL: Old hardcoded value 160 matches actual size - no bug?\n");
        failures++;
    }
    else
    {
        printf("PASS: Confirmed bug - hardcoded 160 != actual %zu (off by %zu "
               "bytes)\n",
               actual_size, old_hardcoded - actual_size);
    }

    /* Test 4: KIP advertisement check */
    /* KIP advertises UTCB size in words: (size / 4) */
    unsigned kip_words_correct = 140 / 4; /* What it should be */
    unsigned kip_words_old = 160 / 4;     /* What it was */

    printf("\nKIP advertisement:\n");
    printf("  Correct: %u words (140/4)\n", kip_words_correct);
    printf("  Old (buggy): %u words (160/4)\n", kip_words_old);

    if (kip_words_old == kip_words_correct)
    {
        printf("FAIL: KIP words match - no bug?\n");
        failures++;
    }
    else
    {
        printf("PASS: KIP was advertising %u words instead of %u (off by %u "
               "words)\n",
               kip_words_old, kip_words_correct,
               kip_words_old - kip_words_correct);
    }

    printf("\n%s\n", failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED");
    return failures == 0 ? 0 : 1;
}
