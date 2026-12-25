/*
 * Minimal C-locale provision for newlib programs.
 *
 * newlib's vfprintf() queries the locale (via _localeconv_r) for the
 * decimal point even when only integer formats are used. The full
 * locale machinery (libc/locale) is not part of the BradypOS newlib
 * build (__HAVE_LOCALE_INFO__ is undefined, single "C" locale), so this
 * file provides the C-locale answer directly -- the same role a
 * libgloss port plays for the underscored syscalls.
 */

#include <locale.h>
#include <stddef.h>

struct _reent;

static char c_decimal_point[] = ".";
static char c_empty[] = "";

static struct lconv c_locale = {
    .decimal_point = c_decimal_point,
    .thousands_sep = c_empty,
    .grouping = c_empty,
    .int_curr_symbol = c_empty,
    .currency_symbol = c_empty,
    .mon_decimal_point = c_empty,
    .mon_thousands_sep = c_empty,
    .mon_grouping = c_empty,
    .positive_sign = c_empty,
    .negative_sign = c_empty,
    .int_frac_digits = 0,
    .frac_digits = 0,
    .p_cs_precedes = 0,
    .p_sep_by_space = 0,
    .n_cs_precedes = 0,
    .n_sep_by_space = 0,
    .p_sign_posn = 0,
    .n_sign_posn = 0,
    .int_n_cs_precedes = 0,
    .int_n_sep_by_space = 0,
    .int_n_sign_posn = 0,
    .int_p_cs_precedes = 0,
    .int_p_sep_by_space = 0,
    .int_p_sign_posn = 0,
};

struct lconv *_localeconv_r(struct _reent *reent)
{
    (void)reent;
    return &c_locale;
}
