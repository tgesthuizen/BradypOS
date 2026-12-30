# Project Instructions

This is BradypOS, a simple operating system for RP2040
microcontrollers.

## Project Overview

The project is an implementation of the L4 microkernel specification.
It is separated into bootloader, kernel, init process, and userspace
programs.

## Architecture

- `kern`: Source code for the kernel
- `lib`: Reusable software libraries for achieving common tasks
- `usr`: Userspace processes
- `usr/root`: Source code for the init process
- `boot`: Directory of the boot loader

## Commit strategy

Every commit MUST be clang-format clean before it is committed -- no
exceptions. Mis-formatted code turns the `check-formatting` CI gate red
on every push and pull request and blocks merging, so formatting is
part of committing, not an optional cleanup afterwards:

- Format the C sources/headers you changed, then verify the WHOLE tree
  exactly like CI does, before every commit and every push:

  ```sh
  # one-time: the pinned formatter. CI pins clang-format 23.1.8 (pip
  # wheel); the distro apt version formats some files differently and
  # gives false results, so do not use it.
  python3 -m venv /tmp/cf && /tmp/cf/bin/pip install clang-format==23.1.8

  # format the files you changed
  /tmp/cf/bin/clang-format -i <changed files...>

  # verify the whole tree the way CI does -- must print "passed"
  CLANG_FORMAT=/tmp/cf/bin/clang-format sh scripts/check-clang-format.sh
  ```

- If `scripts/check-clang-format.sh` lists any file as NOT FORMATTED,
  the commit is not ready: run the formatter, review the diff, and only
  then commit. Never push with a red format check.
- Formatting fixes are whitespace-only by construction; confirm with
  `git diff -w` (empty output means pure formatting) and keep them in
  their own commit when they are not part of the change being made.

## Source comments

Comments in source files must be self-contained and must NOT reference
the development platform: no issue-tracker numbers ("issue #52"), no
pull-request numbers, no forge or CI-system names. State the technical
rationale directly -- what the code does, why, and which L4 X.2 section
or hardware-manual page mandates it. History and discussion belong in
commit messages and the tracker, not in the source. The rule applies to
references a change newly introduces; pre-existing references in
untouched comments are left alone (cleaning those up is a separate,
deliberate change).

## MPU support (PMSAv6)

The kernel enforces address-space protection with the RP2040 Cortex-M0+
MPU (ARMv6-M PMSAv6, 8 regions, ARM DDI0419E B3.5). Design, L4 behavior
mapping and known MVP deviations: `docs/mpu-design.md`. Key facts:

- `kern/mpu.c` detects the MPU (MPU_TYPE.DREGION + an MPU_CTRL
  write/readback check, so emulators that return 0xffffffff for
  unimplemented registers are detected as "no MPU") and programs one
  naturally aligned power-of-two region per address-space mapping
  (`struct as_mapping` in `kern/memory.c`, max 8 per AS) on every
  context switch (`switch_context` in `kern/thread.c`), before the
  exception return.
- Unprivileged ASes run with CONTROL.nPRIV=1; kernel threads and root's
  AS are privileged (MPU PRIVDEFENA background region gives them full
  access). With no MPU detected, everything stays privileged -- the
  pre-MPU behavior.
- MPU faults arrive as HardFault; `kern/fault.c` classifies them
  (fetch faults use the stacked PC; data-fault addresses are recovered
  by decoding the Thumb load/store -- ARMv6-M has no fault-address
  register) and generates the L4 X.2 §7.3 pagefault IPC to the
  thread's pager (MR0 tag with rwx reason bits, MR1 fault address, MR2
  faulting IP). Root's default pager policy is record-and-delete.
- Map/grant items apply their address-space side effects on delivery
  (`apply_map_item` in `kern/syscall/ipc.c`); `L4_unmap` revokes
  mappings (f=1 also revokes in the caller's own AS, per L4 X.2 §4.2).
  Unmap is possession-gated (an fpage no single mapping of the caller's
  AS covers is a no-op) and revokes recursively only in ASes holding
  mappings DERIVED from the caller's, following the `mapper_as`
  provenance recorded in each `struct as_mapping` (`as_unmap_recursive`
  in `kern/memory.c`) -- never a blind global scan.
- A pager can resolve a pagefault by replying with a map/grant item
  (u=0, t=2): the kernel applies the mapping to the faulter's AS and
  resumes it at its stacked PC. The faulter must be in a different AS
  than the pager (same-AS maps are spec no-ops), so unprivileged
  pagers get a bounded `space_control` self-service case: they may
  initialize the AS of a thread they created (pager == caller) when it
  is still unassigned, with the UTCB area rights-bounded to memory the
  caller already holds R|W on. Reconfiguring a live AS stays
  privileged-only (root).
- Device drivers get their MMIO windows mapped by root at load time
  (`driver_mmios` in `usr/root/exec.c`). Windows are 16 KiB because the
  rp2040_utils mmio helpers use the RP2040 atomic register aliases at
  peripheral+0x1000/+0x2000/+0x3000.
- Tests: `tests/itest_mpu.c` (run with
  `tests/run-integration-tests.sh --mpu` on an MPU-enforcing target --
  real hardware or rp2040js with `tests/emulator/rp2040js-mpu.patch`
  applied; see `tests/README.md`, "MPU enforcement tests").

## Documentation

Right now, documentation is not checked into `git`.
However, there are various PDF files lying in `docs/` that contain
crucial information about the project.
`docs/manual.pdf` contains documentation that I've written about some
internas.
`docs/rp2040.pdf` is the reference manual for the specific processor.
`docs/armv6m.pdf` is the reference manual for the processor
architecture.
`docs/l4-x2-r7.pdf` is the reference manual for the kernel
specification.
`docs/pl011_uart.pdf` is the reference manual for the UART periphery.

It is crucial for you to be able to map the abstract concepts found in
these files to specific features in source code to understand how
different software components work together.

## Building

Prerequisites: CMake, make, genromfs, python3 with PyYAML (the
distribution images are assembled by `tools/mkdist.py`, which parses YAML
specs; on Debian/Ubuntu: `apt-get install python3 python3-yaml`) and an
`arm-none-eabi-*` GCC toolchain. On this machine the toolchain lives in
`~/bradypos/bin`, which must be on `PATH`:

```sh
export PATH="$HOME/bradypos/bin:$PATH"
```

The toolchain at `~/bradypos` contains **binutils 2.47**, **GCC 16.2.0**,
and **gdb 18.1** (built with Python support for the elf-sniffer plugin),
plus **OpenOCD 0.12.0**. It was built with `toolchain/build-toolchain.sh`
(see `toolchain/README.md` on the `ci-container` branch for details).
The previous toolchain (binutils 2.45 + GCC 15.2.0) is backed up at
`~/bradypos-old`.

Configure and build in an out-of-tree build directory:

```sh
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=arm-gcc.tc -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
```

The build produces the flash image `build/dist/bradypos.bin`
(symlinked as `build/bradypos.bin`). The image layout is: the BS2
second-stage bootloader at `0x10000000`, then the BradypOS bootloader
(`boot/`), then the romfs filesystem (generated with genromfs, see
`dist/`) containing `/sbin/kern`, `/sbin/root` and the `/bin/*`
utilities. At boot the bootloader loads the kernel and the init
process from the romfs and jumps to the kernel with a boot info
structure.

### Distribution images (YAML-driven)

Image *content* is described by YAML specs, not by CMake logic:

- `dist/default.yaml` -- the default image (built by the `image` target)
- `tests/dist/itest.yaml` -- standard userspace + integration suites
- `tests/dist/payload.yaml` -- IPC payload suites only

The CMake build emits `build/dist/manifest.json` (component ELFs, output
names, romfs directories, init modes from the targets' `INIT_TASK`
properties, tool paths, the kernel's `THREAD_MAX_COUNT`), and
`tools/mkdist.py` assembles an image from the manifest plus a spec:

```sh
python3 tools/mkdist.py --build build --spec dist/default.yaml -o out.bin [--hex]
```

See the `tools/mkdist.py` docstring for the spec format (components,
init list, etc files, `base:` inheritance, `--only-suite` for
single-suite test images) and `dist/README.md` for an overview. Many
different images can be stamped from ONE cmake build. Test programs are
always compiled, exactly like the regular `usr/` programs; only image
content lives in the YAML specs. The remaining compilation options
(e.g. `BRADYPOS_KERN_SEMIHOSTING`) live in CMake.

Useful CMake options:

- `BRADYPOS_TARGET_PLATFORM` (default `rp2040`)
- `BRADYPOS_KERN_SEMIHOSTING` (default `ON`, exists on branch
  `emulator-no-semihosting`): when `OFF`, the kernel emits no ARM
  semihosting calls (`bkpt 0xab`) at all and its debug output is
  dropped. This is required for running in the emulator, see below.

Notes:

- `build*/` directories are not tracked in git.
- `bradypos.bin` in the build directory is a symlink; use `cp -L`
  when copying it into e.g. a Docker volume.

## Writing standard C programs (newlib)

BradypOS can build ordinary standard C programs against a **pure-CMake
newlib** (no autoconf/automake/configure anywhere in the build; the
owner rejected autoconf-in-cmake). The newlib subtree lives in
`lib/newlib` (newlib main @ 2024-07-10, version 4.4.0); refreshing to a
newer release is a follow-up.

### How the build works

- `lib/newlib/CMakeLists.txt` generates the two headers the autotools
  build would produce, with plain CMake `file(READ)`/`string(REGEX)`/
  `file(WRITE)` operations:
  - `newlib.h` from `newlib/newlib.hin` (the autoheader feature-config
    template) using a curated embedded profile (see
    `NEWLIB_CURATED_DEFINES` in that file: `_WANT_IO_C99_FORMATS`,
    `_WANT_IO_LONG_LONG`, `_HAVE_INITFINI_ARRAY`,
    `_HAVE_CC_INHIBIT_LOOP_TO_LIBCALL`, `_LDBL_EQ_DBL`,
    `_WANT_USE_LONG_TIME_T`; everything else stays undefined),
  - `_newlib_version.h` from `newlib/_newlib_version.hin`, with the
    version numbers parsed out of `newlib/acinclude.m4`,
  - a stub `config.h` (only the excluded `libc/sys/*` ports include it).
- The build assembles a build-tree sysroot at
  `build/lib/newlib/sysroot/`: `include/` (libc/include plus the arm
  machine overlay, mirroring the autotools `make install` header copy,
  plus the generated headers) and `lib/libc.a` + `lib/libm.a`.
- The libc subset is curated in `lib/newlib/newlib/libc/*/CMakeLists.txt`
  (argz, ctype, errno, misc, posix, reent, search, signal, ssp, stdio,
  stdlib, string, syscalls, time; libm from `libm/common` plus a few
  `libm/math` routines). Notable exclusions, all documented in the
  CMake files: newlib's own **malloc family** (BradypOS provides malloc
  itself, see below), `libc/sys/*` OS ports (BradypOS has its own
  syscall layer), `libc/machine/arm` armv7/thumb2 assembly (generic C
  routines are used), dirent (BradypOS implements it itself in
  `lib/newlib-bradypos`, see below), stdio64, iconv, ndbm,
  fnmatch, glob/ftw. (locale is mostly excluded, but
  `libc/locale/locale.c` IS built -- it compiles to the minimal
  single-byte "C" locale stubs with `_MB_CAPABLE`/
  `__HAVE_LOCALE_INFO__` undefined and provides `__global_locale`/
  `__locale_mb_cur_max`, which `strtol.c`/`vfscanf.c` reference.)
- Float printf/scanf (%f, %e, %g and the scanf counterparts) **is
  supported** (verified with GCC 16.2.0, see `usr/floattest`, which
  runs self-checking %f/%e/%g/sscanf cases in the rp2040js emulator).
  `NO_FLOATING_POINT` is NOT defined for the libc build, so
  `vfprintf.c`/`vfscanf.c` compile their `FLOATING_POINT` paths
  (legacy `dtoa.c`/`mprec.c`/`strtod.c`, all already in the curated
  build; `_NO_LONGDBL` stays defined because `_WANT_IO_LONG_DOUBLE`
  is undefined and long double == double on cortex-m0plus, so only
  the double routines are needed). The old rationale for disabling
  it -- that libgcc's `divdf3`/`divsf3` carry absolute
  function-pointer tables that become dynamic relocations against
  read-only segments -- is **obsolete with GCC 16.2.0**: the only
  allocated section with relocations in those objects is `.text`,
  carrying intra-text `R_ARM_THM_CALL` only (their `R_ARM_ABS32`
  relocations all live in non-allocated `.debug_*` sections), and
  the linked PIE's dynamic relocations (`R_ARM_RELATIVE`) all land
  in `.got`/`.data` in the writable LOAD segment, which the loader
  can relocate (read-only segments are mapped straight from the
  romfs image, `lib/elf/elf.c`). Float division links and runs
  cleanly. Cost: enabling float support grows any program that
  links printf by ~28 KB of flash (dtoa/mprec ~9 KB, the formatter
  itself ~6 KB, libgcc soft-float routines ~7 KB, plus an
  assert->fiprintf->abort->signal chain ~1 KB pulled in by
  mprec.h's `eBalloc`); .bss is unchanged, .data grows by the extra
  GOT entries (116 bytes for hello). Runtime note: dtoa allocates
  its Bigints with calloc, so the first %f conversion needs malloc
  (mmap via root's page allocator) to work.

### Building a program

Use the helper in `cmake/BradyposProgram.cmake` (included by the
top-level CMakeLists.txt):

```cmake
bradypos_add_standard_program(myprog myprog.c other.c)
```

It links the shared crt0 (`lib/newlib-bradypos/crt0.c` + `data.S`), the
syscall layer (`lib/newlib-bradypos`), newlib libc/libm from the
sysroot, and libgcc; applies the standard userspace link recipe
(`rom_app.ld`, `usr/version.ld`, `-pie`,
`-Wl,-E,-z,text,-z,common-page-size=512,-z,max-page-size=512`); and
registers the component in the dist manifest so YAML specs can ship it.
See `usr/hello/` for a complete example and `tests/dist/hello.yaml`
for a distribution spec shipping it (assemble with
`python3 tools/mkdist.py --build build --spec tests/dist/hello.yaml -o
hello.bin --hex`).

Program properties:

- **Entry ABI** (same as `usr/bsh/bsh.c`): root starts the thread with
  SP = `&__sp - 2` words; `_start` does `pop {r0, r1}; movs r9, r1` --
  **r9 is the GOT base**, required by `-msingle-pic-base` (all
  userspace is compiled with it; `L4_my_utcb()` loads `&__utcb` from a
  GOT slot at r9+offset). `__sp`/`__utcb` come from
  `lib/newlib-bradypos/data.S`; the stack size is
  `BRADYPOS_PROGRAM_STACK_SIZE` (default 4096, must be a multiple of
  512; newlib's printf needs much more stack than the 512 bytes the
  native programs use).
- **ctors**: `_HAVE_INITFINI_ARRAY` is defined and `rom_app.ld` provides
  `.preinit_array`/`.init_array`/`.fini_array` (in the writable segment,
  because root applies `R_ARM_RELATIVE` relocations by writing to the
  loaded pages) with the `__*_array_start/end` symbols; crt0 calls
  `__libc_init_array()` before `main()` and `__libc_fini_array()`
  after.
- **stdio fds 0/1/2** go to the terminal service (`include/term.h`
  protocol, pl011 driver); other fds go to the VFS (romfs server)
  via the protocol in `lib/vfs/include/vfs.h`. The romfs is read-only:
  `open` with write flags and `write` on file fds fail with `EROFS`.
- **malloc** is provided by `lib/newlib-bradypos/memory.c` on top of
  `bradypos_mmap()`/`bradypos_munmap()` (`lib/newlib-bradypos/
  bradypos-mmap.h`), which use root's page-allocation protocol
  (`ROOT_ALLOC_MEM`/`ROOT_FREE_MEM`, `usr/root/memory.c`). Regions are
  sub-allocated with `lib/buddy/linked_list_alloc.c` (page-granular:
  every allocation rounds up to whole 512-byte pages). newlib's own
  malloc sources are excluded from the libc build to avoid duplicate
  symbols. `_sbrk` always fails with `ENOMEM` -- sbrk's contiguous
  growth cannot be provided; use malloc/mmap.
- **malloc/mmap grant delivery**: root's `ROOT_ALLOC_MEM` reply is
  spec-correct (L4 X.2 p. 51: tag `u=0, t=2`, two-word grant item at
  MR 1..2; §5.3 grant semantics) and the kernel delivers it
  (`copy_payload` -> `apply_map_item` in `kern/syscall/ipc.c` maps the
  granted fpage into the receiver's address space, programmed as an MPU
  region on context switch), so `malloc`/`calloc`/`realloc`/`free`,
  `fopen` and buffered printf all work in standard programs (verified by
  the `itest_libc` memory cases). Caveats: allocation is page-granular
  (512-byte pages, so small allocations round up), `_sbrk` always fails
  with `ENOMEM`, and root's reclaim of a dead child's pages on exit is
  limited -- long spawn/exit cycles can accumulate SRAM pages (known
  issue, see the sequential-distribution notes in `tests/README.md`).
  `setvbuf` remains available when a program wants a fixed stdio buffer.
- Standard programs must **not** link `libstring` or the `l4` target
  (newlib provides its own string/memory functions and the L4 wrapper
  externals are compiled into `lib/newlib-bradypos` directly --
  duplicate symbols otherwise). The helper handles this.
- **dirent** (`opendir`/`fdopendir`/`readdir`/`readdir_r`/`rewinddir`/
  `seekdir`/`telldir`/`closedir`/`dirfd`) is implemented in
  `lib/newlib-bradypos/syscalls.c` on top of the VFS `readdir` op, with
  the platform `<sys/dirent.h>` overlaid onto the sysroot
  (`lib/newlib-bradypos/include/sys/dirent.h`). Directory streams come
  from a **static pool of 4** (bounded and allocation-free by design);
  `opendir` fails with `EMFILE` when the pool is
  exhausted. `MAXNAMLEN` is 64 (= `VFS_PATH_MAX`), `d_ino` carries the
  romfs offset, hardlinks report `DT_UNKNOWN` (genromfs emits `.` as the
  root header itself but as a hardlink in subdirectories, and `..`
  always as a hardlink; hardlinks are not resolved at readdir time).
  `scandir`/`alphasort`
  are **not yet implemented**.
- Further limitations: no
  wall clock (`_times`/`_gettimeofday` are `ENOSYS` stubs), single
  "C" locale (`lib/newlib-bradypos/locale.c` answers `_localeconv_r`).

## Running in the emulator

BradypOS runs in [rp2040js](https://github.com/wokwi/rp2040js), wokwi's
RP2040 emulator, used through the `rp2040js-emulator:1.4.4` Docker
image (see `tests/README.md` for how the integration tests drive it;
`tests/run-integration-tests.sh` runs images in it automatically).

### Semihosting caveat

rp2040js does **not** serve ARM semihosting calls. Its simulator
halts the machine on *any* `bkpt` instruction, and the kernel emits
its debug output through semihosting (`bkpt 0xab` via `sh_write0` in
`kern/debug.c`). With a default kernel build the emulator therefore
stops at the kernel's first `dbg_puts` and nothing else happens.

To boot in the emulator, build with semihosting disabled:

```sh
cmake -S . -B build-no-sh -DCMAKE_TOOLCHAIN_FILE=arm-gcc.tc \
  -DCMAKE_BUILD_TYPE=Debug -DBRADYPOS_KERN_SEMIHOSTING=OFF
cmake --build build-no-sh -j
```

### Running the image

Convert the raw flash image to Intel HEX (addresses must be absolute,
based at `0x10000000`):

```sh
arm-none-eabi-objcopy -I binary -O ihex -B arm \
  --change-addresses 0x10000000 \
  build-no-sh/bradypos.bin build-no-sh/bradypos.hex
```

Run the emulator demo with the image (the `--` is required so that
npm passes `--image` through to the demo script; the image entrypoint
is `npm start`):

```sh
docker run --rm \
  -v "$PWD/build-no-sh/bradypos.hex:/workdir/bradypos.hex:ro" \
  rp2040js-emulator:1.4.4 -- --image /workdir/bradypos.hex
```

The demo loads the bootrom, loads the image into flash, starts
execution at `0x10000000`, wires UART0 TX to stdout and listens for
GDB on port 3333. Stop it with Ctrl-C. Expected output once BradypOS
boots (the sloth MOTD is printed by `bsh` through the `pl011` driver
on UART0):

```
 .-~ ~.  ( )) (( )))
{>  y O)////  / // )
(``~ w``~/ )~/ ~/  }
( W  v  /  v   / w )
 \  V  ``    W``   )
  \   W    v    V /
   ``~=._._._.=~’’
BradypOS 0.1.1 rp2040
>
```

Current state in the emulator:

- Works: BS2, bootloader, kernel boot, init (`usr/root`) spawning
  `pl011` and `bsh`, the pl011 UART driver, and the bsh shell prompt.
- Kernel debug output is silent with `BRADYPOS_KERN_SEMIHOSTING=OFF`.
- UART input is not wired to stdin in the demo, so you cannot type
  into the shell yet. A custom runner can inject bytes with
  `mcu.uart[0].feedByte()`.
- `usr/shterm` uses semihosting for its stdin/stdout, but it is not
  in the generated inittab, so it does not affect booting.

### Writing a custom runner

For diagnostics, drive rp2040js directly instead of using the demo.
Pitfalls learned the hard way:

- Call `mcu.loadBootrom(bootromB1)` (from `demo/bootrom.js`)
  *before* loading the flash image: `reset()` fills the flash with
  `0xff` and loads the initial SP from the bootrom vector table.
- After loading the image into `mcu.flash` (offset 0 corresponds to
  `0x10000000`), set `mcu.core.PC = 0x10000000` to skip the bootrom.
- Override `mcu.onBreak` to log or serve semihosting calls (`r0` =
  syscall number, `r1` = argument) instead of stopping the machine;
  `SYS_WRITE0` (4) takes a pointer to a NUL-terminated string in
  `r1`. This is how the kernel's debug output can be made visible
  without patching rp2040js.
- The `Simulator` class stops on every `bkpt`; instantiate `RP2040`
  directly with a `SimulationClock` and call
  `mcu.core.executeInstruction()` in a loop for full control.

The directory `emulator/` also contains a separate, minimal test
kernel (its own CMake project in `emulator/kern`) that was used for
early emulator bring-up; it is not the BradypOS build described
above.

## Debugging on real hardware

BradypOS can be flashed and debugged on real RP2040 hardware using a
CMSIS-DAP debug probe (e.g. a Raspberry Pi Pico running the Debugprobe
firmware) and OpenOCD.

### Hardware setup

- Target: RP2040 board (e.g. Raspberry Pi Pico)
- Debug probe: CMSIS-DAP compatible probe connected via SWD
  (SWDIO, SWCLK, GND)
- The probe appears as `/dev/ttyACM0` (this is the *probe's* CDC-ACM,
  not the target's UART -- target UART output goes to physical GPIO
  pins and needs a separate USB-serial adapter to capture)

### Starting OpenOCD

```sh
~/bradypos/bin/openocd -f interface/cmsis-dap.cfg -f target/rp2040.cfg \
  -c "adapter speed 5000"
```

Or use the convenience script: `./launch_debug_server.sh`

OpenOCD listens on:
- **Port 3333**: GDB server
- **Port 4444**: Telnet console (for direct `monitor` commands)

### GDB

The `arm-none-eabi-gdb` in `~/bradypos/bin` is gdb 18.1 built **with
Python support** (linked against the system Python 3.14). This is
required for the `elf-sniffer.py` plugin (`add-symbol-file-for-pie`)
used by `debug.gdb` to load PIE binary symbols at runtime addresses.

**Caveat:** Because gdb links against the system `libpython3.14`, it
will break if the system Python is upgraded (the same issue that
killed the previous toolchain's gdb). If gdb fails with a
`libpython3.14.so.1.0: cannot open shared object file` error after a
system upgrade, rebuild gdb from the `gdb-18.1.tar.xz` tarball with
`--with-python` against the new system Python.

```sh
export PATH="$HOME/bradypos/bin:$PATH"
arm-none-eabi-gdb -x debug.gdb
# Then inside gdb:
(gdb) target remote localhost:3333
```

The system `gdb` (Debian package) does **not** have ARM target support
compiled in and cannot be used.

### The debug.gdb script

`debug.gdb` in the repository root defines helper commands for common
debugging tasks. It must be sourced from the repository root (paths
are relative). **Note:** the paths in `debug.gdb` are hardcoded to
`build/` -- edit them to match your build directory (e.g.
`build-release-os-lto/`).

```sh
cd /home/tibbe/src/BradypOS
export PATH="$HOME/bradypos/bin:$PATH"
arm-none-eabi-gdb -x debug.gdb
# Then inside gdb:
(gdb) target remote localhost:3333
```

#### `reflash` -- Flash and launch

Programs `build/dist/bradypos.bin` to flash at `0x10000000`, verifies
the write, then calls `launch_into_kernel`:

```
(gdb) reflash
```

#### `launch_into_kernel` -- Load kernel symbols and continue

Sets a one-shot breakpoint at `gdb_intercept_elf_positions_here` in
the bootloader (a label in `boot/boot.c` right before the bootloader
jumps to the kernel). When hit, it uses `add-symbol-file-for-pie` to
load kernel and root symbols at their runtime load addresses, then
continues execution.

```
(gdb) launch_into_kernel
```

This is the key command for symbolic debugging of the kernel and init
process. After it runs, `bt`, `info locals`, `print` etc. work against
kernel and root code.

#### `thread_cont <global_id>` -- Continue until a specific thread runs

Finds the TCB for the given L4 global thread ID, extracts the thread's
saved PC from its kernel stack, sets a one-shot breakpoint there, and
continues. Useful for breaking into a specific userspace thread.

```
(gdb) thread_cont 0x100  # example: thread with global ID 0x100
```

Requires kernel symbols to be loaded (run `launch_into_kernel` first)
and the kernel to be halted.

### The elf-sniffer: `add-symbol-file-for-pie`

`lib/elf/elf-sniffer.py` (sourced by `debug.gdb`) provides the
`add-symbol-file-for-pie` command. BradypOS uses PIE executables
loaded by `lib/elf` at runtime-chosen addresses, so gdb cannot
automatically know where sections live. This command reads the
`struct libelf_state` from the target's memory, parses the ELF file's
program headers and section headers, and constructs the correct
`add-symbol-file` command with runtime addresses.

Usage:
```
(gdb) add-symbol-file-for-pie <elf-file> <libelf_state-variable>
```

For the kernel and root (loaded by the bootloader), the
`libelf_state` variables are `kern_state` and `root_state` in
`boot/boot.c`'s `main()`. For userspace programs (loaded by root's
`load_executable` in `usr/root/exec.c`), the state variable is
`state` (a `static` in that function).

**Caveat:** In `-Os`/`-O2` builds, `static` local variables may be
optimized out or renamed, making them inaccessible from gdb. Debug
builds (`-DCMAKE_BUILD_TYPE=Debug`) keep them accessible.

### Common workflows

#### Flash a new image and verify boot

```sh
# Build (example: -Os with LTO, semihosting off for clean run)
cmake -S . -B build-release-os-lto -DCMAKE_TOOLCHAIN_FILE=arm-gcc.tc \
  -DCMAKE_BUILD_TYPE=MinSizeRel \
  -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON \
  -DBRADYPOS_KERN_SEMIHOSTING=OFF
cmake --build build-release-os-lto -j

# Flash via gdb
cat > /tmp/flash.gdb << 'EOF'
target remote localhost:3333
monitor reset halt
monitor program build-release-os-lto/dist/bradypos.bin 0x10000000 verify
monitor reset run
detach
quit
EOF
arm-none-eabi-gdb -batch -x /tmp/flash.gdb
```

#### Verify the system is booting

Sample core0's execution state over time. Look for:
- PC changing between samples (not stuck)
- `Handler PendSV` mode (the L4 context switcher -- proves the
  scheduler is running)
- `Thread` mode with varying PSP values (different user threads
  running)

```
# Via OpenOCD telnet (port 4444):
{ echo "reset run"; sleep 2;
  for i in 1 2 3 4 5; do
    echo "rp2040.core0 arp_halt"; sleep 0.5
    echo "resume"; sleep 1
  done
} | nc localhost 4444 | tr -d '\000-\037\177-\377' | grep -E "mode:|pc:"
```

Expected healthy output shows a mix of `Thread` and `Handler PendSV`
modes with different PC and PSP values across samples.

#### Set a breakpoint in the kernel

```
(gdb) target remote localhost:3333
(gdb) launch_into_kernel   # loads symbols, continues into kernel
# ... system is now running with symbols ...
(gdb) monitor halt
(gdb) break ipc_syscall    # or any kernel function
(gdb) continue
```

#### Inspect kernel thread state

With kernel symbols loaded and the kernel halted:

```
(gdb) print *find_thread_by_global_id(0x100)  # inspect a TCB
(gdb) print threads                            # if a threads array exists
```

#### Semihosting caveat on real hardware

The kernel emits debug output via ARM semihosting (`bkpt 0xab`) when
`BRADYPOS_KERN_SEMIHOSTING=ON` (the default). OpenOCD can serve these
calls with `monitor arm semihosting enable`, but the target halts on
each `bkpt` until the semihosting request is serviced. For clean
free-running operation, build with `BRADYPOS_KERN_SEMIHOSTING=OFF`.

