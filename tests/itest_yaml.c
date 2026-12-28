/*
 * itest_yaml -- libyaml integration test suite for standard C (newlib)
 * programs on BradypOS, and the on-device half of the YAML viability
 * assessment (see lib/libyaml/README.md for the measured numbers).
 *
 * The binary is a STANDARD C program built through
 * bradypos_add_standard_program() (like tests/itest_libc.c) and links
 * the vendored libyaml (lib/libyaml, pinned 0.2.5) parser-only variant.
 * It parses a representative BradypOS boot configuration
 * (/etc/boot.yaml, shipped by tests/dist/yaml.yaml) using ONLY the
 * event-based API (yaml_parser_initialize / yaml_parser_set_input_string
 * / yaml_parser_parse / yaml_event_delete / yaml_parser_delete). The DOM
 * loader (yaml_parser_load) is deliberately not used: in libyaml 0.2.5
 * it is iterative (loader.c yaml_parser_load_nodes walks events with an
 * explicit heap loader_ctx stack, so it does not recurse on the C
 * stack), but it keeps the whole document in heap -- per node a
 * yaml_node_t (48 bytes) plus a default-tag yaml_strdup plus
 * items/pairs stacks, each rounding up to a 512-byte page with BradypOS
 * malloc -- where the event API frees every event's strings
 * immediately (measured with BradypOS page-rounding simulation on the
 * host: the DOM of the 852-byte boot config holds 118 pages / 60 KB
 * vs the event parse's 21 pages / 10.5 KB transient, see
 * lib/libyaml/README.md).
 *
 * Reporting uses the same UART protocol as the native suites
 * (tests/framework/itest.h), emitted via newlib printf. stdout is
 * line-buffered on a STATIC buffer (setvbuf below), so reporting never
 * needs malloc. Measurement output goes out as indented lines, which
 * the host runner ignores (they match no protocol pattern).
 *
 * Cases:
 *   boot_config    -- parse /etc/boot.yaml event-by-event, extract
 *                     keys/values by path (nested maps, sequences of
 *                     maps, flow sequences) and verify them
 *   long_scalar     -- a scalar value longer than the (shrunk) input
 *                     raw buffer, proving the reader streams/refills
 *   deep_nesting    -- 32 levels of block-style nesting through the
 *                     event API (heap-based state stack, no C
 *                     recursion), with the stack high-water mark
 *                     measured
 *   flow_queue      -- demonstrates the flow-context token-queue
 *                     penalty: flow collections are queued whole by
 *                     the scanner, so heap peak grows with document
 *                     size, not nesting depth
 *   bad_input       -- a malformed document must fail cleanly with a
 *                     libyaml error, not crash
 *   measure         -- parse time in systick ticks (L4_system_clock),
 *                     heap high-water mark (malloc wrapper accounting,
 *                     requested bytes and 512-byte-page-rounded bytes)
 *                     and stack high-water mark for one boot-config
 *                     parse
 *
 * Run with the yaml distribution (tests/dist/yaml.yaml), e.g.:
 *   python3 tools/mkdist.py --build build --spec tests/dist/yaml.yaml \
 *       -o build/yaml.bin --hex --emit-suite-manifest build/yaml.suites
 * and the emulator runner (tests/emulator/run-integration-tests.ts).
 */

#include <fcntl.h>
#include <l4/schedule.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <yaml.h>

/* ----- mini reporting framework (same wire protocol as itest.h) -------- */

#define SUITE "itest_yaml"

struct yaml_case
{
    const char *name;
    /* Returns NULL on pass, or a static detail string on failure. */
    const char *(*fn)(void);
};

/* ----- heap accounting (malloc wrapper, see --wrap below) --------------- */

/* BradypOS malloc (lib/newlib-bradypos/memory.c) rounds every request up
 * to whole 512-byte pages and prepends an 8-byte block header, so the
 * SRAM cost of a request is pages(request) * 512, not the requested
 * size.  Both numbers are tracked. */
#define MALLOC_PAGE_SIZE 512
#define MALLOC_HEADER_SIZE 8

static size_t pages_for(size_t size)
{
    return (size + MALLOC_HEADER_SIZE + MALLOC_PAGE_SIZE - 1) /
           MALLOC_PAGE_SIZE;
}

struct alloc_rec
{
    void *ptr;
    size_t size;
};

#define ALLOC_TABLE_SIZE 256
static struct alloc_rec alloc_table[ALLOC_TABLE_SIZE];
static size_t heap_cur_bytes, heap_peak_bytes;
static size_t heap_cur_pages, heap_peak_pages;
static unsigned heap_total_allocs, heap_table_overflow;

static struct alloc_rec *alloc_find(const void *ptr)
{
    for (unsigned i = 0; i < ALLOC_TABLE_SIZE; ++i)
        if (alloc_table[i].ptr == ptr)
            return &alloc_table[i];
    return NULL;
}

static struct alloc_rec *alloc_free_slot(void)
{
    for (unsigned i = 0; i < ALLOC_TABLE_SIZE; ++i)
        if (alloc_table[i].ptr == NULL)
            return &alloc_table[i];
    return NULL;
}

static void heap_account_alloc(void *ptr, size_t size)
{
    struct alloc_rec *const rec = alloc_free_slot();
    if (rec == NULL)
    {
        ++heap_table_overflow;
        return;
    }
    rec->ptr = ptr;
    rec->size = size;
    heap_cur_bytes += size;
    heap_cur_pages += pages_for(size);
    ++heap_total_allocs;
    if (heap_cur_bytes > heap_peak_bytes)
        heap_peak_bytes = heap_cur_bytes;
    if (heap_cur_pages > heap_peak_pages)
        heap_peak_pages = heap_cur_pages;
}

static void heap_account_free(void *ptr)
{
    struct alloc_rec *const rec = alloc_find(ptr);
    if (rec == NULL)
        return; /* not one of ours (unwrapped allocation family) */
    heap_cur_bytes -= rec->size;
    heap_cur_pages -= pages_for(rec->size);
    rec->ptr = NULL;
    rec->size = 0;
}

static void heap_reset(void)
{
    memset(alloc_table, 0, sizeof(alloc_table));
    heap_cur_bytes = heap_peak_bytes = 0;
    heap_cur_pages = heap_peak_pages = 0;
    heap_total_allocs = heap_table_overflow = 0;
}

void *__real_malloc(size_t size);
void __real_free(void *ptr);
void *__real_realloc(void *ptr, size_t size);

void *__wrap_malloc(size_t size)
{
    void *const ptr = __real_malloc(size);
    if (ptr != NULL)
        heap_account_alloc(ptr, size);
    return ptr;
}

void __wrap_free(void *ptr)
{
    if (ptr != NULL)
        heap_account_free(ptr);
    __real_free(ptr);
}

void *__wrap_realloc(void *ptr, size_t size)
{
    if (ptr == NULL)
    {
        void *const fresh = __real_realloc(NULL, size);
        if (fresh != NULL)
            heap_account_alloc(fresh, size);
        return fresh;
    }
    struct alloc_rec *const rec = alloc_find(ptr);
    const size_t old_size = (rec != NULL) ? rec->size : 0;
    void *const fresh = __real_realloc(ptr, size);
    if (fresh == NULL)
        return NULL;
    if (rec != NULL)
    {
        /* Same allocation, new size (the block may have moved). */
        heap_cur_bytes -= old_size;
        heap_cur_pages -= pages_for(old_size);
        rec->ptr = NULL;
        rec->size = 0;
    }
    heap_account_alloc(fresh, size);
    return fresh;
}

char *__real_strdup(const char *s);

char *__wrap_strdup(const char *s)
{
    /* yaml_strdup (src/api.c) calls strdup() directly, bypassing
     * yaml_malloc -- wrap it too so its allocations (e.g. %TAG
     * directive strings) are accounted. */
    char *const copy = __real_strdup(s);
    if (copy != NULL)
        heap_account_alloc(copy, strlen(s) + 1);
    return copy;
}

/* ----- stack high-water mark --------------------------------------------- */

/* Top of the program stack; the stack area is BRADYPOS_PROGRAM_STACK_SIZE
 * bytes directly below it (lib/newlib-bradypos/data.S). User threads run
 * on PSP, so IRQ handler bodies do not touch this area (only the 32-byte
 * exception frame of an interrupt that fires mid-measurement does, which
 * sets a ~32-byte noise floor). */
extern unsigned int __sp;

#define STACK_PAINT 0xA5A5A5A5u

static unsigned int *stack_bottom(void)
{
    return &__sp - (BRADYPOS_PROGRAM_STACK_SIZE / sizeof(unsigned int));
}

static unsigned int *current_sp(void)
{
    unsigned int sp;
    asm volatile("mov %0, sp" : "=r"(sp));
    return (unsigned int *)sp;
}

/* Paints everything below the current SP (unused stack, safe to
 * overwrite), runs fn(ctx), then returns the stack high-water mark in
 * bytes: the distance from the initial SP down to the deepest word
 * touched (the stack grows down, so the deepest touch is the LOWEST
 * non-paint address; the scan walks up from the stack bottom to find
 * it). Paint and scan happen in the same frame so the measurement is
 * consistent; no printf may happen inside fn. */
static size_t stack_run_measured(int (*fn)(void *), void *ctx, int *rc)
{
    unsigned int *const sp = current_sp();
    unsigned int *const bottom = stack_bottom();
    for (unsigned int *p = bottom; p < sp; ++p)
        *p = STACK_PAINT;
    *rc = fn(ctx);
    unsigned int *p = bottom;
    while (p < sp && *p == STACK_PAINT)
        ++p;
    return (size_t)((char *)sp - (char *)p);
}

/* ----- event-API path tracker -------------------------------------------- */

/* Tracks the path of the current scalar event ("services[0].name") while
 * walking the event stream, so extracted values can be matched against a
 * wanted table. Handles nested block/flow maps, sequences of maps and
 * sequences of scalars. Depth is bounded (the boot config nests ~4
 * levels); deeper documents are parsed without tracking (see
 * case_deep_nesting). */

enum level_kind
{
    LEVEL_MAP,
    LEVEL_SEQ,
};

#define TRACKER_MAX_DEPTH 8
#define TRACKER_PATH_SIZE 160

struct path_tracker
{
    char path[TRACKER_PATH_SIZE];
    size_t path_len;
    size_t len_at_entry[TRACKER_MAX_DEPTH + 1];
    size_t key_start[TRACKER_MAX_DEPTH + 1];
    unsigned idx[TRACKER_MAX_DEPTH + 1];
    int kind[TRACKER_MAX_DEPTH + 1];
    int expect_key[TRACKER_MAX_DEPTH + 1];
    int depth;
    int overflow;
};

struct wanted
{
    const char *path;
    const char *value;
    int found;
    int mismatch;
};

struct parse_result
{
    unsigned events;
    unsigned scalars;
    int error; /* yaml_error_type_t on failure, YAML_NO_ERROR on success */
    const char *problem;
    size_t problem_offset;
};

static void tracker_init(struct path_tracker *t)
{
    memset(t, 0, sizeof(*t));
    t->kind[0] = LEVEL_MAP;
    t->expect_key[0] = 1;
}

static void tracker_append(struct path_tracker *t, const char *s, size_t n)
{
    if (t->path_len + n >= TRACKER_PATH_SIZE)
    {
        t->overflow = 1;
        return;
    }
    memcpy(t->path + t->path_len, s, n);
    t->path_len += n;
    t->path[t->path_len] = '\0';
}

static void tracker_push(struct path_tracker *t, int kind)
{
    if (t->depth >= TRACKER_MAX_DEPTH)
    {
        t->overflow = 1;
        return;
    }
    const int d = ++t->depth;
    t->len_at_entry[d] = t->path_len;
    t->kind[d] = kind;
    t->expect_key[d] = (kind == LEVEL_MAP);
    t->idx[d] = 0;
    t->key_start[d] = t->path_len;
    if (d > 1 && t->kind[d - 1] == LEVEL_SEQ)
    {
        /* Container item of a sequence: index suffix belongs to this
         * subtree and is removed when it pops (len_at_entry was taken
         * before the suffix was appended). */
        char suffix[16];
        const int n = snprintf(suffix, sizeof(suffix), "[%u]", t->idx[d - 1]);
        tracker_append(t, suffix, (size_t)n);
        t->key_start[d] = t->path_len;
    }
}

static void tracker_pop(struct path_tracker *t)
{
    const int d = t->depth;
    if (d <= 0)
        return;
    --t->depth;
    t->path_len = t->len_at_entry[d];
    t->path[t->path_len] = '\0';
    if (t->depth >= 1)
    {
        if (t->kind[t->depth] == LEVEL_MAP)
        {
            /* The subtree was the value of a key: the key phrase is
             * finished, remove it from the path. */
            t->expect_key[t->depth] = 1;
            t->path_len = t->key_start[t->depth];
            t->path[t->path_len] = '\0';
        }
        else
        {
            ++t->idx[t->depth];
        }
    }
}

static void tracker_scalar(struct path_tracker *t, const char *value,
                           size_t value_len, struct wanted *wanted,
                           unsigned wanted_count)
{
    const int d = t->depth;
    if (d == 0)
        return; /* root-level scalar: no path */
    if (t->kind[d] == LEVEL_MAP)
    {
        if (t->expect_key[d])
        {
            t->key_start[d] = t->path_len;
            if (t->path_len > 0)
                tracker_append(t, ".", 1);
            tracker_append(t, value, value_len);
            t->expect_key[d] = 0;
        }
        else
        {
            /* Value scalar: the path is complete. */
            for (unsigned i = 0; i < wanted_count; ++i)
            {
                if (strcmp(t->path, wanted[i].path) != 0)
                    continue;
                wanted[i].found = 1;
                if (strlen(wanted[i].value) != value_len ||
                    memcmp(wanted[i].value, value, value_len) != 0)
                    wanted[i].mismatch = 1;
            }
            t->path_len = t->key_start[d];
            t->path[t->path_len] = '\0';
            t->expect_key[d] = 1;
        }
    }
    else
    {
        /* Scalar item of a sequence. */
        const size_t save = t->path_len;
        char suffix[16];
        const int n = snprintf(suffix, sizeof(suffix), "[%u]", t->idx[d]);
        tracker_append(t, suffix, (size_t)n);
        for (unsigned i = 0; i < wanted_count; ++i)
        {
            if (strcmp(t->path, wanted[i].path) != 0)
                continue;
            wanted[i].found = 1;
            if (strlen(wanted[i].value) != value_len ||
                memcmp(wanted[i].value, value, value_len) != 0)
                wanted[i].mismatch = 1;
        }
        t->path_len = save;
        t->path[t->path_len] = '\0';
        ++t->idx[d];
    }
}

/* Parses `doc` with the event API only. If `tracker` is non-NULL, scalar
 * values are matched against `wanted` by path. Returns 0 when the stream
 * parsed to STREAM_END, -1 on a libyaml error (details in `res`). */
static int parse_events(const char *doc, size_t doc_len,
                        struct path_tracker *tracker, struct wanted *wanted,
                        unsigned wanted_count, struct parse_result *res)
{
    /* The parser struct lives in bss, not on the 4096-byte program
     * stack: sizeof(yaml_parser_t) is 248 bytes on this target (measured
     * with arm-none-eabi-nm on a sizeof() probe object). */
    static yaml_parser_t parser;
    yaml_event_t event;

    memset(res, 0, sizeof(*res));
    res->error = YAML_NO_ERROR;

    if (!yaml_parser_initialize(&parser))
    {
        res->error = YAML_MEMORY_ERROR;
        res->problem = "yaml_parser_initialize failed";
        return -1;
    }
    yaml_parser_set_input_string(&parser, (const unsigned char *)doc, doc_len);

    int done = 0;
    while (!done)
    {
        if (!yaml_parser_parse(&parser, &event))
        {
            res->error = (int)parser.error;
            res->problem = parser.problem;
            res->problem_offset = parser.problem_offset;
            yaml_parser_delete(&parser);
            return -1;
        }
        ++res->events;
        done = event.type == YAML_STREAM_END_EVENT;
        if (event.type == YAML_SCALAR_EVENT)
            ++res->scalars;
        if (tracker != NULL)
        {
            switch (event.type)
            {
            case YAML_MAPPING_START_EVENT:
                tracker_push(tracker, LEVEL_MAP);
                break;
            case YAML_MAPPING_END_EVENT:
                tracker_pop(tracker);
                break;
            case YAML_SEQUENCE_START_EVENT:
                tracker_push(tracker, LEVEL_SEQ);
                break;
            case YAML_SEQUENCE_END_EVENT:
                tracker_pop(tracker);
                break;
            case YAML_SCALAR_EVENT:
                tracker_scalar(tracker, (const char *)event.data.scalar.value,
                               event.data.scalar.length, wanted, wanted_count);
                break;
            default:
                break;
            }
        }
        yaml_event_delete(&event);
    }
    yaml_parser_delete(&parser);
    return 0;
}

/* ----- helpers ----------------------------------------------------------- */

/* parse_events() adapter for stack_run_measured(). */
struct stack_measure_ctx
{
    const char *doc;
    size_t len;
    struct parse_result *res;
};

static int stack_measure_parse(void *ctxp)
{
    const struct stack_measure_ctx *const ctx = ctxp;
    return parse_events(ctx->doc, ctx->len, NULL, NULL, 0, ctx->res);
}

/* initialize+delete only, no parsing: isolates the allocator chain
 * (yaml_parser_initialize mallocs the buffers/stacks through BradypOS
 * malloc -> root's page allocator IPC). */
static int stack_measure_init_delete(void *ctxp)
{
    static yaml_parser_t parser;
    (void)ctxp;
    if (!yaml_parser_initialize(&parser))
        return -1;
    yaml_parser_delete(&parser);
    return 0;
}

/* Pure compute calibration: no libyaml, no allocation. */
static int stack_measure_compute(void *ctxp)
{
    const struct stack_measure_ctx *const ctx = ctxp;
    volatile unsigned sum = 0;
    for (unsigned r = 0; r < 50; ++r)
        for (size_t i = 0; i < ctx->len; ++i)
            sum += (unsigned char)ctx->doc[i];
    return (int)sum;
}

static char file_buf[2048];

/* Reads the whole file into file_buf. Returns the byte count or -1. */
static int read_whole(const char *path)
{
    const int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    int total = 0;
    for (;;)
    {
        const int n =
            (int)read(fd, file_buf + total, sizeof(file_buf) - (size_t)total);
        if (n < 0)
        {
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        total += n;
        if (total == (int)sizeof(file_buf))
            break;
    }
    close(fd);
    return total;
}

/* ----- cases -------------------------------------------------------------- */

static struct wanted wanted_boot[] = {
    {"version", "1", 0, 0},
    {"system.clock_hz", "125000000", 0, 0},
    {"system.debug", "false", 0, 0},
    {"system.motd", "Welcome to BradypOS", 0, 0},
    {"services[0].name", "pl011", 0, 0},
    {"services[0].path", "/bin/pl011", 0, 0},
    {"services[0].priority", "31", 0, 0},
    {"services[1].name", "bsh", 0, 0},
    {"services[1].priority", "32", 0, 0},
    {"init[0].spawn", "/bin/pl011", 0, 0},
    {"init[1].spawn", "/bin/bsh", 0, 0},
    {"parameters.heap_pages", "64", 0, 0},
    {"parameters.term_buffer", "256", 0, 0},
    {"parameters.tags[0]", "beta", 0, 0},
    {"parameters.tags[1]", "rp2040", 0, 0},
    {"parameters.tags[2]", "l4", 0, 0},
};

static const char *case_boot_config(void)
{
    const int len = read_whole("/etc/boot.yaml");
    if (len <= 0)
        return "cannot read /etc/boot.yaml";
    printf("  boot.yaml: %d bytes\n", len);

    struct path_tracker tracker;
    struct parse_result res;
    tracker_init(&tracker);
    for (unsigned i = 0; i < sizeof(wanted_boot) / sizeof(wanted_boot[0]); ++i)
        wanted_boot[i].found = wanted_boot[i].mismatch = 0;

    if (parse_events(file_buf, (size_t)len, &tracker, wanted_boot,
                     sizeof(wanted_boot) / sizeof(wanted_boot[0]), &res) != 0)
        return "parse failed";
    if (tracker.overflow)
        return "path tracker overflow";

    unsigned missing = 0, mismatch = 0;
    for (unsigned i = 0; i < sizeof(wanted_boot) / sizeof(wanted_boot[0]); ++i)
    {
        if (!wanted_boot[i].found)
        {
            ++missing;
            printf("  MISSING %s\n", wanted_boot[i].path);
        }
        else if (wanted_boot[i].mismatch)
        {
            ++mismatch;
            printf("  MISMATCH %s\n", wanted_boot[i].path);
        }
        else
        {
            printf("  %s = %s\n", wanted_boot[i].path, wanted_boot[i].value);
        }
    }
    printf("  events=%u scalars=%u\n", res.events, res.scalars);
    if (missing > 0)
        return "extracted keys missing";
    if (mismatch > 0)
        return "extracted values mismatch";
    return NULL;
}

static const char *case_long_scalar(void)
{
    /* A scalar value longer than the shrunk input raw buffer
     * (LIBYAML_INPUT_RAW_BUFFER_SIZE, 504 bytes by default): the reader
     * must stream it across several buffer refills. */
    static char doc[700];
    const char prefix[] = "key: ";
    memcpy(doc, prefix, sizeof(prefix) - 1);
    memset(doc + sizeof(prefix) - 1, 'x', 600);
    doc[sizeof(prefix) - 1 + 600] = '\n';
    const size_t doc_len = sizeof(prefix) - 1 + 600 + 1;

    struct parse_result res;
    if (parse_events(doc, doc_len, NULL, NULL, 0, &res) != 0)
        return "long-scalar parse failed";
    if (res.scalars != 2)
        return "long-scalar: unexpected scalar count";
    return NULL;
}

static const char *case_deep_nesting(void)
{
    /* 32 levels of BLOCK-style nesting (the style real configuration
     * files use):
     *
     *   a:
     *    a:
     *     a: ... 1
     *
     * The event API walks this with heap-based state/marks stacks (no C
     * recursion; measured stack high-water stays flat vs nesting
     * depth). The DOM loader is also iterative in 0.2.5 (explicit
     * loader_ctx heap stack), but keeps every node in heap.
     *
     * NB: block style, not flow style ("{a: {a: ...}}"): in flow
     * context libyaml's scanner queues the ENTIRE flow collection in
     * the token queue before the parser consumes it (measured on the
     * host with unmodified upstream sources: a 500-scalar flow
     * sequence queues 684 tokens = 27 KB at sizeof(yaml_token_t)=40 on
     * ARM; block-style documents stream with a queue depth of ~4).
     * Deep flow nesting therefore costs O(document size) heap, which
     * the RP2040 cannot afford -- see case_flow_queue and
     * lib/libyaml/README.md. */
    enum
    {
        DEPTH = 32,
    };
    static char doc[DEPTH * DEPTH + DEPTH * 4 + 8];
    static struct parse_result res;
    char *p = doc;
    for (int i = 0; i < DEPTH; ++i)
    {
        for (int j = 0; j <= i; ++j)
            *p++ = ' ';
        *p++ = 'a';
        *p++ = ':';
        *p++ = '\n';
    }
    for (int j = 0; j <= DEPTH; ++j)
        *p++ = ' ';
    *p++ = '1';
    *p++ = '\n';

    struct stack_measure_ctx ctx = {doc, (size_t)(p - doc), &res};
    int rc;
    heap_reset();
    const size_t stack_used =
        stack_run_measured(stack_measure_parse, &ctx, &rc);
    printf("  deep_nesting: depth=%d events=%u stack_high_water=%u bytes "
           "heap_peak=%u bytes/%u pages\n",
           DEPTH, res.events, (unsigned)stack_used, (unsigned)heap_peak_bytes,
           (unsigned)heap_peak_pages);
    if (rc != 0)
    {
        printf("  deep_nesting: error=%d problem=\"%s\" offset=%u\n", res.error,
               res.problem != NULL ? res.problem : "(null)",
               (unsigned)res.problem_offset);
        return "deep-nesting parse failed";
    }
    if (stack_used >= BRADYPOS_PROGRAM_STACK_SIZE)
        return "deep-nesting stack overflow";
    return NULL;
}

static const char *case_flow_queue(void)
{
    /* Demonstrates the flow-context token-queue penalty on device: a
     * flat flow sequence of 24 scalars (76 bytes) makes the scanner
     * queue the whole collection (measured on host with unmodified
     * upstream sources: queue depth grows to ~the token count of the
     * whole flow document; a 500-scalar flow sequence queued 684
     * tokens), so the heap peak is much higher than for an equivalent
     * block-style document. Block style (case_boot_config, 852 bytes)
     * peaks at ~3.6 KB / 21 pages; this 76-byte flow document peaks at
     * a comparable number of pages. (At 100 items / 304 bytes the same
     * document exhausts the device heap: 72 pages requested, clean
     * YAML_MEMORY_ERROR -- measured, see lib/libyaml/README.md.) */
    enum
    {
        ITEMS = 24,
    };
    static char doc[ITEMS * 3 + 8];
    static struct parse_result res;
    char *p = doc;
    *p++ = '[';
    for (int i = 0; i < ITEMS; ++i)
    {
        *p++ = 'a';
        *p++ = ',';
        *p++ = ' ';
    }
    *p++ = 'a';
    *p++ = ']';
    *p++ = '\n';

    heap_reset();
    if (parse_events(doc, (size_t)(p - doc), NULL, NULL, 0, &res) != 0)
    {
        printf("  flow_queue: error=%d problem=\"%s\" heap_peak=%u bytes/%u "
               "pages\n",
               res.error, res.problem != NULL ? res.problem : "(null)",
               (unsigned)heap_peak_bytes, (unsigned)heap_peak_pages);
        return "flow-queue parse failed";
    }
    printf("  flow_queue: %d items (%u bytes) events=%u heap_peak=%u "
           "bytes/%u pages (%u bytes)\n",
           ITEMS, (unsigned)(p - doc), res.events, (unsigned)heap_peak_bytes,
           (unsigned)heap_peak_pages,
           (unsigned)(heap_peak_pages * MALLOC_PAGE_SIZE));
    return NULL;
}

static const char *case_bad_input(void)
{
    /* A tab where indentation is expected: guaranteed scanner error. */
    static const char doc[] = "a: 1\nb:\n\tc: 2\n";
    struct parse_result res;
    if (parse_events(doc, sizeof(doc) - 1, NULL, NULL, 0, &res) == 0)
        return "malformed document parsed without error";
    if (res.error == YAML_NO_ERROR || res.problem == NULL)
        return "parse failed without libyaml error details";
    printf("  bad_input: error=%d problem=\"%s\" offset=%u\n", res.error,
           res.problem, (unsigned)res.problem_offset);
    return NULL;
}

static const char *case_measure(void)
{
    const int len = read_whole("/etc/boot.yaml");
    if (len <= 0)
        return "cannot read /etc/boot.yaml";

    /* Heap high-water mark for one full parse (initialize, event loop,
     * delete). The wrapper counts requested bytes and the 512-byte-page
     * rounds BradypOS malloc actually charges. */
    heap_reset();
    struct parse_result res;
    if (parse_events(file_buf, (size_t)len, NULL, NULL, 0, &res) != 0)
        return "measure: parse failed";
    printf("  heap: peak=%u bytes peak_pages=%u pages (%u bytes) allocs=%u "
           "outstanding=%u bytes table_overflow=%u\n",
           (unsigned)heap_peak_bytes, (unsigned)heap_peak_pages,
           (unsigned)(heap_peak_pages * MALLOC_PAGE_SIZE), heap_total_allocs,
           (unsigned)heap_cur_bytes, heap_table_overflow);
    if (heap_cur_bytes != 0)
        return "measure: heap leak after yaml_parser_delete";

    /* Parse time: L4_system_clock returns systick ticks. The tick period
     * comes from the SYST_CALIB register the kernel programs into the
     * reload register (kern/systick.c): 10 ms on real RP2040 hardware,
     * but the rp2040js emulator returns SYST_CALIB=0x270f, i.e. a reload
     * of 9999 -> 10000 cycles = 80 us per tick at 125 MHz. One parse is
     * shorter than a real-hardware tick, so time ITERATIONS parses and
     * divide; the tick COUNT is the portable number, the cycle cost is
     * ticks * 10000 (emulator reload). */
    enum
    {
        ITERATIONS = 20,
    };
    /* Allocator cost alone: initialize + delete without parsing (every
     * buffer/stack allocation goes through BradypOS malloc -> root's
     * page allocator IPC). */
    const L4_clock_t t_init0 = L4_system_clock();
    for (unsigned i = 0; i < ITERATIONS; ++i)
    {
        static yaml_parser_t parser;
        if (!yaml_parser_initialize(&parser))
            return "measure: initialize failed";
        yaml_parser_delete(&parser);
    }
    const L4_clock_t t_init1 = L4_system_clock();
    const unsigned long init_ticks = (unsigned long)(t_init1.raw - t_init0.raw);
    printf("  time: %u x initialize+delete took %lu ticks\n", ITERATIONS,
           init_ticks);

    const L4_clock_t t0 = L4_system_clock();
    for (unsigned i = 0; i < ITERATIONS; ++i)
    {
        if (parse_events(file_buf, (size_t)len, NULL, NULL, 0, &res) != 0)
            return "measure: timed parse failed";
    }
    const L4_clock_t t1 = L4_system_clock();
    const unsigned long ticks = (unsigned long)(t1.raw - t0.raw);
    printf("  time: %u parses of %d bytes took %lu ticks = %lu ticks/parse"
           " (%lu cycles/parse at the emulator's 10000-cycle tick)\n",
           ITERATIONS, len, ticks, ticks / ITERATIONS,
           ticks * 10000ul / ITERATIONS);

    /* Compute calibration: pure computation, no IPC, no allocation, so
     * the CPU never blocks and no virtual-time fast-forward can
     * inflate the tick count -- ticks then track executed cycles 1:1
     * (1 tick = 10000 cycles at the emulator's SYST_CALIB=0x270f
     * reload). This calibrates the tick-to-cycle conversion and shows
     * how much of the parse ticks is real compute. */
    const L4_clock_t c0 = L4_system_clock();
    volatile unsigned sum = 0;
    for (unsigned i = 0; i < 100000; ++i)
        sum = sum * 1664525u + 1013904223u;
    const L4_clock_t c1 = L4_system_clock();
    printf("  time: compute calibration: 100000 LCG iterations took %lu "
           "ticks (sum=%u)\n",
           (unsigned long)(c1.raw - c0.raw), sum);

    /* Stack high-water marks: pure compute calibration, allocator chain
     * only (initialize+delete), and a full boot-config parse. This
     * bisects where the stack goes. */
    static struct parse_result stack_res;
    struct stack_measure_ctx stack_ctx = {file_buf, (size_t)len, &stack_res};
    int stack_rc;
    size_t stack_used =
        stack_run_measured(stack_measure_compute, &stack_ctx, &stack_rc);
    printf("  stack: compute_only high_water=%u bytes\n", (unsigned)stack_used);
    stack_used =
        stack_run_measured(stack_measure_init_delete, &stack_ctx, &stack_rc);
    printf("  stack: init_delete_only high_water=%u bytes (rc=%d)\n",
           (unsigned)stack_used, stack_rc);
    if (stack_rc != 0)
        return "measure: init/delete failed";
    stack_used = stack_run_measured(stack_measure_parse, &stack_ctx, &stack_rc);
    printf("  stack: full_parse high_water=%u bytes of %u\n",
           (unsigned)stack_used, (unsigned)BRADYPOS_PROGRAM_STACK_SIZE);
    if (stack_rc != 0)
        return "measure: stack parse failed";
    if (stack_used >= BRADYPOS_PROGRAM_STACK_SIZE)
        return "measure: stack overflow";
    return NULL;
}

/* ----- suite runner ------------------------------------------------------ */

static const struct yaml_case cases[] = {
    {"boot_config", case_boot_config},   {"long_scalar", case_long_scalar},
    {"deep_nesting", case_deep_nesting}, {"flow_queue", case_flow_queue},
    {"bad_input", case_bad_input},       {"measure", case_measure},
};

int main(void)
{
    /* Line-buffered stdout on a static buffer: reporting never mallocs
     * (newlib would otherwise allocate the stdio buffer), keeping the
     * heap accounting below purely libyaml's. */
    static char out_buf[512];
    setvbuf(stdout, out_buf, _IOLBF, sizeof(out_buf));

    const unsigned count = sizeof(cases) / sizeof(cases[0]);
    printf("ITEST-CASES " SUITE);
    for (unsigned i = 0; i < count; ++i)
        printf(" %s", cases[i].name);
    printf("\n");

    unsigned passed = 0, failed = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        const char *const detail = cases[i].fn();
        if (detail == NULL)
        {
            printf("TEST " SUITE ".%s PASS\n", cases[i].name);
            ++passed;
        }
        else
        {
            printf("TEST " SUITE ".%s FAIL %s\n", cases[i].name, detail);
            ++failed;
        }
    }
    printf("ITEST-DONE " SUITE " %u %u\n", passed, failed);

    /* The exit code must reflect test failures: the sequential driver
     * relies on it to detect red suites (see tests/itest_libc.c). */
    return failed > 0 ? 1 : 0;
}
