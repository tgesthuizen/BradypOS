# BradypOS ARM toolchain

`build-toolchain.sh` builds the BradypOS cross toolchain: **binutils** and
**GCC** for target `arm-none-eabi` (bare-metal ARM EABI), defaulting to the
versions of the reference toolchain installed at `~/bradypos`:

| component | version | notes |
|-----------|---------|-------|
| binutils  | 2.45    | `arm-none-eabi-as`, `arm-none-eabi-ld` (bfd), `ar`, `nm`, `objcopy`, ... |
| GCC       | 15.2.0  | C only, `--with-cpu=cortex-m0plus`, no multilib, no newlib, thread model `single` |

The toolchain targets the **RP2040** (ARM Cortex-M0+).  BradypOS is
freestanding (no libc/newlib) and links user applications as **PIE**
executables that the kernel relocates at load time in a single address
space (see `rom_app.ld` and the `pie_binary` interface in the top-level
`CMakeLists.txt`).  The toolchain configuration matches that code model.

## Quick start

```sh
# Build binutils 2.45 + GCC 15.2.0 and install into ~/bradypos
./toolchain/build-toolchain.sh

# Build different versions into a separate prefix (e.g. for an update):
PREFIX="$HOME/bradypos-next" \
BINUTILS_VERSION=2.47 GCC_VERSION=16.2.0 \
  ./toolchain/build-toolchain.sh
```

Then use the toolchain to build BradypOS:

```sh
export PATH="$HOME/bradypos/bin:$PATH"   # or the prefix you chose
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=arm-gcc.tc -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j6
```

### Configuration via environment variables

| variable | default | meaning |
|----------|---------|---------|
| `BINUTILS_VERSION` | `2.45` | binutils version to build |
| `GCC_VERSION` | `15.2.0` | GCC version to build |
| `TARGET` | `arm-none-eabi` | target triplet |
| `CPU` | `cortex-m0plus` | default target CPU (`--with-cpu`, `-mcpu`) |
| `PREFIX` | `~/bradypos` | installation prefix |
| `SRC_DIR` | `~/src` | where source trees / tarballs live (see below) |
| `BUILD_DIR` | `~/bradypos-build` | out-of-tree build directories |
| `JOBS` | `6` | parallel make jobs |
| `ALLOW_DOWNLOAD` | `1` | set to `0` to forbid downloading sources |
| `BINUTILS_EXTRA_FLAGS` | empty | extra flags appended to the binutils configure |
| `GCC_EXTRA_FLAGS` | empty | extra flags appended to the GCC configure |
| `CC` / `CXX` | system defaults | host compilers (passed through to configure) |

### Sources

For each component the script uses, in order:

1. an existing source directory `$SRC_DIR/<name>-<version>` (used read-only;
   builds happen out-of-tree in `BUILD_DIR`, the source tree is never
   modified),
2. an existing tarball `$SRC_DIR/<name>-<version>.tar.xz` (extracted into
   `SRC_DIR`),
3. a download from `https://ftp.gnu.org/gnu/...` (requires `curl` or `wget`
   and network access; disable with `ALLOW_DOWNLOAD=0`).

### Host requirements

* host C and C++ compilers, `make`, `bison`, `flex`, `makeinfo` (texinfo)
* GMP, MPFR and MPC, either as host development packages **or** as in-tree
  copies inside the GCC source directory (`gmp/`, `mpfr/`, `mpc/`,
  optionally `isl/`) as produced by GCC's `contrib/download_prerequisites`.
  In-tree copies are detected in the *source* directory but compiled inside
  the *build* directory (VPATH build), so the source tree stays untouched.
  If the script extracted the GCC sources itself and no prerequisites are
  available, it runs `contrib/download_prerequisites` automatically.
* **Host C++ standard caveat:** GCC ≤ 15 cannot be built by a host C++
  compiler that defaults to C++20 or later (libcody's `S2C()` only accepts
  pre-C++20 `u8"..."` literals; fixed upstream in GCC 16).  If the script
  detects this situation and `CXX` is not set explicitly, it pins the host
  C++ compiler to `-std=gnu++17` for the GCC build and logs a note.
  Example on a machine whose `g++` defaults to C++20:
  `CXX="g++ -std=gnu++17" ./toolchain/build-toolchain.sh`.

## What the script does

1. fetches the binutils and GCC sources (see above),
2. configures, builds and installs **binutils** into `PREFIX`
   (out-of-tree build in `BUILD_DIR/binutils-$BINUTILS_VERSION`),
3. configures, builds and installs **GCC** into `PREFIX`
   (out-of-tree build in `BUILD_DIR/gcc-$GCC_VERSION`; `PREFIX/bin` is
   prepended to `PATH` so the GCC build uses the just-installed target
   `as`/`ld`),
4. runs a smoke test: compiles and links a freestanding PIE binary with
   the BradypOS code-model flags and inspects it with `readelf`/`size`/
   `objdump`.

## binutils configure flags

The script configures binutils as:

```sh
"$SRC_DIR/binutils-$BINUTILS_VERSION/configure" \
  --prefix="$PREFIX" \
  --target=arm-none-eabi \
  --disable-nls \
  --disable-gdb \
  --disable-gdbserver \
  --disable-sim \
  --disable-gprofng \
  --enable-gold
```

| flag | rationale |
|------|-----------|
| `--prefix=$PREFIX` | installation prefix |
| `--target=arm-none-eabi` | bare-metal ARM EABI cross tools |
| `--disable-nls` | no message catalogs; the reference prefix has no `share/locale` either |
| `--disable-gdb` | gdb is built separately (see "The broken gdb" below); the gdb installed by the reference binutils build is broken on this machine |
| `--disable-gdbserver` | meaningless for bare-metal `arm-none-eabi` |
| `--disable-sim` | the simulator (`arm-none-eabi-run`) is not used by BradypOS; saves build time.  The reference prefix's sim artifacts (`arm-none-eabi-run`, `libarm-none-eabi-sim.a`) date from an older (2.41) build, i.e. the reference binutils 2.45 build also had sim disabled |
| `--disable-gprofng` | gprofng is a Linux profiler frontend, useless for bare-metal targets and requires libelf |
| `--enable-gold` | build the gold linker plus `dwp` (which lives in `gold/` since binutils 2.45).  gold defaults to `no` in binutils 2.45, but the reference prefix contains `arm-none-eabi-ld.gold` and `arm-none-eabi-dwp`, so the reference build enabled it.  BradypOS itself links with the bfd `ld` |

Everything else is left at upstream defaults (gprof, bfd ld, etc.).

### What the reference binutils 2.45 was configured with (evidence)

No build tree or `config.log` of the original build survives, so the exact
original flags cannot be recovered directly.  The following evidence was
collected from the installed prefix `~/bradypos` (file timestamps show the
binutils 2.45 install happened on 2025-12-13, after the GCC 15.2.0 install
on 2025-12-08):

* `--prefix=/home/tibbe/bradypos --target=arm-none-eabi` — certain.
* **NLS disabled** — no `share/locale` in the prefix → `--disable-nls`.
* **sim disabled** — `bin/arm-none-eabi-run` and `lib/libarm-none-eabi-sim.a`
  are dated 2024-09-28 (an older binutils 2.41 build), not 2025-12-13.
* **gold enabled** — `bin/arm-none-eabi-ld.gold` and `bin/arm-none-eabi-dwp`
  are dated 2025-12-13; in binutils 2.45 gold defaults to `no` and `dwp` is
  built by gold → the original build passed `--enable-gold`.
* **gdb enabled (upstream default)** — `bin/arm-none-eabi-gdb` is dated
  2025-12-13 and identifies itself (via strings) as
  `17.0.50.20250727-git`, compiled from `/home/tibbe/src/binutils-2.45`
  (a git checkout of the `binutils-2_45` release tag).
* **gprof enabled, no `--enable-install-libbfd`** — `arm-none-eabi-gprof`
  present; no `libbfd`/`libopcodes` in `prefix/lib`.

So the original was approximately
`configure --prefix=... --target=arm-none-eabi --disable-nls --disable-sim --enable-gold`
with gdb/gprof at their defaults.  This script deliberately deviates in one
respect: `--disable-gdb` (plus `--disable-gdbserver`), because the gdb that
the default-enabled build produces is broken on this machine (see below) and
a working gdb is planned as a separate build.  None of these flags affect
the tools BradypOS actually uses (`as`, `ld.bfd`, `ar`, `nm`, `objcopy`,
`objdump`, `readelf`, `size`, `strip`, `ranlib`).

### The broken gdb in `~/bradypos`

`~/bradypos/bin/arm-none-eabi-gdb` fails with:

```
error while loading shared libraries: libpython3.13.so.1.0: cannot open shared object file
```

It was built from `/home/tibbe/src/binutils-2.45` (bundled gdb
`17.0.50.20250727-git`) with Python support, linked against the then-current
system `libpython3.13`.  The host has since upgraded to Python 3.14 (only
`libpython3.14` exists now), so gdb cannot start.  Lesson for any future gdb
build: use `--without-python`, or build against the current host Python dev
files and expect breakage on the next host Python upgrade.

`/home/tibbe/src/binutils` is a separate, newer binutils-gdb git checkout
(`gdb-18-branchpoint-632`, `gdb/version.in` = `19.0.50`) — it is **not** the
source of the installed gdb; it was presumably checked out for a future gdb
build.

## GCC configure flags

The script configures GCC with **exactly** the flags of the reference
toolchain, extracted from the `Configured with:` line of
`arm-none-eabi-gcc -v` and parameterized by `PREFIX`/`TARGET`/`CPU`:

```sh
"$SRC_DIR/gcc-$GCC_VERSION/configure" \
  --prefix="$PREFIX" \
  --target=arm-none-eabi \
  --with-cpu=cortex-m0plus \
  --disable-multilib \
  --disable-nls \
  --without-headers \
  --disable-libssp \
  --enable-languages=c \
  'CFLAGS_FOR_TARGET=-mcpu=cortex-m0plus -mthumb -fvisibility=hidden -ffreestanding -fPIE -msingle-pic-base -mno-pic-data-is-text-relative -fomit-frame-pointer'
```

(The reference `gcc -v` output also shows earlier reconfigures of the same
build tree that tried `--with-newlib` and `--with-abi=aapcs --with-float=soft`;
those were dropped in the final configuration reproduced here.)

| flag | rationale |
|------|-----------|
| `--prefix=$PREFIX` | installation prefix |
| `--target=arm-none-eabi` | bare-metal ARM EABI target, no OS ABI |
| `--with-cpu=cortex-m0plus` | default CPU for target code: the RP2040 is a Cortex-M0+.  Makes `-mcpu=cortex-m0plus` the default (BradypOS also passes it explicitly via `cmake/platform/rp2040/Init.cmake`) |
| `--disable-multilib` | build only one libgcc variant.  Multilib would build libgcc for many ARM CPU/ISA/float-ABI combinations; BradypOS only ever targets cortex-m0plus, so the other variants would be dead weight (build time and disk) |
| `--disable-nls` | no Native Language Support message catalogs |
| `--without-headers` | do not require target C library headers — there is no newlib/libc for this target; BradypOS is freestanding and provides its own environment |
| `--disable-libssp` | do not build the stack-smashing protector library (needs libc support that does not exist here) |
| `--enable-languages=c` | build only the C compiler (BradypOS is C + assembly) |
| `CFLAGS_FOR_TARGET=...` | flags used when compiling **target libraries** (libgcc).  They make libgcc use exactly the same code model as BradypOS itself (see below) |

`CFLAGS_FOR_TARGET` mirrors the `pie_binary` interface compile options in
the top-level `CMakeLists.txt`, so that libgcc is built with the same code
model as the OS and its applications:

| flag | meaning |
|------|---------|
| `-mcpu=cortex-m0plus -mthumb` | Cortex-M0+ only implements Thumb; matches `--with-cpu` and the BradypOS platform flags |
| `-ffreestanding` | freestanding environment, no hosted-libc assumptions |
| `-fPIE` | position-independent code: BradypOS links apps as PIE (`rom_app.ld` emits `PT_DYNAMIC`, `.interp`, `.got`, `.rel.dyn`) and the kernel relocates them at load time in the single address space |
| `-msingle-pic-base` | use a single PIC base register (r9) for GOT accesses; there is no dynamic linker to set up multiple base registers |
| `-mno-pic-data-is-text-relative` | do not assume data lies at a fixed offset from text; `rom_app.ld` places read-only and read-write data in separate `PT_LOAD` segments |
| `-fvisibility=hidden` | match the `pie_binary` link interface (`-fvisibility=hidden`): symbols are hidden by default, avoiding PLT/dynamic-symbol overhead in the single-address-space OS |
| `-fomit-frame-pointer` | match BradypOS compile flags; Cortex-M0+ has few registers |

Note: `CFLAGS_FOR_TARGET` affects target-library builds (libgcc), not the
default flags for user compilations; user-facing defaults come from
`--with-cpu` plus the flags BradypOS passes explicitly.  The resulting
thread model is `single` (no `--enable-threads`; bare-metal target without
thread support), matching the reference toolchain.

## Validation: reproducing the reference toolchain

Validated on 2026-12-20 on the development machine (8 cores, 31 GB RAM,
host GCC 16.2.0).  The script was run as:

```sh
PREFIX="$PWD/.toolchain-repro" BUILD_DIR="$PWD/.toolchain-build" \
SRC_DIR=/home/tibbe/src JOBS=6 ./toolchain/build-toolchain.sh
```

using the existing source trees `/home/tibbe/src/binutils-2.45` (git
checkout of tag `binutils-2_45`) and `/home/tibbe/src/gcc-15.2.0` (git
checkout of tag `releases/gcc-15.2.0`, with in-tree gmp/mpfr/mpc/isl).
The source trees were used read-only; all builds happened out-of-tree.

* **Result: exit 0, total wall time 13 min 12 s** (binutils ~2.5 min
  including gold, GCC ~10.7 min) with `-j6`.  The built-in smoke test
  (compile + link a freestanding PIE binary, inspect with
  readelf/size/objdump) passed.
* **Host-compiler caveat hit and handled automatically:** the host `g++`
  (16.2.0) defaults to C++20, which breaks GCC 15.2.0's libcody
  (`S2C(const char8_t[N])` — fixed upstream in GCC 16).  The script
  detected this and pinned `CXX="c++ -std=gnu++17"` for the GCC build
  (see "Host requirements" above).  Without this the build fails in
  libcody within the first minute.
* **GCC identity:** the reproduced `arm-none-eabi-gcc -v` reports
  `gcc version 15.2.0`, `Thread model: single`,
  `Supported LTO compression algorithms: zlib zstd`, and a
  `Configured with:` line **identical to the reference toolchain's final
  configuration** (modulo the prefix path):

  ```
  /home/tibbe/src/gcc-15.2.0/configure --prefix=$PREFIX --target=arm-none-eabi \
    --with-cpu=cortex-m0plus --disable-multilib --disable-nls --without-headers \
    --disable-libssp --enable-languages=c \
    'CFLAGS_FOR_TARGET=-mcpu=cortex-m0plus -mthumb -fvisibility=hidden -ffreestanding -fPIE -msingle-pic-base -mno-pic-data-is-text-relative -fomit-frame-pointer'
  ```

  (The reference `gcc -v` additionally shows older `: (reconfigured)`
  entries — the history of previous configure runs in the same build
  tree; its final entry is the line above.)
* **binutils identity:** all reproduced binutils tools report
  `GNU Binutils 2.45`, same as the reference.  The reproduced prefix
  contains the same binutils tool set as the reference prefix except the
  deliberately disabled gdb/gdbserver/gstack and `run` (sim);
  `arm-none-eabi-ld.gold` (gold 1.16) and `arm-none-eabi-dwp` are present
  via `--enable-gold`, matching the reference prefix.
* **BradypOS builds:** BradypOS was built successfully with *both*
  toolchains (Debug build,
  `cmake -S . -B build-<x> -DCMAKE_TOOLCHAIN_FILE=arm-gcc.tc -DCMAKE_BUILD_TYPE=Debug && cmake --build build-<x> -j6`,
  each well under a minute):
  * reference: `/home/tibbe/bradypos/bin/arm-none-eabi-gcc`
  * reproduced: `.toolchain-repro/bin/arm-none-eabi-gcc`

  **The resulting `dist/bradypos.bin` is byte-identical between the two
  builds** (102400 bytes, sha256
  `36b592a98c752f0f8b866737096ca40280651dfeada70d722c03f1440a0ef8a2`).
  All intermediate artifacts match too: `boot.bin`, `root.romfs` and
  every stripped rootfs binary (`sbin/kern`, `sbin/root`, `bin/shterm`,
  `bin/bsh`, `bin/pl011`) are byte-identical, and all ELF text/data/bss
  sizes are equal (e.g. `kern`: 21754 + 2252 + 2768).
* **Build-order note:** the reference prefix's file timestamps show GCC
  15.2.0 was installed on 2025-12-08 and the binutils 2.45 tools on
  2025-12-13 (the sim/`run` artifacts date from a 2024 binutils 2.41
  build), so the reference GCC was probably built with an older binutils
  in `PATH`.  The reproduction installs binutils 2.45 first and builds
  GCC against it — the BradypOS image is byte-identical either way.
* **Disk usage:** build trees 3.4 GB (deleted after validation),
  reproduced prefix 1.3 GB (kept, gitignored), BradypOS build dirs
  ~4 MB each (deleted).  The reference prefix `/home/tibbe/bradypos` is
  3.1 GB (it also contains GCC 14.1.0 leftovers, gdb, sim and openocd).
  A benign `install-info` warning about a missing `libquadmath.info`
  appears during `make install` of GCC; the reference prefix has no
  `libquadmath.info` either.

## History / superseded approaches

* `~/src/bradypos-toolchain` (July 2024): a Makefile driving **in-tree**
  builds of binutils 2.41 + GCC 14.1.0 with `DESTDIR` installs; the git repo
  has no commits and the per-directory Makefiles are lost.  Superseded by
  this script (out-of-tree builds, direct install into `PREFIX`).
* `toolchain/` in the `~/src/BradypOS` checkout (May 2024, an untracked
  nested git repo): Debian packaging via a docker "debbuilder" for
  binutils 2.42 + GCC 13.2.0.  Obsolete; left untouched there.  The
  `toolchain/` directory in *this* repository now contains the new script.
* CI (`.github/workflows/build-arm-none-eabi.yaml`) builds BradypOS inside a
  container that uses Debian's `gcc-arm-none-eabi` package — unrelated to
  this custom toolchain.

## Notes for the follow-up task (toolchain update)

* Build into a **new** prefix (e.g. `PREFIX=~/bradypos-next`) and validate
  before replacing `~/bradypos`.
* **gdb**: build it separately (e.g. from a binutils-gdb release or the
  `~/src/binutils` checkout) with `--without-python` or against the current
  host Python dev files — see "The broken gdb" above.
* **GCC 16.2.0**: the host's default compiler is already GCC 16.2.0; the
  libcody/C++20 host issue described above is fixed in GCC 16, so no
  `CXX` workaround should be needed.  Check `https://ftp.gnu.org/gnu/gcc/`
  for the release tarball.
* **newlib**: there is a `~/src/newlib-4.3.0.20230120` tree and an
  `add-newlib` branch.  If newlib is added, GCC needs `--with-newlib` and
  the header situation changes (`--without-headers` may be dropped);
  the reference `gcc -v` history shows `--with-newlib` was tried and
  dropped for the current toolchain.
