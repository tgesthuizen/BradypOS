#!/bin/sh
# Check that all first-party C sources and headers are clang-format clean
# according to the repository-root .clang-format.
#
# Usage: sh scripts/check-clang-format.sh
# Environment:
#   CLANG_FORMAT  clang-format binary to use (default: clang-format from PATH)
#
# Exit status: 0 if every checked file is formatted, 1 otherwise (all
# offending files are listed on stdout).
#
# IMPORTANT: formatting output differs between clang-format major versions.
# CI pins the latest release, clang-format 23.1.8 (pip wheel), installed in
# a venv inside the builder image (Debian 13's apt ships 19.1.7, which
# formats some files differently). Use the same version locally for
# consistent results:
#   python3 -m venv /tmp/cf && /tmp/cf/bin/pip install clang-format==23.1.8
#   CLANG_FORMAT=/tmp/cf/bin/clang-format sh scripts/check-clang-format.sh
#
# Third-party / vendored code is deliberately NOT checked (see EXCLUDE
# below): it keeps its upstream formatting.

set -u

CF=${CLANG_FORMAT:-clang-format}

# Third-party code merged into this repository; excluded from the check:
#   lib/tinyprintf/  cjlano/tinyprintf (Kustaa Nyholm; LGPL-2.1/BSD-new)
#   lib/elf/elf.h    glibc elf.h (FSF; LGPL-2.1)
#   lib/newlib/      newlib upstream sources (when present on a branch)
#   lib/libyaml/     libyaml 0.2.5 upstream sources (Ingy döt Net /
#                    Kirill Simonov; MIT)

if command -v git >/dev/null 2>&1 && git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    # Local development: check exactly the tracked files.
    FILES=$(git ls-files '*.c' '*.h')
else
    # CI: the checkout action downloads a tarball (the builder image has no
    # git), so enumerate the source directories instead. Skip build dirs.
    FILES=$(for d in boot kern lib usr include tests emulator; do
        [ -d "$d" ] && find "$d" -type f \( -name '*.c' -o -name '*.h' \) -not -path '*/build/*' -not -path '*/build.*/*'
    done)
fi

echo "clang-format version: $($CF --version 2>&1)"

fail=0
count=0
for f in $(echo "$FILES" | grep -v -e '^lib/tinyprintf/' -e '^lib/elf/elf\.h$' -e '^lib/newlib/' -e '^lib/libyaml/'); do
    count=$((count + 1))
    if ! $CF "$f" 2>/dev/null | cmp -s "$f" -; then
        echo "NOT FORMATTED: $f"
        fail=1
    fi
done

if [ "$fail" -eq 0 ]; then
    echo "clang-format check passed ($count files)"
else
    echo "clang-format check FAILED ($count files checked)"
fi
exit "$fail"
