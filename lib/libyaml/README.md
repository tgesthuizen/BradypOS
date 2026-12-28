# lib/libyaml -- vendored libyaml for BradypOS

YAML parsing for BradypOS standard C (newlib) programs, plus the
measured data behind the YAML viability assessment (is YAML too heavy
for the RP2040's 264 KB SRAM / 2 MB flash?). All numbers below were
measured on this tree; how they were measured is stated next to each.

## Vendoring

- Upstream: https://github.com/yaml/libyaml, **release tag 0.2.5**,
  commit `2c891fc7a770e8ba2fec34fc6b545c672beb37e6` ("Changes for
  v0.2.5 release", 2020-06-01). Fetched with
  `git clone --depth 1 --branch 0.2.5`.
- License: **MIT** (Copyright (c) 2017-2020 Ingy döt Net, (c) 2006-2016
  Kirill Simonov). The upstream `License` file is kept verbatim as
  `LICENSE`.
- Vendored files only: `src/*.c` (api, reader, scanner, parser, loader,
  emitter, writer, dumper), `src/yaml_private.h`, `include/yaml.h`,
  `LICENSE`. No upstream build system (configure.ac / Makefile.am /
  CMakeLists.txt), no tests, no history.
- **Local modification** (the only one): `src/yaml_private.h` wraps the
  `INPUT_RAW_BUFFER_SIZE` / `INPUT_BUFFER_SIZE` / `OUTPUT_BUFFER_SIZE` /
  `OUTPUT_RAW_BUFFER_SIZE` defines in `#ifndef` guards so the build can
  shrink them with compile definitions. Upstream hardcodes
  16384 + 49152 bytes of input buffers, which `yaml_parser_initialize()`
  mallocs up front -- 64 KiB, a quarter of the RP2040's total SRAM.

## Build (pure CMake, no autoconf anywhere)

`CMakeLists.txt` compiles the vendored sources directly, mirroring how
`lib/newlib` builds vendored newlib. Two static libraries, both always
compiled (image content is selected by the YAML dist specs):

- `libyaml_parser` -- event-based parser only (api.c, reader.c,
  scanner.c, parser.c). This is what BradypOS programs link.
- `libyaml_full` -- everything upstream builds (adds loader.c,
  emitter.c, writer.c, dumper.c): the DOM API, the emitter, the dumper.

Both are compiled `-Os -ffunction-sections -fdata-sections`; the
standard userspace link recipe already links with `--gc-sections`, so
unused entry points are stripped (verified: `yaml_get_version_string`
etc. do not land in a parser-only binary). A `config.h` providing the
`YAML_VERSION_*` macros (which upstream's build system would generate)
is written by CMake into the build tree -- no autoconf involved.

Configuration knobs (CMake cache variables):

- `LIBYAML_INPUT_RAW_BUFFER_SIZE` (default **504**) and
  `LIBYAML_INPUT_BUFFER_SIZE` (default **1520**). Hard invariant (see
  `src/reader.c`): the decode loop writes into the input buffer without
  a room check, so the input buffer must hold the decode of a
  completely full raw buffer plus the trailing NUL; upstream's 3x ratio
  (worst-case UTF-16 expansion) is kept (1520 >= 3*504 + 1). The
  scanner's largest single lookahead request is 8 characters
  (`CACHE(parser, code_length)` for `\UXXXXXXXX` escapes). Documents
  larger than the buffers stream: the reader compacts and refills
  (verified on device with a 600-byte scalar through the 504-byte raw
  buffer, `itest_yaml.long_scalar`). The odd default sizes are
  deliberate: BradypOS malloc rounds every allocation up to whole
  512-byte pages plus an 8-byte header, so 504+8 = 512 fits one page
  and 1520+8 = 1528 fits three -- **4 pages = 2048 bytes** total,
  where round 512/1536 would cost 6 pages and upstream's defaults cost
  33+97 = **130 pages = 66,560 bytes** per parser instance.
- `LIBYAML_OUTPUT_BUFFER_SIZE` / `LIBYAML_OUTPUT_RAW_BUFFER_SIZE`
  (upstream defaults; only affect `libyaml_full`'s emitter -- nothing
  on BradypOS emits YAML today).
- `LIBYAML_NDEBUG` (default OFF): compile out `assert()`. Measured
  cost of asserts in a parsing program: **~10.3 KB of text**, because
  newlib's `__assert_func` pulls in the whole stdio printf engine
  (`_vfiprintf_r` & friends, ~5 KB) plus the signal/abort paths.

## Memory hooks (how allocation can be intercepted)

libyaml 0.2.5 has **no per-parser allocator function pointers** (no
setter, no struct fields). All allocation goes through four global
functions defined in `src/api.c`:

- `yaml_malloc` / `yaml_realloc` / `yaml_free` -- thin wrappers over
  `malloc` / `realloc` / `free`,
- `yaml_strdup` -- calls **`strdup()` directly**, bypassing
  `yaml_malloc` (matters for interposition: wrap `strdup` too).

BradypOS malloc (`lib/newlib-bradypos/memory.c`, buddy sub-allocator
over root's page protocol) **suffices functionally** -- verified on
device: `itest_yaml` parses with the stock allocator and
`yaml_parser_delete()` leaves 0 bytes outstanding (no leak). The
problem is not correctness but cost: every allocation rounds up to a
512-byte page + 8-byte header, and regions are returned to root when
they become empty, so libyaml's many small allocations amplify badly
(see below). Interposition options, both used in this tree:

- link-time `--wrap=malloc/free/realloc/strdup` (used by
  `tests/itest_yaml.c` for the heap high-water accounting; only
  cross-object references are wrapped, i.e. exactly libyaml's
  allocations -- newlib-internal `_malloc_r` calls are not),
- compile-time `-Dyaml_malloc=my_malloc` etc. renames calls and
  definitions consistently, allowing a custom allocator (e.g. a
  byte-granular pool) without touching the vendored sources.

## Measured flash cost

Toolchain arm-none-eabi-gcc 16.2.0, `-Os`, cortex-m0plus, standard
program link recipe (`rom_app.ld`, `-pie`, `--gc-sections`), Debug
build. "Linked delta" = whole-ELF `arm-none-eabi-size` difference
against an empty standard program (text 12,405 / data 548 / bss 6,200
-- bss includes the 4096-byte program stack + 512-byte UTCB).

| variant | archive text (all members) | libyaml text in linked ELF | linked delta vs empty (text/data/bss) |
|---|---|---|---|
| parser-only (event API user) | 39,656 B | 29,002 B (49 functions) | +47,013 / +624 / +536 |
| parser-only, `-DNDEBUG` | -- | 28,614 B | +36,740 / +384 / +532 |
| full (DOM + emitter + dumper user) | 59,662 B | 48,184 B (86 functions) | +72,620 / +1,056 / +856 |

The linked delta is larger than libyaml's own text because parsing
pulls in newlib code an empty program does not need: the malloc family
chain (`malloc` 408 B, `bradypos_mmap` 392 B, `bradypos_munmap` 252 B,
`linked_list_alloc/free_pages`, `realloc`, `free` -- ~2 KB), string
functions (`memmove`, `memcmp`, `strcmp`, `memchr`, `strncpy` -- ~1 KB),
64-bit division (`__udivmoddi4`/`__udivsi3`), and -- with asserts
enabled -- the printf engine via `__assert_func` (~5 KB, avoided with
`LIBYAML_NDEBUG=ON`).

Context: the default flash image (`dist/default.yaml`) is 99,328 bytes
total (bootloader + kernel + root + romfs) on a 2 MB flash, so even the
full library's +72 KB is affordable in flash. **Flash is not the
constraint; RAM is.**

## Measured RAM cost

Struct sizes on ARM (Cortex-M0+, 4-byte pointers; measured with a
`sizeof()` probe object + `arm-none-eabi-nm -S`):

| struct | size |
|---|---|
| `yaml_parser_t` | **248 B** |
| `yaml_emitter_t` | 264 B |
| `yaml_event_t` | 56 B |
| `yaml_document_t` | 56 B |
| `yaml_node_t` | 48 B |
| `yaml_token_t` | **40 B** |
| `yaml_simple_key_t` | 24 B |
| `yaml_mark_t` | 12 B |

Fixed cost of `yaml_parser_initialize()` with the default shrunk
buffers (504/1520): raw buffer 1 page + input buffer 3 pages + tokens
queue (16 x 40 B) 2 pages + 5 stacks (indents, simple_keys, states,
marks, tag_directives) 1 page each = **11 pages = 5,632 bytes**,
plus the 248-byte parser struct itself (bss or stack -- your choice).

Per-parse heap high-water marks, measured on device in the rp2040js
emulator by `tests/itest_yaml` (malloc wrapper accounting both
requested bytes and the 512-byte-page rounds BradypOS malloc actually
charges; Debug build):

| document | style | requested peak | pages peak (SRAM) | allocations |
|---|---|---|---|---|
| boot config, 852 B (`/etc/boot.yaml`) | block | 3,642 B | **21 pages = 10,752 B** | 158 |
| same, nesting depth 32 | block | 5,722 B | 21 pages | -- |
| flow sequence, 24 scalars, **76 B** | flow | 5,946 B | **47 pages = 24,064 B** | -- |
| flow sequence, 100 scalars, 304 B | flow | 8,752 B | **72 pages -> ENOMEM** (clean `YAML_MEMORY_ERROR`, no crash) | -- |

After `yaml_parser_delete()`: **0 bytes outstanding** (no leak).

**The flow-context penalty (measured on host with unmodified upstream
sources, queue depth inspected via `yaml_private.h`):** in flow
context libyaml's scanner queues the *entire* flow collection in the
token queue before the parser consumes it -- a 500-scalar flow
sequence (1.5 KB) queues 684 tokens; a 200-key block mapping (3.2 KB)
streams with a queue depth of 4. Each queued token costs 40 B (ARM)
*and* each queued scalar holds a separately malloc'd value string,
which BradypOS's page-granular malloc rounds to a full 512-byte page.
Net law on BradypOS: **block-style documents cost ~O(1) transient heap
per token; flow-style documents cost ~O(document size) -- roughly one
512-byte page per scalar**. Real configuration files are block style;
flow style must be avoided or size-capped.

**DOM vs event API** (host measurement with BradypOS page-rounding
simulation, same 852-byte boot config, shrunk buffers): the event API
peaks at 21 pages transient and frees everything; `yaml_parser_load`
(DOM) holds **118 pages = 60,416 B** after the load (46 nodes; peak
127 pages = 65,024 B) until `yaml_document_delete()`. Note the 0.2.5
loader is *iterative* (`yaml_parser_load_nodes` walks events with an
explicit heap `loader_ctx` stack -- it does not recurse on the C
stack), so the DOM's problem on BradypOS is heap, not stack. The event
API is the only viable API here.

**Stack** (measured on device by painting the 4096-byte program stack
and scanning for the deepest write; user threads run on PSP so IRQ
handler bodies do not pollute the measurement, only the 32-byte
exception frame of an interrupt that fires mid-window):

| workload | stack high-water |
|---|---|
| pure compute calibration | 48 B |
| `yaml_parser_initialize` + `yaml_parser_delete` | 264 B |
| full event parse of the 852-byte boot config | **764 B** |
| event parse, block nesting depth 32 | 804 B (flat vs depth) |

The event API is iterative (parser state machine + heap state stack);
stack usage does not grow with nesting depth. 764 B of the 4096-byte
default program stack leaves room, but note this is a Debug build
(newlib at -O0 inflates frames); an -Os build of the whole program
would use less.

**Parse time** (measured on device with `L4_system_clock()` around 20
full parses; the kernel's clock is systick ticks -- `kern/systick.c`
programs the reload from `SYST_CALIB`, which is 10 ms on real RP2040
hardware but **0x270f = 9999 in the rp2040js emulator, i.e. a 10,000-cycle
= 80 us tick at 125 MHz**):

- 20 parses of the 852-byte boot config: 1653 ticks = **82 ticks/parse
  = ~826,000 cycles = ~6.6 ms at 125 MHz** (Debug build; newlib at
  -O0). A compute calibration (100,000 LCG iterations = 235 ticks =
  ~23.5 cycles/iteration at -O0) confirms ticks track executed cycles
  1:1 during pure compute, so the bulk of the parse ticks is real
  compute, not idle time.
- `yaml_parser_initialize` + `yaml_parser_delete` alone: 206 ticks /
  20 = **10.3 ticks** (~13% of a full parse) -- the allocator/IPC
  share (every region map/unmap is an IPC round trip to root's page
  allocator).
- On real hardware the 10 ms tick cannot resolve a single sub-10 ms
  parse; the cycle count (~826k cycles/KB-scale config, Debug build)
  is the portable figure. An -Os build of newlib would be faster.

## Where this leaves YAML on BradypOS (summary)

Full assessment in the feat/libyaml report; the short version:

- **Viable with constraints** for one-shot, boot-time configuration
  parsing in userspace (root parsing one block-style config), with the
  event API only, shrunk buffers (defaults here), and asserts
  optional (`LIBYAML_NDEBUG` saves ~10 KB text).
- **Too heavy** for: per-program runtime config parsing (11 pages
  fixed + ~10 pages transient per parse, ~6.6 ms/KB Debug), the DOM
  API (60 KB held for an 852-byte config), flow-style documents
  (O(document) heap, ~1 page per scalar), anything in interrupt
  context (IPC-blocking allocator), and deep nesting on small stacks
  is fine stack-wise but the heap stacks still grow with depth.
- Host-side dist specs (`tools/mkdist.py`, python3) stay in YAML --
  zero on-device cost.

## Verification

`tests/itest_yaml.c` (standard C program, event API only) ships in
`tests/dist/yaml.yaml` (with `/etc/boot.yaml`) and passes all 6 cases
in the rp2040js emulator (image `rp2040js-emulator:1.4.4`, kernel
built with `BRADYPOS_KERN_SEMIHOSTING=OFF`):

```
TEST itest_yaml.boot_config PASS      (16 keys extracted from /etc/boot.yaml)
TEST itest_yaml.long_scalar PASS      (600 B scalar through 504 B raw buffer)
TEST itest_yaml.deep_nesting PASS     (block depth 32, stack 804 B)
TEST itest_yaml.flow_queue PASS       (flow penalty demonstrated)
TEST itest_yaml.bad_input PASS        (clean YAML_SCANNER_ERROR)
TEST itest_yaml.measure PASS          (heap/stack/time numbers above)
ITEST-DONE itest_yaml 6 0
```

Emulator-verified only; not yet run on real hardware.