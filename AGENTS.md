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

## Running in the emulator

BradypOS runs in [rp2040js](https://github.com/wokwi/rp2040js), wokwi's
RP2040 emulator, packaged as a Docker image via
`emulator/emulator/Dockerfile`. The Dockerfile takes the rp2040js
version as the build argument `RPJS_VER` (default `0.1.0`); use a
recent version such as `1.4.4`, whose demo supports `--image`:

```sh
docker build --build-arg RPJS_VER=1.4.4 -t rp2040js-emulator:1.4.4 emulator/emulator
```

### Semihosting caveat

rp2040js does **not** serve ARM semihosting calls. Its simulator
halts the machine on *any* `bkpt` instruction, and the kernel emits
its debug output through semihosting (`bkpt 0xab` via `sh_write0` in
`kern/debug.c`). With a default kernel build the emulator therefore
stops at the kernel's first `dbg_puts` and nothing else happens.

To boot in the emulator, build with semihosting disabled (branch
`emulator-no-semihosting`):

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
