/*
 * floattest -- float printf/scanf (%f) investigation program for BradypOS,
 * built through bradypos_add_standard_program() (cmake/BradyposProgram.cmake)
 * against the pure-cmake newlib build.
 *
 * Verifies, with machine-checkable PASS/FAIL lines on the terminal
 * service (stdout -> pl011 -> UART0):
 *   1. snprintf/printf %f, %e, %g formatting of exact and inexact values.
 *   2. Runtime (non-constant-folded) float division feeding %f -- this is
 *      what pulls libgcc's divdf3 into the link.
 *   3. sscanf %f/%lf parsing (vfscanf's FLOATING_POINT path, which uses
 *      _strtod_r).
 *
 * Each case formats into a static buffer with snprintf and strcmp-compares
 * against the expected string, so the emulator output is self-checking;
 * the exit code is the number of failed cases.
 *
 * stdout gets a user-provided static buffer via setvbuf so the stdio
 * buffer itself never needs malloc (cf. usr/hello).
 */

#include <stdio.h>
#include <string.h>

static int failures;

static void check(const char *what, const char *got, const char *want)
{
    if (strcmp(got, want) == 0)
    {
        printf("PASS %s: \"%s\"\n", what, got);
    }
    else
    {
        printf("FAIL %s: got \"%s\" want \"%s\"\n", what, got, want);
        ++failures;
    }
}

#define CHECK_FMT(what, want, ...)                                             \
    do                                                                         \
    {                                                                          \
        snprintf(numbuf, sizeof numbuf, __VA_ARGS__);                          \
        check(what, numbuf, want);                                             \
    } while (0)

int main(void)
{
    static char stdout_buf[512];
    static char numbuf[64];
    setvbuf(stdout, stdout_buf, _IOFBF, sizeof stdout_buf);

    printf("FLOATTEST-BEGIN\n");

    /* Exact values. */
    CHECK_FMT("fmt-f-1.5", "1.500000", "%f", 1.5);
    CHECK_FMT("fmt-f-neg", "-2.750000", "%f", -2.75);
    CHECK_FMT("fmt-f-prec", "3.14", "%.2f", 3.14159);
    CHECK_FMT("fmt-f-large", "123456.789000", "%f", 123456.789);
    CHECK_FMT("fmt-e", "1.500000e+00", "%e", 1.5);
    CHECK_FMT("fmt-g", "0.25", "%g", 0.25);

    /* Runtime float division (volatile defeats constant folding): pulls
     * libgcc divdf3 into the link and exercises the dtoa path with an
     * inexact result. */
    volatile double one = 1.0;
    volatile double three = 3.0;
    const double third = one / three;
    CHECK_FMT("fmt-f-div", "0.333333", "%f", third);

    /* Direct printf to stdout (not just snprintf). */
    printf("direct-printf-f: %f\n", 1.5);

    /* scanf %f via sscanf (svfscanf -> vfscanf FLOATING_POINT path,
     * which parses through _strtod_r). */
    {
        float f = 0.0f;
        double d = 0.0;
        int n1 = sscanf("2.5", "%f", &f);
        int n2 = sscanf("-0.125", "%lf", &d);
        if (n1 == 1 && f == 2.5f)
            printf("PASS scanf-f: parsed 2.5 exactly\n");
        else
        {
            printf("FAIL scanf-f: n=%d f==2.5f is %d\n", n1, f == 2.5f);
            ++failures;
        }
        if (n2 == 1 && d == -0.125)
            printf("PASS scanf-lf: parsed -0.125 exactly\n");
        else
        {
            printf("FAIL scanf-lf: n=%d d==-0.125 is %d\n", n2, d == -0.125);
            ++failures;
        }
        /* Show the parsed values through the %f path as well. */
        CHECK_FMT("scanf-f-echo", "2.500000", "%f", (double)f);
        CHECK_FMT("scanf-lf-echo", "-0.125000", "%f", d);
    }

    printf("FLOATTEST-RESULT %s (%d failures)\n",
           failures == 0 ? "PASS" : "FAIL", failures);
    printf("FLOATTEST-END\n");
    return failures;
}
