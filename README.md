# Arenasift

Arenasift is a C allocator for fixed-size arenas. Each arena provides its own
aligned allocation, free, resize and diagnostics. The replay tool shows how a
sequence of allocation sizes and lifetimes changes the available spans.

## Build and replay

Use Clang, Make and a POSIX C library on Linux or macOS.

```sh
make -j1
build/arenasift replay examples/workload.trace
build/arenasift bench 10000 34 5
make -j1 install PREFIX="$HOME/.local"
```

The example fills an allocation, grows it, verifies the original prefix, and
demonstrates a failed grow that leaves the data live. After freeing everything
it displays one free span covering all 4,096 bytes.

Replay reads ASCII trace lines. Blank lines and text after `#` are ignored.
The first operation initializes the arena. Allocation IDs are integers 1–1024
and can be reused after free. Numeric fields are decimal.

| Trace line | Effect |
|---|---|
| `arena BYTES RECORDS` | Create one arena and cap its span records |
| `alloc ID BYTES [ALIGNMENT]` | Allocate bytes and assign a trace ID |
| `resize ID BYTES` | Preserve its prefix and alignment. Zero releases the ID |
| `free ID` | Release a live ID |
| `fill ID BYTE` | Fill the requested payload |
| `assert-byte ID BYTE [PREFIX]` | Check a prefix or whole payload initialized by earlier trace fills |
| `assert-stat FIELD VALUE` | Check `requested`, `free` or `largest-free` in bytes, or the `live` or `free-spans` count. Uses one inspection scan |
| `check` | Validate metadata and live guards |
| `inspect` | Show stats and span offsets |
| `expect STATUS OPERATION ...` | Accept one expected `no-space`, `bad-pointer` or `bad-argument` |

Replay exits 0 when every assertion and outcome matches, 1 on a mismatch or
allocator diagnostic, 2 when a replay work budget runs out, 64 for invalid CLI
input or trace framing, and 74 on output failure. An expected allocator outcome
cannot override a replay budget. Pass `-` for stdin. Inspection displays
offsets instead of virtual addresses so repeated runs can be compared.

## Embed it

Include `arenasift.h` and link `libarenasift.a`. No allocator interposition
or initialization of global allocator state is required.

```c
#include <arenasift.h>

int main(void) {
    as_arena *arena;
    void *buffer;
    if (as_create(&arena, 65536, 512) != AS_OK) return 1;
    if (as_alloc(arena, 256, 64, &buffer) != AS_OK) {
        as_destroy(arena);
        return 1;
    }
    as_result result = as_resize(arena, buffer, 512, &buffer);
    if (result == AS_OK) result = as_free(arena, buffer);
    as_destroy(arena);
    return result == AS_OK ? 0 : 1;
}
```

Arena capacity is 64 bytes to 16 MiB in multiples of 16. Record count is
1–4,096. Requested alignments are powers of two from 16 through 4,096 bytes.
Zero alignment uses 16 bytes. Resize preserves original alignment and
existing bytes through the smaller requested size. Failure leaves the old
allocation and result variable unchanged. Allocate and free accept valid
objects and documented arguments only. Keep output objects outside managed
arena memory. Serialize calls and overlapping payload access per arena.

Read [design and invariants](docs/design.md), [verification and measurement](docs/verification.md),
and [security and detection limits](SECURITY.md).
