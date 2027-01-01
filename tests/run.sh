#!/usr/bin/env bash
set -euo pipefail

cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
build_dir=$(mktemp -d)
trap 'rm -rf -- "$build_dir"' EXIT
ulimit -c 0

cc=${CC:-gcc}
flags=(-std=c11 -pedantic-errors -Wall -Wextra -O2 -I.)

printf '%s\n' 'Checking strict C11 and individual stack frames'
"$cc" "${flags[@]}" -Werror=implicit-function-declaration -Werror=int-conversion \
    -Werror=frame-larger-than=16384 -c regex.c -o "$build_dir/regex.o"

"$cc" "${flags[@]}" tests/test_regex.c "$build_dir/regex.o" -o "$build_dir/test_regex"
"$build_dir/test_regex"

"$cc" "${flags[@]}" tests/allocations.c "$build_dir/regex.o" \
    -Wl,--wrap=malloc,--wrap=calloc,--wrap=strdup,--wrap=free -o "$build_dir/allocations"
"$build_dir/allocations"

printf '%s\n' 'All tests passed.'
