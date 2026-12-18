#define _POSIX_C_SOURCE 200809L

#include "arenasift.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_HANDLES 1024u
#define MAX_LINES 10000u
#define LINE_BYTES 256u
#define MAX_MEMORY_WORK (64u * 1024u * 1024u)
#define MAX_INSPECT_WORK (16u * 1024u * 1024u)
#define MAX_PRINTED_SPANS 50000u

typedef struct {
    void *address;
    size_t size;
    size_t initialized;
} handle;

typedef struct {
    as_arena *arena;
    handle handles[MAX_HANDLES + 1];
    size_t scan_cost;
    size_t inspect_work;
    size_t memory_work;
    size_t printed_spans;
    const char *limit_reason;
} replay;

static int read_number(const char *s, size_t *out) {
    if (*s == '\0') {
        return 0;
    }
    size_t value = 0;
    const unsigned char *cursor = (const unsigned char *)s;
    for (; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') {
            return 0;
        }
        size_t digit = (size_t)(*cursor - '0');
        if (value > (SIZE_MAX - digit) / 10u) {
            return 0;
        }
        value = value * 10u + digit;
    }
    *out = value;
    return 1;
}

static int read_line(FILE *file, char line[LINE_BYTES]) {
    size_t length = 0;
    int c;
    while ((c = fgetc(file)) != EOF && c != '\n') {
        if (length + 1u >= LINE_BYTES || c >= 127 ||
            (c < 32 && c != '\t' && c != '\r')) {
            return -1;
        }
        line[length++] = (char)c;
    }
    if (ferror(file)) {
        return -1;
    }
    if (c == EOF && length == 0) {
        return 0;
    }
    line[length] = '\0';
    return 1;
}

static size_t split(char *line, char **fields, size_t capacity) {
    char *comment = strchr(line, '#');
    if (comment != NULL) {
        *comment = '\0';
    }
    size_t count = 0;
    char *remaining = NULL;
    for (char *word = strtok_r(line, " \t\r", &remaining); word != NULL;
         word = strtok_r(NULL, " \t\r", &remaining)) {
        if (count == capacity) {
            return capacity + 1u;
        }
        fields[count++] = word;
    }
    return count;
}

static as_result allocate(replay *r, size_t n, char **f) {
    size_t id, size, alignment = 0;
    if ((n != 3 && n != 4) || !read_number(f[1], &id) || id == 0 || id > MAX_HANDLES ||
        !read_number(f[2], &size) || (n == 4 && !read_number(f[3], &alignment))) {
        return AS_BAD_ARGUMENT;
    }
    handle *h = &r->handles[id];
    if (h->address != NULL) {
        return AS_BAD_ARGUMENT;
    }
    as_result result = as_alloc(r->arena, size, alignment, &h->address);
    if (result == AS_OK) {
        h->size = size;
        h->initialized = 0;
    }
    return result;
}

static as_result alter(replay *r, size_t n, char **f, int is_resize) {
    size_t id, size = 0;
    if (n != (is_resize ? 3u : 2u) || !read_number(f[1], &id) || id == 0 ||
        id > MAX_HANDLES || (is_resize && !read_number(f[2], &size))) {
        return AS_BAD_ARGUMENT;
    }
    handle *h = &r->handles[id];
    if (h->address == NULL) {
        return AS_BAD_POINTER;
    }
    if (is_resize) {
        size_t possible_copy = size < h->size ? size : h->size;
        if (possible_copy > MAX_MEMORY_WORK - r->memory_work) {
            r->limit_reason = "trace byte-work budget reached";
            return AS_NO_SPACE;
        }
        r->memory_work += possible_copy;
    }
    as_result result = is_resize ? as_resize(r->arena, h->address, size, &h->address)
                                 : as_free(r->arena, h->address);
    if (result == AS_OK) {
        h->size = size;
        if (h->initialized > size) {
            h->initialized = size;
        }
        if (!is_resize) {
            h->address = NULL;
        }
    }
    return result;
}

static as_result payload(replay *r, size_t n, char **f, int fill) {
    size_t id, byte, limit;
    if ((n != 3 && (fill || n != 4)) || !read_number(f[1], &id) || id == 0 ||
        id > MAX_HANDLES || !read_number(f[2], &byte) || byte > 255) {
        return AS_BAD_ARGUMENT;
    }
    handle *h = &r->handles[id];
    if (h->address == NULL) {
        return AS_BAD_POINTER;
    }
    limit = h->size;
    if (n == 4 && (!read_number(f[3], &limit) || limit > h->size)) {
        return AS_BAD_ARGUMENT;
    }
    if (!fill && limit > h->initialized) {
        return AS_BAD_ARGUMENT;
    }
    if (limit > MAX_MEMORY_WORK - r->memory_work) {
        r->limit_reason = "trace byte-work budget reached";
        return AS_NO_SPACE;
    }
    r->memory_work += limit;
    if (fill) {
        memset(h->address, (int)byte, limit);
        h->initialized = limit;
        return AS_OK;
    }
    const unsigned char *data = h->address;
    for (size_t i = 0; i < limit; ++i) {
        if (data[i] != byte) {
            return AS_CORRUPT;
        }
    }
    return AS_OK;
}

static void print_stats(const as_stats *stats) {
    double external = stats->free_bytes == 0 ? 0.0
        : 1.0 - (double)stats->largest_free / (double)stats->free_bytes;
    printf("capacity=%zu requested=%zu reserved=%zu free=%zu largest-free=%zu\n",
           stats->capacity, stats->requested, stats->reserved, stats->free_bytes,
           stats->largest_free);
    printf("internal-overhead=%zu external-fragmentation=%.4f live=%u free-spans=%u "
           "records=%u/%u metadata=%zu peak-requested=%zu\n",
           stats->internal_overhead, external, stats->live_allocations, stats->free_spans,
           stats->active_records, stats->record_limit, stats->metadata_bytes,
           stats->peak_requested);
}

static as_result diagnose(replay *r, int inspect, const char *field, size_t expected) {
    size_t cost = r->scan_cost * (inspect ? 2u : 1u);
    if (cost > MAX_INSPECT_WORK - r->inspect_work) {
        r->limit_reason = "trace inspection-work budget reached";
        return AS_NO_SPACE;
    }
    r->inspect_work += cost;
    if (field != NULL) {
        as_stats stats;
        as_result result = as_snapshot(r->arena, &stats, NULL, 0, NULL);
        if (result != AS_OK) {
            return result;
        }
        size_t actual;
        if (strcmp(field, "requested") == 0) {
            actual = stats.requested;
        } else if (strcmp(field, "free") == 0) {
            actual = stats.free_bytes;
        } else if (strcmp(field, "largest-free") == 0) {
            actual = stats.largest_free;
        } else if (strcmp(field, "live") == 0) {
            actual = stats.live_allocations;
        } else if (strcmp(field, "free-spans") == 0) {
            actual = stats.free_spans;
        } else {
            return AS_BAD_ARGUMENT;
        }
        if (actual != expected) {
            fprintf(stderr, "arenasift: %s expected %zu, observed %zu\n", field, expected, actual);
            return AS_CORRUPT;
        }
        return AS_OK;
    }
    if (!inspect) {
        as_issue issue;
        as_result status = as_check(r->arena, &issue);
        if (status != AS_OK) {
            fprintf(stderr, "%s at offset %zu for ticket %" PRIu64 "\n",
                    as_issue_name(issue.kind), issue.offset, issue.ticket);
        }
        return status;
    }
    as_stats stats;
    size_t count;
    as_result result = as_snapshot(r->arena, NULL, NULL, 0, &count);
    if (result != AS_OK) {
        return result;
    }
    if (count > MAX_PRINTED_SPANS - r->printed_spans) {
        r->limit_reason = "trace span-output budget reached";
        return AS_NO_SPACE;
    }
    as_span *spans = calloc(count, sizeof *spans);
    if (spans == NULL) {
        return AS_NO_SPACE;
    }
    result = as_snapshot(r->arena, &stats, spans, count, NULL);
    if (result == AS_OK) {
        r->printed_spans += count;
        print_stats(&stats);
        puts("  start   bytes  status   payload requested  align  ticket  guards");
        for (size_t i = 0; i < count; ++i) {
            as_span s = spans[i];
            printf("%7zu %7zu  %-6s %8zu %9zu %6zu %7" PRIu64 "  %s\n",
                   s.offset, s.reserved, s.ticket == 0 ? "free" : "live",
                   s.payload_offset, s.requested, s.alignment, s.ticket,
                   s.ticket == 0 ? "-" : s.guards_ok ? "ok" : "damaged");
        }
    }
    free(spans);
    return result;
}

static as_result trace_command(replay *r, size_t n, char **f) {
    if (strcmp(f[0], "arena") == 0) {
        size_t bytes, slots;
        if (n != 3 || r->arena != NULL || !read_number(f[1], &bytes) ||
            !read_number(f[2], &slots) || slots > AS_MAX_RECORDS) {
            return AS_BAD_ARGUMENT;
        }
        as_result result = as_create(&r->arena, bytes, (unsigned)slots);
        if (result == AS_OK) {
            r->scan_cost = bytes / AS_QUANTUM + slots;
        }
        return result;
    }
    if (r->arena == NULL) {
        return AS_BAD_ARGUMENT;
    }
    if (strcmp(f[0], "alloc") == 0) {
        return allocate(r, n, f);
    }
    if (strcmp(f[0], "resize") == 0 || strcmp(f[0], "free") == 0) {
        return alter(r, n, f, strcmp(f[0], "resize") == 0);
    }
    if (strcmp(f[0], "fill") == 0 || strcmp(f[0], "assert-byte") == 0) {
        return payload(r, n, f, strcmp(f[0], "fill") == 0);
    }
    if (n == 3 && strcmp(f[0], "assert-stat") == 0) {
        size_t expected;
        if (!read_number(f[2], &expected)) {
            return AS_BAD_ARGUMENT;
        }
        return diagnose(r, 0, f[1], expected);
    }
    if (n == 1 && (strcmp(f[0], "inspect") == 0 || strcmp(f[0], "check") == 0)) {
        return diagnose(r, strcmp(f[0], "inspect") == 0, NULL, 0);
    }
    return AS_BAD_ARGUMENT;
}

static int allowed_expectation(const char *name) {
    return strcmp(name, "no-space") == 0 || strcmp(name, "bad-pointer") == 0 ||
           strcmp(name, "bad-argument") == 0;
}

static int replay_file(FILE *file) {
    replay r = {0};
    char line[LINE_BYTES];
    size_t line_no = 0;
    int outcome = 0, read;
    while ((read = read_line(file, line)) > 0) {
        if (++line_no > MAX_LINES) {
            fputs("arenasift: trace line budget reached\n", stderr);
            outcome = 2;
            break;
        }
        char *fields[8];
        size_t count = split(line, fields, sizeof fields / sizeof *fields);
        if (count == 0) {
            continue;
        }
        const char *expect = "ok";
        size_t start = 0;
        if (count <= 8 && strcmp(fields[0], "expect") == 0) {
            if (count < 3 || !allowed_expectation(fields[1])) {
                fprintf(stderr, "arenasift: invalid expectation on line %zu\n", line_no);
                outcome = 64;
                break;
            }
            expect = fields[1];
            start = 2;
        }
        if (count > 8) {
            fprintf(stderr, "arenasift: too many fields on line %zu\n", line_no);
            outcome = 64;
            break;
        }
        as_result status = trace_command(&r, count - start, fields + start);
        if (r.limit_reason != NULL) {
            fprintf(stderr, "arenasift: %s at line %zu\n", r.limit_reason, line_no);
            outcome = 2;
            break;
        }
        printf("%zu %s %s\n", line_no, fields[start], as_result_name(status));
        if (strcmp(expect, as_result_name(status)) != 0) {
            fprintf(stderr, "arenasift: line %zu expected %s, received %s\n",
                    line_no, expect, as_result_name(status));
            outcome = 1;
            break;
        }
    }
    if (read < 0 || (!outcome && r.arena == NULL)) {
        fputs("arenasift: invalid or incomplete trace\n", stderr);
        outcome = 64;
    }
    if (outcome == 0) {
        as_issue issue;
        if (as_check(r.arena, &issue) != AS_OK) {
            fprintf(stderr, "arenasift: final validation: %s\n", as_issue_name(issue.kind));
            outcome = 1;
        }
    }
    as_destroy(r.arena);
    return outcome;
}

static uint32_t next_random(uint32_t *state) {
    uint32_t value = *state;
    value ^= value << 13u;
    value ^= value >> 17u;
    value ^= value << 5u;
    *state = value;
    return value;
}

static int bench(size_t steps, uint32_t seed, size_t samples) {
    const size_t cap = 32u * 1024u;
    for (size_t sample = 0; sample < samples; ++sample) {
        as_arena *arena;
        if (as_create(&arena, cap, 256) != AS_OK) {
            return 1;
        }
        void *slots[64] = {0};
        uint32_t random = seed;
        size_t exhausted = 0;
        struct timespec start, stop;
        if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) {
            as_destroy(arena);
            return 1;
        }
        int invalid = 0;
        for (size_t i = 0; i < steps; ++i) {
            uint32_t value = next_random(&random);
            size_t slot = value % 64u;
            size_t bytes = (value >> 10u) % 1024u + 1u;
            as_result status;
            if (slots[slot] == NULL) {
                size_t alignment = (size_t)AS_QUANTUM << ((value >> 25u) % 4u);
                status = as_alloc(arena, bytes, alignment, &slots[slot]);
            } else if ((value & 0x80u) == 0) {
                status = as_resize(arena, slots[slot], bytes, &slots[slot]);
            } else {
                status = as_free(arena, slots[slot]);
                if (status == AS_OK) {
                    slots[slot] = NULL;
                }
            }
            if (status == AS_NO_SPACE) {
                ++exhausted;
            } else if (status != AS_OK) {
                invalid = 1;
                break;
            }
        }
        if (invalid || clock_gettime(CLOCK_MONOTONIC, &stop) != 0 ||
            as_check(arena, NULL) != AS_OK) {
            as_destroy(arena);
            return 1;
        }
        as_stats stats;
        if (as_snapshot(arena, &stats, NULL, 0, NULL) != AS_OK) {
            as_destroy(arena);
            return 1;
        }
        double ns = ((double)stop.tv_sec - (double)start.tv_sec) * 1e9 +
                    ((double)stop.tv_nsec - (double)start.tv_nsec);
        printf("sample=%zu seed=%" PRIu32 " ops=%zu ns/op=%.2f no-space=%zu "
               "capacity=%zu metadata=%zu peak-requested=%zu\n",
               sample + 1u, seed, steps, ns / (double)steps, exhausted,
               stats.capacity, stats.metadata_bytes, stats.peak_requested);
        as_destroy(arena);
    }
    return 0;
}

static int run(int argc, char **argv) {
    if (argc <= 1 || strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0) {
        puts("Usage: arenasift replay TRACE|-\n"
             "       arenasift bench [OPERATIONS [SEED [SAMPLES]]]\n"
             "       arenasift version");
        return argc <= 1 ? 64 : 0;
    }
    if (argc == 2 && strcmp(argv[1], "version") == 0) {
        puts("arenasift 0.1.0");
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "replay") == 0) {
        if (strcmp(argv[2], "-") == 0) {
            return replay_file(stdin);
        }
        int fd = open(argv[2], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            perror("arenasift: open trace");
            return 64;
        }
        struct stat info;
        if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
            close(fd);
            fputs("arenasift: use a readable regular trace file or stdin\n", stderr);
            return 64;
        }
        FILE *file = fdopen(fd, "rb");
        if (file == NULL) {
            perror("arenasift: open trace stream");
            close(fd);
            return 64;
        }
        int result = replay_file(file);
        if (fclose(file) != 0 && result == 0) {
            return 74;
        }
        return result;
    }
    if (argc <= 5 && strcmp(argv[1], "bench") == 0) {
        size_t ops = 10000, seed = 34, samples = 5;
        if ((argc > 2 && !read_number(argv[2], &ops)) ||
            (argc > 3 && !read_number(argv[3], &seed)) ||
            (argc > 4 && !read_number(argv[4], &samples)) ||
            ops < 1 || ops > 100000 || seed < 1 || seed > UINT32_MAX ||
            samples < 1 || samples > 10) {
            fputs("arenasift: expected 1..100000 operations, a nonzero uint32 seed, and 1..10 samples\n",
                  stderr);
            return 64;
        }
        return bench(ops, (uint32_t)seed, samples);
    }
    fputs("arenasift: invalid command; see arenasift help\n", stderr);
    return 64;
}

int main(int argc, char **argv) {
    int result = run(argc, argv);
    if (fflush(stdout) == EOF || ferror(stdout)) {
        return 74;
    }
    return result;
}
