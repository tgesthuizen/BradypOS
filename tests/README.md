# BradypOS integration tests

Userspace integration tests for the BradypOS kernel, executed in the
[rp2040js](https://github.com/wokwi/rp2040js) emulator so they can run in
CI and catch kernel regressions.

## Quick start

```sh
tests/run-integration-tests.sh
```

The script

1. configures ONE build with `-DBRADYPOS_KERN_SEMIHOSTING=OFF`
   (mandatory for the emulator); all test suites are always compiled,
   exactly like the regular `usr/` programs,
2. builds it once,
3. stamps the distribution image from that build with
   `tools/mkdist.py` and the YAML specs in `tests/dist/`
   (`itest.yaml` for the standard suites, `payload.yaml` for the
   payload distribution, `--only-suite <name>` for per-suite images) --
   no reconfiguration per mode,
4. converts it to Intel HEX (mkdist `--hex`),
5. runs it in the rp2040js emulator (via docker, image
   `rp2040js-emulator:1.4.4` by default) and
6. exits non-zero if any test fails, times out or deadlocks.

Useful environment variables: `BUILD_DIR`, `BUILD_TYPE`,
`EMULATOR_IMAGE`, `ITEST_TIMEOUT_MS`, `ITEST_EMULATOR_CMD` (run the
emulator runner directly instead of via docker, e.g. in CI images that
ship node + rp2040js), `RP2040JS_HOME` (rp2040js checkout used by the
runner). `--build-only` / `--no-build` skip the build / the emulator run.

## How it works

### Test binaries

Test binaries are ordinary BradypOS userspace programs (like `usr/bsh`):
PIE executables linked against `rom_app.ld` with `__sp`/`__utcb` symbols,
spawned by `usr/root` via `/etc/inittab`. They are always compiled,
exactly like the regular `usr/` programs; which of them end up in an
image -- in `/bin` and in `/etc/inittab` -- is selected exclusively by
the YAML distribution specs in `tests/dist/` at image-assembly time
(`tools/mkdist.py`), not by CMake.

### Reporting protocol

Tests report results by writing lines through the **term service** (the
pl011 driver, `usr/pl011`) via IPC — tests never touch UART hardware
directly; the UART driver owns that device. The emulator
forwards UART0 to stdout, where the host runner parses the protocol:

```
ITEST-CASES <suite> <case> [<case> ...]   announced at suite start; long
                                           lists wrap across several
                                           ITEST-CASES lines (accumulated
                                           by the runner)
TEST <suite>.<case> PASS
TEST <suite>.<case> FAIL <detail>
ITEST-DONE <suite> <passed> <failed>
```

Every protocol line is at most 126 content bytes, is prefixed with a
newline and emitted as a single `TERM_WRITE` message (128 bytes with
framing, fitting pl011's 128-byte acceptor), so a line can never be
interleaved with output from other threads (bsh's MOTD, other test
suites): pl011 processes one message at a time. Longer logical output
wraps into multiple complete lines; indented continuation lines match no
protocol pattern and are ignored by the runner. Test images must contain
pl011 (all specs in `tests/dist/` do).

The host runner (`tests/emulator/run-integration-tests.ts`) knows the
expected suites from a manifest emitted by `tools/mkdist.py`
(`--emit-suite-manifest`, listing the suites contained in the stamped
image); each suite announces its own cases
via `ITEST-CASES`. The runner exits as soon as all expected suites have
printed `ITEST-DONE`:

| exit | meaning |
|------|---------|
| 0 | all expected cases passed (`ALL TESTS PASSED`) |
| 1 | a case failed or the protocol was violated (`TESTS FAILED`) |
| 2 | timeout / instruction budget exhausted / deadlock (`TESTS FAILED` + state dump) |
| 3 | emulator fault (breakpoint loop) |

### Framework (`tests/framework/`)

* `itest.h` / `itest.c` - case runner, term-service reporting, child-thread
  helpers (`itest_thread_spawn/join/delete`), system clock access.
* `data.s` - main stack + `__sp`/`__utcb` symbols. Note the slack
  between `__sp` and `__utcb`: root's pager start protocol
  (`usr/root/exec.c`) writes the UTCB address at `[__sp]`, which would
  otherwise clobber the UTCB `global_id` field (see known bugs below).

Child threads share the binary's address space (BradypOS is a
single-address-space OS) but get their own stack and UTCB. The kernel
only accepts UTCB locations inside the 512-byte UTCB fpage that root
assigns to the binary, so the framework carves up to 3 UTCBs of 160
bytes out of the `__utcb` page. Child thread numbers are derived from
the binary's own thread number (`own + 0x40 * slot`), which cannot
collide with root's sequentially assigned program thread numbers as
long as fewer than 0x40 programs are spawned. `L4_my_utcb()` is
overridden (the libl4 default is weak) to resolve the calling thread's
UTCB from its stack pointer, like `usr/root` does.

### The suites

| suite | cases | mechanism tested |
|-------|-------|-------------------|
| `itest_thread` | `create_start`, `invalid_thread` | Thread-Control create/start (pager protocol)/delete, Schedule thread-state reporting and priority changes, error codes for invalid threads/spaces |
| `itest_ipc` | `ping_pong`, `nonexistent_partner` | IPC message transfer (tag + untyped words) in both directions, sender id reporting, blocking/rendezvous, error paths |
| `itest_alarm` | `clock_advances`, `clock_monotonic` | SysTick-driven system clock and the `SYS_SYSTEM_CLOCK` syscall |
| `itest_irq` | `attach_detach`, `irq_wait_semantics`, `deliver_to_handler`, `no_delivery_to_wrong_thread` | Userspace IRQ handling (attach/detach/unmask via `SYS_PROCESSOR_CONTROL`, IRQ pseudo-thread-id receives, kernel-as-sender IRQ message delivery) and the interrupt-driven idling pl011 driver; see below |
| `itest_shell` | `single_byte_input`, `sporadic_single_bytes`, `term_output_path`, `echo_roundtrip` (plus host-verified `expect_tx_01`..`expect_tx_04`) | Shell input/echo path: single-byte UART0 RX delivery through the idling pl011 driver, sporadic single bytes with delayed feeds, the TERM_WRITE -> UART TX output path (host-verified via `ITEST-EXPECT-TX`), and the TERM_READ -> TERM_WRITE round trip bsh's readline() echo relies on; see below |

### The IRQ suite (`itest_irq`) and the `ITEST-FEED` host trigger

`tests/itest_irq.c` tests userspace interrupt handling
(`include/l4/irq.h`, `kern/irq.c`): attach/detach/unmask semantics,
IRQ pseudo-thread-id receives, and kernel-as-sender IRQ message
delivery. Test binaries never touch hardware directly, so the suite
uses exactly one IRQ source: **UART0 RX, fed by the host runner**. A
protocol line `ITEST-FEED <hexbyte>` (printed through the term service
like any other line) makes `tests/emulator/run-integration-tests.ts`
call `mcu.uart[0].feedByte()` -- the RX direction of the same UART0
wiring that forwards TX to stdout, simulating an external serial
source. An optional second argument delays the feed by that many
executed instructions (`ITEST-FEED <hexbyte> <delay>`), which lets a
case fire the IRQ while the driver is blocked in its receive (softirq
delivery path) instead of mid-TX-write (latch + deliver-on-next-receive
path). The rp2040js UART model raises IRQ 20 when the pl011 driver
has unmasked RX interrupts and the kernel has enabled the line, so
`deliver_to_handler` verifies the whole chain peripheral IRQ ->
kernel ISR -> softirq -> IPC delivery -> idling pl011 -> client
`TERM_READ`, and `no_delivery_to_wrong_thread` verifies that a
receive-blocked bystander thread gets nothing. The attach/detach and
wait-semantics cases use IRQs 30/31 (no peripheral drives them) and
need no feed. The suite is deliberately only in
`tests/dist/sequential.yaml`, not `itest.yaml`: the concurrent
distribution runs bsh/shterm, which also read from the term service
and could consume fed bytes. The kernel's unregistered-IRQ ISR path
(mask + latch, no halt) is defensive and not covered here -- arranging
an IRQ firing while its registration is simultaneously absent would
require either test-binary hardware access or deleting the pl011
driver the suite reports through.

### The shell suite (`itest_shell`) and the `ITEST-EXPECT-TX` host check

`tests/itest_shell.c` is the regression net for the shell input/echo
path: the pl011 sporadic-input fix (UARTIFLS RX FIFO trigger level +
receive-timeout interrupt unmask) and the bsh readline() echo fix. It
uses the same host-fed UART0 RX model as `itest_irq` (`ITEST-FEED`,
including the delayed-feed form) plus a second host trigger,
`ITEST-EXPECT-TX <hexbyte>`: the runner watches the subsequent UART0
TX output for that byte and reports a synthetic case `expect_tx_<hex>`
for the running suite -- PASS as soon as the byte appears on the wire,
FAIL at the suite's ITEST-DONE when it never does. Only the host can
observe what the driver actually wrote to UARTDR, so TX verification
is inherently host-side; synthetic (host-reported) results are excluded
from the guest's ITEST-DONE count comparison because the guest cannot
know host-side verdicts. Suites must arm checks with non-printable
bytes that are neither `'\n'` nor `'\r'`, so a match cannot
false-trigger on protocol output (printable ASCII only) or disturb the
runner's line framing. Like `itest_irq`, the suite is deliberately only
in `tests/dist/sequential.yaml`, not `itest.yaml` (bsh/shterm would
consume the fed bytes).

Emulator limitation, verified against the rp2040js UART model
(`src/peripherals/uart.ts`): the STOCK emulator implements only the RX
interrupt (RIM, IMSC bit 4) and TXINTR -- `feedByte()` sets the RX
interrupt status unconditionally and neither UARTIFLS nor the
receive-timeout interrupt (RTIM, bit 6) is modeled. In the emulator
the suite therefore catches RIM-dropped-from-UARTIMSC, IRQ-attach,
FIFO-drain, TERM_READ/TERM_WRITE and TX-path regressions; the
UARTIFLS-trigger/RTIM half of the pl011 fix is only observable on real
PL011 hardware, where the same binary fails cleanly (bounded timeouts)
without a serial source, or against an rp2040js with
`tests/emulator/rp2040js-uart-ifls-rtim.patch` applied (see "Host-side
end-to-end shell test" below -- note that the patch changes `feedByte()`
semantics, so the feed-based suites' bounded waits may need review
before running THEM against the patched emulator). bsh itself is not in
the test image; `echo_roundtrip` verifies the exact TERM_READ ->
TERM_WRITE round trip the fixed readline() echo performs, with the
echoed byte verified on the wire by the host.

### The libc-integration suite (`itest_libc`)

`tests/itest_libc.c` is a **standard C program** (built through
`bradypos_add_standard_program()` like `usr/hello`, not through the
native `add_itest_binary`), so it exercises the real libc integration:
newlib stdio/POSIX calls -> the `lib/newlib-bradypos` syscall layer ->
the VFS/romfs server and the terminal driver. It reports through the
same line protocol, emitted via newlib `printf` (stdout line-buffered
on a static buffer, so reporting itself needs no malloc).

| case group | cases | status today |
|------------|-------|--------------|
| file I/O | `open_read_version`, `read_chunked_match`, `open_nonexistent`, `open_write_fails`, `open_bad_paths`, `open_root_dir`, `read_dir_eisdir`, `bad_fd_errors`, `lseek_behavior`, `close_semantics`, `fd_exhaustion`, `stat_path` | PASS -- POSIX open/read/write/close/lseek/stat through newlib -> VFS -> romfs all work |
| directory listing (dirent) | `dirent_list_etc`, `dirent_list_root_types`, `dirent_notdir`, `dirent_nonexistent`, `dirent_rewind_seek_tell`, `dirent_fdopendir`, `dirent_pool_exhaustion`, `dirent_readdir_r`, `dirent_bad_args` | PASS -- opendir/readdir/rewinddir/seekdir/telldir/fdopendir/closedir through newlib -> the VFS readdir op -> romfs; implemented in `lib/newlib-bradypos/syscalls.c` with a static pool of 4 DIR streams, so no malloc is needed |
| memory | `free_null_noop` | PASS (no-op, needs no allocation) |
| memory | `malloc_free`, `calloc_zeroed`, `realloc_grows`, `stdio_fopen_fgets` | PASS -- malloc maps memory with root's `ROOT_ALLOC_MEM` grant-item reply, which the kernel delivers in `copy_payload` -> `apply_map_item` (`kern/syscall/ipc.c`): the granted fpage is mapped into the receiver's address space and programmed as an MPU region on context switch (L4 X.2 §5.2/§5.3); page-granular buddy sub-allocation in `lib/newlib-bradypos/memory.c` |

Run it with:

```sh
tests/run-integration-tests.sh --libc
```

The mode stamps `tests/dist/libc.yaml` (kernel + root + pl011 +
`itest_libc`) from the shared build and runs it in the emulator.
`--libc --per-suite` works too (single-suite image via
`mkdist --only-suite`). The suite is also part of the default
sequential image; the older `--standard` image (`tests/dist/itest.yaml`)
predates the sequential driver and stays limited to three suites by the
THREAD_MAX_COUNT budget.

## MPU enforcement tests (`itest_mpu`)

`tests/itest_mpu.c` verifies the kernel's PMSAv6 MPU support
(`kern/mpu.c`, `kern/fault.c`, `kern/memory.c`) end to end from
userspace, through the L4 X.2 §7.3 pagefault protocol:

| case | what it proves |
|------|----------------|
| `owned_rw`, `owned_ro`, `owned_kip` | legitimate accesses to owned memory (RW data, read-only flash, the KIP) still work -- protection must not break them |
| `write_ro`, `write_kip` | stores to read-only memory fault; the pager receives a pagefault IPC with reason=w, the exact fault address (MR1) and the exact faulting instruction address (MR2, verified against exported asm labels) |
| `unmapped_read`, `unmapped_write` | accesses to unmapped memory fault with the right reason bits and address |
| `exec_xn` | instruction fetch from an XN (RW data) region faults with reason=x and MR1 == MR2 == the fetch target |
| `pager_resolve_map` | the pager protocol's second half: a child in a **fresh address space** faults, the suite (its pager) replies with a map item (u=0, t=2), and the child resumes and re-executes the faulting store successfully -- with its fault-time stacked r0 preserved and despite its nilled acceptor (§7.3 bypass) |
| `pager_resolve_denied` | rights bounding on the resolve path: a reply mapping a range the pager holds no rights on applies nothing (effective rights = snd AND mapper rights) and the child re-faults -- pager replies cannot escalate rights |
| `unmap_kip` | `L4_unmap` with f=1 revokes a mapping; a later access faults as unmapped (exercises revocation -> MPU reprogramming) |
| `unmap_provenance_cascade` | spec-conformant recursive unmap (L4 X.2 §4.2): a fresh-AS child's mapping derived from the suite's AS (mapper provenance) survives an unrelated-range unmap (negative), survives a partial (r-only) revoke with its w right intact (fixpoint termination), and is revoked by a full (rw) revoke -- the child faults on its next store |
| `unmap_broad_noop` | regression for the cross-AS unmap DoS (issue #60): broad nuke fpages (base=0, size_log2=31) that no single mapping of the caller covers must be no-ops -- a looping child in another AS keeps looping through both an f=0 and an f=1 attempt, and the caller's own AS and KIP stay intact |
| `no_as_escalation`, `space_control_denied`, `delete_root_denied` | attack attempts against the authorization boundaries (joining root's privileged AS, unprivileged space_control -- including the self-service boundaries: foreign pager, UTCB area outside the caller's R|W memory -- and deleting root) are rejected with `L4_error_no_privilege` |
| `survive_reuse` | after all the faults and thread deletes, freshly spawned children still run -- kernel, address space and TCB slots survive |

The `pager_resolve_*` cases build their child in a fresh AS the same
way root builds programs (`usr/root/exec.c`): `thread_control` create
unassigned, `space_control` to assign a first AS (the kernel's
self-service case for unprivileged pagers, rights-bounded), map items
through the pager-message path, then the pager start protocol. A
same-AS child could not test resolution -- a same-AS map is a spec
no-op (L4 X.2 §5.2).

**Environment requirement:** these cases need an MPU-enforcing target.
On a target without MPU enforcement the kernel degrades gracefully
(everything runs privileged), no fault ever occurs and the
enforcement-dependent cases FAIL with "no pagefault IPC (timeout; MPU
not enforced?)" / "child completed without faulting" -- by design,
cleanly, without hanging (verified against the pre-MPU baseline
kernel: the owned-access cases pass, the enforcement cases fail with
those messages). That is why the suite lives in its own spec
(`tests/dist/mpu.yaml`) and is **not** part of the default sequential
image.

MPU-enforcing targets:

- **Real RP2040 hardware** (the Cortex-M0+ implements PMSAv6 with 8
  regions).
- **rp2040js with the MPU patch**: `tests/emulator/rp2040js-mpu.patch`
  implements the PMSAv6 register block and access checking in
  rp2040js 1.4.4 (the stock emulator has no MPU; its PPB reads return
  0xffffffff for unimplemented registers). Apply it to a pristine
  checkout and run the suite against the patched tree:

```sh
# one-time: prepare a patched rp2040js (inside the emulator image or a
# local rp2040js 1.4.4 checkout)
cp -r /workdir/rp2040js-1.4.4 /tmp/rpjs-mpu       # or your local checkout
cd /tmp/rpjs-mpu && patch -p1 < tests/emulator/rp2040js-mpu.patch
# sanity: the patch's own unit tests
cd /tmp/rpjs-mpu && npx tsx test-mpu.ts           # 9 MPU tests
npx vitest run                                     # 333 existing tests

# run the MPU distribution against the patched emulator (run from the
# repository root; the repo is mounted at the same path inside the
# container because the runner script is passed by absolute path)
ITEST_EMULATOR_CMD="docker run --rm \
  --entrypoint /workdir/rp2040js-1.4.4/node_modules/.bin/tsx \
  -v /tmp/rpjs-mpu:/workdir/rp2040js-1.4.4:ro \
  -v $PWD:$PWD:ro \
  rp2040js-emulator:1.4.4" \
  tests/run-integration-tests.sh --mpu
```

The patch also ships `test-mpu.ts` (9 unit tests of the emulated MPU:
register semantics, AP/XN/SRD, region priority, privileged-only
registers) and passes the stock emulator's 333 vitest tests.

Known emulator simplifications (verified against ARM DDI0419E, matter
only for fault-path forensics, not for the suite): no memory-attribute
(TEX/C/B/S) modeling, no MPU checks on exception stacking/unstacking or
vector fetches, and multi-access instructions fault non-atomically.
Real-hardware verification therefore remains important (see
`docs/mpu-design.md`).

The MPU suite also runs in CI on every push and pull request: the
integration-tests workflow applies `tests/emulator/rp2040js-mpu.patch`
to the builder image's stock rp2040js checkout (`$RP2040JS_HOME`,
installing `patch(1)` via apt when missing) and then runs
`tests/run-integration-tests.sh --mpu --no-build` off the shared build
tree — see the "Run MPU integration tests" step in
`.github/workflows/build-integration-tests.yaml`.

## Host-side end-to-end shell test (default distribution)

`tests/emulator/run-e2e-shell-test.ts` (driven by
`tests/run-integration-tests.sh --shell-e2e`) boots the **default**
distribution (`dist/default.yaml`: kernel + root + shterm + bsh +
pl011, init entries bsh + pl011 -- no guest test suites) and tests the
shell input/echo path entirely from the host. It exists to catch, in
one emulator run:

- the **PL011 UARTIFLS/RTIM sporadic-input bug** (fixed on main by
  commit `adec5e135`: the driver now writes UARTIFLS=0x00 and unmasks
  RTIM, IMSC bit 6, in addition to RXIM, bit 4), and
- the **bsh missing-echo bug** (fixed by commit `d5e829c60`:
  `readline()` echoes received characters via `term_write()`).

It is deliberately **host-side**: with bsh running, bsh is the
term-service consumer, so a guest test binary would compete with bsh
for fed bytes (the same reason `itest_irq`/`itest_shell` are kept out
of `tests/dist/itest.yaml`).

### The emulator patch (`tests/emulator/rp2040js-uart-ifls-rtim.patch`)

The stock rp2040js 1.4.4 UART model (`src/peripherals/uart.ts`) sets
the RX interrupt unconditionally in `feedByte()` and does not model
UARTIFLS or RTIM at all, so the sporadic-input bug is invisible in the
emulator. The patch (precedent: `tests/emulator/rp2040js-mpu.patch`)
teaches the model, per the PL011 TRM (ARM DDI0183G, `docs/pl011_uart.pdf`):

- a **16-byte RX FIFO** (the stock model used 32); `feedByte()` pushes
  into it, reading UARTDR pops from it, and UARTFR.RXFE/RXFF reflect
  the fill level;
- **UARTIFLS** (offset 0x034, reset value **0x12** -- both trigger
  selects at half-full): RXIFLSEL is bits **5:3**, TXIFLSEL bits 2:0
  (TRM table 3-13). The RX interrupt (RIM, raw status bit 4) is
  level-sensitive: asserted while the fill level is **>=** the trigger
  (2/4/8/12/14 bytes for 1/8, 1/4, 1/2, 3/4, 7/8 full; reserved
  encodings clamp to 7/8). `feedByte()` no longer sets RIM
  unconditionally;
- **RTIM** (receive timeout, raw status bit 6): when the RX FIFO is
  non-empty and no new data arrives for a **32-bit period**, RTIM is
  asserted. The period is derived from the programmed baud rate
  (32 bit periods; ~278 us at 115200 baud) and can be overridden from
  the host via `uart.rtimTimeoutNanosOverride`. It is implemented with
  a simulation-clock alarm (`rp2040.clock.createAlarm`), so it also
  fires while the CPU is idle in WFI -- the runner's WFI fast-forward
  ticks the clock to the alarm, exactly like the systick. Receiving a
  byte or reading the FIFO restarts the period; reading UARTDR or
  writing the RT bit of UARTICR clears the interrupt;
- the TX path is unchanged.

The patch also ships `test-uart-ifls-rtim.ts` (11 unit tests of the
model: register semantics, trigger levels, level-sensitive RIM, RTIM
assert/clear/restart, baud-derived timeout). It was type-checked but
not executed during patch authoring -- run it to confirm:

```sh
# one-time: prepare a patched rp2040js (inside the emulator image or a
# local rp2040js 1.4.4 checkout); run from the repository root so the
# relative patch path resolves
cp -r /workdir/rp2040js-1.4.4 /tmp/rpjs-uart       # or your local checkout
patch -d /tmp/rpjs-uart -p1 < tests/emulator/rp2040js-uart-ifls-rtim.patch
# sanity: the patch's own unit tests (NOT run during authoring)
cd /tmp/rpjs-uart && npx tsx test-uart-ifls-rtim.ts # 11 UART IFLS/RTIM tests
npx vitest run                                      # existing rp2040js tests

# run the e2e shell test against the patched emulator (from the
# repository root; the repo is mounted at the same path inside the
# container because the runner script is passed by absolute path)
ITEST_EMULATOR_CMD="docker run --rm \
  --entrypoint /workdir/rp2040js-1.4.4/node_modules/.bin/tsx \
  -v /tmp/rpjs-uart:/workdir/rp2040js-1.4.4:ro \
  -v $PWD:$PWD:ro \
  rp2040js-emulator:1.4.4" \
  tests/run-integration-tests.sh --shell-e2e
```

Alternatively bake the patch into an image and point `EMULATOR_IMAGE`
at it:

```sh
docker run --name rpjs-uart \
  -v "$PWD/tests/emulator/rp2040js-uart-ifls-rtim.patch:/tmp/uart.patch:ro" \
  --entrypoint bash rp2040js-emulator:1.4.4 -c \
  'patch -d /workdir/rp2040js-1.4.4 -p1 --forward --batch < /tmp/uart.patch'
docker commit rpjs-uart rp2040js-emulator:1.4.4-uart
docker rm rpjs-uart
EMULATOR_IMAGE=rp2040js-emulator:1.4.4-uart tests/run-integration-tests.sh --shell-e2e
```

### What the runner checks

The runner (`tests/emulator/run-e2e-shell-test.ts`) waits for the bsh
prompt on UART0 TX -- detected as the line-anchored sequence `"\n> "`
because the boot motd ASCII art (`dist/motd.txt`) contains `"> "`
mid-line -- then reports these cases through the usual ITEST line
protocol (emitted by the runner itself; no guest suite exists in this
image):

| suite | case | what it proves |
|-------|------|----------------|
| `itest_hwconfig` | `uartifls` | host bus read of UARTIFLS (0x40034034): the whole 6-bit trigger-select field must be 0 (the fixed driver writes 0x00). Fails for the reset default 0x12 (half-full RX trigger) and -- with 0xffffffff -- on a stock emulator that does not model the register at all |
| `itest_hwconfig` | `uartimsc_rxim` | UARTIMSC (0x40034038) bit 4 (RXIM) unmasked |
| `itest_hwconfig` | `uartimsc_rtim` | UARTIMSC bit 6 (RTIM) unmasked -- without it single keystrokes below the RX trigger are never serviced |
| `itest_bsh_echo` | `prompt_seen` | bsh booted and printed its prompt (precondition for everything below) |
| `itest_bsh_echo` | `echo_single_byte` | host feeds one byte (0x41, 'A') via `mcu.uart[0].feedByte()` and waits for the echo on UART0 TX. With the bug + the patch: 1 byte does not reach the half-full trigger (8) and RTIM is masked, so the byte sits in the FIFO and no echo ever appears -> FAIL. With the fix: 1 byte still does not fire RIM (trigger is now 2), but RTIM fires after 32 bit periods, the driver drains the FIFO, bsh reads and echoes -> PASS. Also catches the bsh echo bug (received but never echoed -> FAIL) |
| `itest_bsh_echo` | `command_roundtrip` | host feeds `'\r'` and waits for bsh to execute the line "A" and print `Invalid command` -- proves the full input -> line buffer -> parse -> output path |

Exit codes follow the runner contract (0 pass, 1 case failure,
2 timeout/boot failure/deadlock, 3 emulator fault) and every exit
prints the `DISTRIBUTION RESULT:` verdict line.

Expected outcomes:

| emulator | pl011 driver | result |
|----------|--------------|--------|
| stock rp2040js | fixed (main) | `uartifls` FAILs (register reads 0xffffffff -- model missing); echo passes vacuously (stock `feedByte()` interrupts unconditionally) -- run stays red, apply the patch |
| patched | buggy (pre-`adec5e135`) | `uartifls` + `uartimsc_rtim` FAIL (reset 0x12 / RTIM masked) and `echo_single_byte` FAILs (byte stuck in the FIFO) -- the bug is caught |
| patched | fixed (main) | all 6 cases PASS |

Caveat: the patch changes `feedByte()` semantics (no more
unconditional RX interrupt), so the feed-based guest suites
(`itest_irq`, `itest_shell`) must NOT be run against the patched
emulator without reviewing their bounded waits -- a single fed byte is
now delivered via RTIM after up to ~32 bit periods (~278 us at
115200 baud) instead of immediately (e.g. `itest_shell`'s
`READ_DEADLINE_TICKS` budget). The default CI runs stay on the stock
emulator; `--shell-e2e` is not yet wired into
`.github/workflows/build-integration-tests.yaml` (mirror the "Run MPU
integration tests" step, applying this patch after the standard run).

## IPC payload test distribution

A second test distribution (`tests/itest_p*.c`, shared helpers in
`tests/payload_common.h`) shoots **crafted raw MR words + message tags**
through kernel-mediated IPC (`L4_ipc`) and asserts the behavior mandated
by the **L4 X.2 specification** (`docs/l4-x2-r7.pdf`) — not the current
kernel's behavior. Where the kernel deviates from the spec, the test
FAILS (or hangs); that is the point of the distribution: it documents
spec deviations as observable, reproducible evidence.

### Running it

```sh
tests/run-integration-tests.sh --payload              # all suites, one image
tests/run-integration-tests.sh --payload --per-suite  # one image+run per suite
```

CI does **not** run the payload distribution yet: on the current kernel
several cases fail or hang by design (they document spec deviations), so
there is no green baseline to enforce. Run it manually with the commands
above; enable a CI job once expected-deviation annotations give the suite
a green baseline (see the hang-scope notes below).

`--payload` stamps `tests/dist/payload.yaml` from the same shared build
(default build dir `build-itests`; all suites are compiled in once, image
content is chosen at stamp time). The payload image contains the
kernel, root, pl011 (the framework reports through the term service)
and the payload suites (the spec drops `bsh`/`shterm`): the kernel has
`THREAD_MAX_COUNT = 16` (`kern/thread.c`) and the payload image uses 15
threads (4 system + pl011 + 5 suite mains + 5 children). `itest_pcomp`
is not in this image: with 6 suite mains + 6 children it would need 17
threads and exceed `THREAD_MAX_COUNT`; compound strings are implemented
in `copy_payload`, so the suite runs in the sequential distribution
(`sequential.yaml`) instead. `tools/mkdist.py`
enforces this budget for every spec (each init entry counts 1 thread
plus its optional `children` estimate, on top of 4 system threads).

**Binary names must be at most 15 characters.** The romfs driver
(`lib/romfs/romfs.c`, `romfs_file_info()`) reads only the first 16 bytes
of each filename (`char name[16]` in `lib/romfs/include/romfs.h`; the
code carries a "BUG: The name can be longer than 16 chars" comment), so
longer names cannot be opened and `usr/root` **silently skips** their
`/etc/inittab` spawn — the machine then boots with no test output at
all. This cost significant debugging time; the suite names
(`itest_payctl`, `itest_pshint`, `itest_pgrant`, `itest_pctrl`,
`itest_presvd`, `itest_pcomp`) all fit. `tools/mkdist.py` rejects specs
whose romfs file names exceed 15 characters.

### Payload protocol (read before modifying)

Each payload binary spawns ONE child thread; parent and child share all
globals (single address space). Per message the parent crafts
`mr[1..u+t]` + the tag by hand (`L4_load_mr(s)`, `L4_set_msg_tag`) and
sends it; the child receives and reports back what the kernel actually
delivered as 8 untyped reply words (observed tag, error word, MR1..4,
BR0 after recv, string-bytes match).

**Scheduling note (updated after the scheduler fairness fix):** the
systick ISR (`kern/kalarm.c`, `__isr_systick`) never reschedules
directly; a reschedule kalarm event re-registered on every context
switch fires about every 10 ticks, and equal-priority threads are
scheduled FIFO round-robin (enqueue-sequence tie-break in
`kern/thread.c`). A busy-spinning thread therefore no longer starves
the other threads -- before that fix, the scheduler heap ordered equal
priorities so that two spinners could rotate forever and starve
everything else (observed empirically: an early version of this
protocol spun on a shared flag and produced zero UART output). The
protocol still uses **no busy waiting and no shared-memory handshake
flags** by design: every wait is a blocking `L4_ipc` with `L4_never`
timeouts (which register no kalarm event), in a strict
request-response alternation (parent: send-only, recv-only; child:
recv-only, send-only reply). This cannot desync: every send is
matched by exactly one recv, and on a `copy_payload()` error the kernel
wakes BOTH threads with E=1, after which the child still sends its reply
and the parent still collects it. The acceptor race is safe because the
kernel reads the receiver's BRs only inside `copy_payload()` at the
rendezvous — strictly after the child blocked in its recv, which is
strictly after it loaded its BRs.

### Hang scope (verified empirically)

`copy_payload()` runs on the **kernel thread** (`softirq_svc` ->
`syscall_ipc`). An infinite loop or a panic there **wedges the WHOLE
machine**, not just the sender (observed before the typed-item rework:
`itest_pshint` announced its cases, then the PC froze inside kernel
flash at `0x1000d4xx` and the later payload suites were "never heard
from"; the compound-string panic wedged the machine the same way,
because `reset_processor()`'s AIRCR write is not implemented by
rp2040js). The reworked `copy_payload` rejects malformed or unsupported
items with a clean IPC error instead of looping or panicking. This is
why `--per-suite` exists: it stamps a
single-suite image per run (`tools/mkdist.py --only-suite <suite>` on
the same spec, from the same build -- nothing is recompiled) so every
case gets an exact PASS/FAIL/HANG attribution.

### Runner contract

The host runner prints a final verdict line on every exit path:

```
DISTRIBUTION RESULT: PASS (all N suites reported, M cases passed)
DISTRIBUTION RESULT: FAIL (<reason>, missing suites: <names>)
```

The distribution is **considered failing** unless every suite in the
manifest reports `ITEST-DONE` with all cases PASS. Anything else — a
`FAIL` line, a missing report, a timeout, an instruction-budget
exhaustion (hang/idle wedge), a deadlock, an emulator breakpoint — means
the distribution failed. Exit codes: 0 pass, 1 case FAIL/protocol
violation, 2 timeout/missing report/deadlock, 3 emulator fault.
`--per-suite` aggregates the worst per-suite code (3 > 2 > 1 > 0) and
prints its own aggregate verdict line.

### Cases, spec citations and observed behavior on the current kernel

All citations are to `docs/l4-x2-r7.pdf` (extract with
`pdftotext docs/l4-x2-r7.pdf /tmp/l4spec.txt`). "SPEC-MANDATED" means
the spec defines the expected behavior; "SPEC-SILENT" means the spec
does not define the kernel's reaction and the test asserts only the
minimal robustness requirement (IPC terminates with E=1 and a defined
error code e=1..7 per p.67-68; never hang, never crash, never read or
write out of bounds) — **the owner decides the exact expected error
codes for the SPEC-SILENT cases**.

| # | case (suite) | spec citation | expectation | class | current kernel |
|---|--------------|---------------|-------------|-------|-----------------|
| 1 | `map_item_valid` (`itest_payctl`) | §5.2 p.55 ("A map operation is a no-op within the same address space"), p.51, p.66 | 2-word map item delivered intact, receiver C bit regenerated (single item => C=0), no error | SPEC-MANDATED | **PASS** |
| 2 | `string_item_valid` (`itest_payctl`) | §5.5 p.59, p.66 (s=1 + buffer string items in BR1...) | 16 string bytes copied into the receiver's buffer | SPEC-MANDATED | **PASS** |
| 3 | `string_item_not_accepted` (`itest_payctl`) | p.66 ("StringItems are accepted iff s = 1"; BR1... ignored if s=0), p.68 e=4 "(2) if not enough buffer string items are present" | E=1 with e=4 on both threads, nothing delivered | SPEC-MANDATED | **PASS** (positive control) |
| 4 | `string_item_cache_hint` (`itest_pshint`, hh=01/10/11) | p.51 ("0hhC StringItem" for ALL four hh), §5.5 p.59 (hh is only a processor-dependent cacheability hint; this spec revision defines no ARM hint semantics — the changelog removed the ARM appendix) | transferred EXACTLY like hh=00: bytes delivered, no error. An error return is NOT spec-conforming | SPEC-MANDATED | **PASS** (since the typed-item rework: every 0hhC type field is treated as a string item) |
| 5 | `grant_item` (`itest_pgrant`) | §5.3 p.57, p.66 (RcvWindow covers the snd fpage => accepted), p.51 | item accepted and delivered (2 words, C regenerated), no error | SPEC-MANDATED (delivery level) | **PASS** (grant items are delivered as two MR words; no MMU, so the mapping side effect is not observable) |
| 6a | `ctrl_xfer_not_accepted` (`itest_pctrl`, acceptor c=0) | p.66 ("CtrlXferItems are accepted iff c = 1") | not accepted; resulting error code not stated by the spec | SPEC-SILENT (code) | **PASS** (rejected with E=1 + e=4 message overflow since the typed-item rework; the exact code remains an owner decision) |
| 6b | `ctrl_xfer_accepted` (`itest_pctrl`, acceptor c=1) | §5.4 p.58 (kernel sets the masked control registers; ids architecture-specific; this spec revision defines no ARM ids) | IPC terminates; if it fails, a defined error code | SPEC-SILENT | **PASS** (accepted with c=1, mask=0: delivered verbatim, no register side effects — no ARM ids defined; a non-zero mask is rejected, see case 6c) |
| 6c | `ctrl_xfer_mask_unsupported` (`itest_pctrl`, acceptor c=1, mask=1) | §5.4 p.58 (word count architecture-specific; this spec revision defines no ARM ids) | IPC terminates with E=1 + defined error code; no hang/crash | SPEC-SILENT | **PASS** (rejected cleanly with e=4 — the register word count is unknowable) |
| 7 | `reserved_type` (`itest_presvd`, type field 0b111) | p.51 assigns "Reserved" — no semantics, no section | IPC terminates with E=1 + defined error code; no hang/crash/OOB | SPEC-SILENT | **PASS** (rejected with E=1 + e=4 message overflow since the typed-item rework; exact code remains an owner decision) |
| 8a | `mr_file_boundary_16` (`itest_payctl`, u=14 t=2 => 1+u+t=17 > 16 MRs) | p.51/p.65 (message words live in MRs; this implementation has 16 MRs incl. tag, `include/l4/utcb.h`) | kernel must reject (words beyond the implemented MR file cannot exist) and never read/write OOB; exact code not stated | SPEC-SILENT (code) | **PASS** (rejected with E=1 + e=4 since the copy_payload bounds fix: u+t must fit MR1..MR15) |
| 8b | `mr_file_boundary_17` (`itest_payctl`, u=15 t=2 => u+t=17) | same | reject + defined code + no OOB | SPEC-SILENT (code) | **PASS** (positive control: 17 > 16 triggers the existing check) |
| 9 | `odd_t` (`itest_payctl`, t=1 with a 2-word map item) | p.51 ("The typed items must exactly fit into MR u+1...u+t" — a sender obligation; kernel reaction not defined) | no hang; kernel either rejects (E=1 + defined code) or bounds the transfer to the declared section (receiver t <= 1) | SPEC-SILENT | **PASS** (odd t rejected up front with E=1 + e=4 since the copy_payload bounds fix) |
| 10a | `c_bit_correct` (`itest_payctl`, sender C bits (1,0)) | p.51 ("Upon message sending, the C bits are completely ignored. The kernel will, however, ensure that the MRs on the receiver side will have the C bits set properly.") | receiver C bits (1,0) | SPEC-MANDATED | **PASS** (control: verbatim copy coincidentally complies) |
| 10b | `c_bit_all_clear` (sender C bits (0,0)) | p.51 | receiver C bits (1,0) | SPEC-MANDATED | **PASS** (C bits regenerated on delivery) |
| 10c | `c_bit_last_set` (sender C bits (1,1)) | p.51 | receiver C bits (1,0) | SPEC-MANDATED | **PASS** (C bits regenerated on delivery) |
| 10d | `c_bit_string_item` (`itest_payctl`, string+map items, sender C bits (1,1)) | p.51 (C bits regenerated for ALL typed items) | receiver C bits (1,0), string bytes delivered, map item intact | SPEC-MANDATED | **PASS** (string-item C bits regenerated since the typed-item rework) |
| 11 | `compound_string` (`itest_pcomp`) | §5.5 p.59-60 (compound strings gathered/scattered as ONE logical string) | the two substrings "BradypOS"+"-payload" are delivered as one 16-byte logical string, no error | SPEC-MANDATED | **PASS** (since the typed-item rework: the substring chain is gathered into the receiver's buffer as one logical string and delivered as one simple string item; the suite runs in the sequential distribution) |
| 11b | `compound_not_accepted` (`itest_pcomp`, acceptor s=0) | p.66 (s bit), p.68 e=4 | E=1 + e=4 on both threads, nothing delivered | SPEC-MANDATED | **PASS** |
| 11c | `compound_buffer_too_small` (`itest_pcomp`, 8-byte buffer < 16-byte gathered string) | p.68 e=4 | E=1 + e=4, nothing delivered | SPEC-MANDATED | **PASS** |
| 11d | `compound_truncated_chain` (`itest_pcomp`, cont=1 but t ends the chain) | p.51 (items must exactly fit MR u+1..u+t) | E=1 + defined code, no hang/OOB, nothing delivered | SPEC-SILENT | **PASS** (rejected with e=4) |
| 12a | `atomic_malformed_item` (`itest_payctl`, valid map item + malformed fpage size_log2=32, receiver in a fresh AS) | §5.2/§5.3 (map/grant side effects happen on delivery; a failed send delivers nothing), §5.7 (no-op items are not errors) | E=1 + e=4, and the valid first item is NOT applied to the receiver's AS: verified via a region-budget probe (3 further valid items must fit) and, on MPU-enforcing targets, via the child's probe store faulting with a pagefault IPC (MR1 = target, MR2 = store IP) | SPEC-MANDATED | **PASS** since the copy_payload two-phase delivery fix (issue #51); **FAIL** before it (first item applied despite the failed send) |
| 12b | `atomic_budget_item` (`itest_payctl`, 4 valid map items, 4th exhausts the 8-region budget, receiver in a fresh AS with 5 mappings) | same | E=1 + e=4, and none of the first three items is applied: verified via a region-budget probe with 3 fresh pages (must be accepted) | SPEC-MANDATED | **PASS** since the copy_payload two-phase delivery fix (issue #51); **FAIL** before it |
| 13 | `string_items_br_exhausted` (`itest_payctl`, 4 string items, 3 buffer descriptors in BR1..BR6) | p.68 e=4 ("not enough buffer string items are present"), p.65 (BR file bound) | E=1 + e=4, nothing delivered (atomic), no OOB read past the BR file | SPEC-MANDATED | **PASS** (BR bounds check added in the typed-item rework; previously the 4th item read br[8] OOB) |
| 14 | `string_scatter_buffer_unsupported` (`itest_payctl`, receiver buffer descriptor with the compound bit set) | §5.5 (compound receiver string items) | E=1 + defined code instead of a panic, nothing delivered | SPEC-SILENT | **PASS** (clean rejection since the typed-item rework; previously panicked) |

**SPEC-SILENT cases where the kernel now chooses message overflow
(e=4) unless the owner decides otherwise: 6a, 6c, 7, 11d, 14 (8a, 8b, 9
and 6b also leave the exact code open; the kernel uses e=4 for them).**

**Known spec gaps (untestable in the current OS design):**

* Case 5/6b address-space-level effects: BradypOS is a single-address-
  space OS without an MMU, so the §5.3 grant side effect (mapping the
  fpage in the grantee, implicitly unmapping conflicting pages) and the
  §5.4 register transfer cannot be observed. The tests assert the
  expressible delivery/acceptance level only.
* Case 11/14: scatter on receive (compound receiver buffer descriptors
  in the BR file) is still unimplemented -- the kernel rejects it with a
  clean E=1 + e=4 error (case 14) instead of panicking.

### Actual vs expected summary (current kernel, verified in the emulator)

* Sequential run (default mode): all 14 suites report — including all
  payload suites and `itest_pcomp` — with **every case PASS** (103 cases).
  `tests/dist/expected-failures.txt` is empty: no known typed-item
  conformance gaps remain. Runner verdict:
  `DISTRIBUTION RESULT: PASS (all 14 suites reported, 103 cases passed)`,
  exit 0 ("ALL TESTS PASSED").
* Combined run (`--payload`): all five payload suites report with every
  case PASS (`itest_pcomp` is not in this image — thread budget, see
  above; it runs in the sequential distribution).
* Per-suite runs (`--payload --per-suite`): every suite gets its own
  image and emulator run, so each case is attributed exactly; the
  aggregate exit code is the worst per-suite code.

## Kernel bugs found while writing these tests

Most bugs found while writing these tests are **fixed on this branch**
(kernel changes in `kern/thread.c`, `kern/kalarm.c`,
`kern/syscall/ipc.c`, `kern/syscall/thread_control.c`) and are covered
by the regression suites `itest_kthread` and `itest_kipc`:

1. **kalarm event list corruption** (`kern/kalarm.c`): fixed by the
   register/remove/update rewrite. IPC receive timeouts and yield-based
   pausing work now; `itest_kipc` covers multi-event calendars, early
   wakeup + re-block, and pause after an early-completed timeout.
2. **Thread deletion left stale entries** (`kern/thread.c`):
   `thread_list_delete()` incremented entries instead of shifting them
   and `delete_thread()` never cleared `tcb->global_id`. Fixed;
   `itest_kthread` covers mid-list deletes, post-delete reachability
   and create/delete churn.
3. **Thread-list insert corruption** (`kern/thread.c`):
   `thread_list_find()` returned wrong insertion points for mid-list
   inserts, leaving the list unsorted so existing threads became
   unfindable. Fixed with a lower-bound search; `itest_kthread`'s
   `insert_order` case covers out-of-order child creation.
4. **Sibling list corruption with multiple children**
   (`kern/syscall/thread_control.c`): fixed with the `prev_sibling`
   fixup; children may now be alive concurrently and `itest_kthread`'s
   churn cases cover create/delete sequences.
5. **`find_ipc_partner_local()`** (`kern/syscall/ipc.c`) advanced the
   sibling list twice per iteration. Fixed; covered by `itest_kipc`'s
   local-id cases where constructible.
6. **kevent lifecycle** (`kern/thread.c`, `kern/syscall/ipc.c`): a
   blocked thread's kalarm event was never unregistered when woken
   early, and `delete_thread` left events behind and did not detach the
   current thread. Fixed; covered by `itest_kipc` and `itest_kthread`'s
   `hardfault_kill` case.

**Fixed on branch fix/spawn-lifecycle:**

- **Root's start protocol clobbered the UTCB** (`usr/root/exec.c`):
  the old `*sp-- = utcb; *sp-- = got;` sequence wrote the UTCB address
  at `[__sp]`; for binaries whose `__sp` coincides with `__utcb`
  (all newlib programs, and `usr/bsh`/`usr/pl011` when their .bss
  lands 512-aligned) this overwrote the UTCB `global_id` field that
  `write_utcb()` initialized, so `L4_my_global_id()` returned garbage
  and every newlib program's exit path failed to delete its own
  thread (leaving a zombie that wedged the sequential distribution).
  Fixed by placing the protocol words at `[__sp - 8]`/`[__sp - 4]`
  (below `__sp`, inside the stack area) and by kernel/root-side
  overlap validation; covered by `itest_libc.my_global_id` and
  `itest_kthread.spawn_frame_write`.

## CI

`.github/workflows/build-integration-tests.yaml` builds the test image
in the shared `builder-arm-none-eabi` container and runs the emulator
step once that image ships node + rp2040js (set `RP2040JS_HOME` /
`ITEST_EMULATOR_CMD`, see the workflow comments). Until then the
emulator step skips with a warning; the build step always runs.

## Adding a test

1. Create `tests/itest_<name>.c` defining test cases and
   `itest_suite_main()` (see the existing suites).
2. Add the binary to `ITEST_BINARIES` in `tests/CMakeLists.txt` (this
   also adds it to the romfs, the inittab and the runner manifest).
3. Run `tests/run-integration-tests.sh`.

IPC timeouts, yield loops and concurrent children are usable now that
the kalarm and thread-list bugs are fixed; `itest_kipc` and
`itest_kthread` show the patterns.
