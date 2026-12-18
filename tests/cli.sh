#!/bin/sh
set -eu
binary="$1"

result="$("$binary" replay examples/workload.trace)"
printf '%s\n' "$result" | grep -q 'resize no-space'
printf '%s\n' "$result" | grep -q 'requested=0 reserved=0 free=4096 largest-free=4096'
printf '%s\n' "$result" | grep -q 'free bad-pointer'
result="$(printf 'arena 64 1\nalloc 1 24\nexpect no-space alloc 2 1\n' | "$binary" replay -)"
printf '%s\n' "$result" | grep -q 'alloc no-space'
if printf 'arena 1024 8\nalloc 1 999999999999999999999\n' | "$binary" replay - >/dev/null 2>&1; then
    printf '%s\n' 'unexpected acceptance of overflowing trace value' >&2
    exit 1
fi
if printf 'arena 1024 8\nalloc 1 4\000\n' | "$binary" replay - >/dev/null 2>&1; then
    printf '%s\n' 'unexpected acceptance of NUL in trace' >&2
    exit 1
fi
"$binary" bench 20 34 1 | grep -q 'sample=1 seed=34 ops=20'

result="$("$binary" replay - <<'TRACE'
arena 4096 32
alloc 1 4
expect bad-argument assert-byte 1 0
fill 1 19
resize 1 8
assert-byte 1 19 4
expect bad-argument assert-byte 1 19
resize 1 2
assert-byte 1 19
TRACE
)"
printf '%s\n' "$result" | grep -q 'assert-byte bad-argument'

budget_trace() {
    printf '%s\n' 'arena 262144 1' 'alloc 1 262112'
    repeat=0
    while [ "$repeat" -lt 256 ]; do
        printf '%s\n' 'resize 1 262112'
        repeat=$((repeat + 1))
    done
    printf '%s\n' 'expect no-space resize 1 262112'
}
budget_code=0
budget_trace | "$binary" replay - >/dev/null 2>&1 || budget_code=$?
test "$budget_code" -eq 2

printf 'arena 1024 8\nassert-stat free 1024\nalloc 1 24\nassert-stat live 1\nassert-stat requested 24\n' | "$binary" replay - >/dev/null
for assertion in 'largest-free 0' 'free-spans 2' 'unknown 0' 'live -1'; do
    status=0
    printf 'arena 1024 8\nassert-stat %s\n' "$assertion" | "$binary" replay - >/dev/null 2>&1 || status=$?
    test "$status" = 1
done
