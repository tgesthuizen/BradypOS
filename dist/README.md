# dist

This folder contains the distribution specs and build glue for BradypOS
flash images.

Image **content** is described by YAML specs and assembled by
`tools/mkdist.py`; CMake only compiles the components and emits
`build/dist/manifest.json` describing what was built (component ELFs,
output names, romfs directories, init modes from the targets'
`INIT_TASK` properties, tool paths, the kernel's `THREAD_MAX_COUNT`).
This allows many different distribution images to be stamped from ONE
cmake build.

Files:

- `default.yaml` -- the default distribution (kernel + init in `/sbin`,
  `shterm`/`bsh`/`pl011` in `/bin`, `bsh` and `pl011` spawned via
  `/etc/inittab`, `/etc/version` + `/etc/motd.txt`). The `image` target
  assembles it into `build/dist/bradypos.bin`.
- `version.in` -- `/etc/version` template (configured by CMake).
- `motd.txt` -- `/etc/motd.txt`.
- `CMakeLists.txt` -- emits `build/dist/manifest.json` and runs
  `tools/mkdist.py` for the default image.

Test distribution specs live in `tests/dist/` (`itest.yaml`,
`payload.yaml`); `tests/run-integration-tests.sh` stamps them from a
single shared build.

Usage:

```sh
python3 tools/mkdist.py --build build --spec dist/default.yaml -o out.bin [--hex]
```

See the `tools/mkdist.py` docstring for the full spec format:
`components` (sbin/bin lists), `init` (inittab entries; modes default to
the components' `INIT_TASK` properties), `etc` (version/motd/extra
files), `alignments` (genromfs `-A` flags), `base:` inheritance (maps
merge, lists replace), `--only-suite` single-suite stamping, and the
validations (15-character romfs name limit, unknown/duplicate
components, inittab thread budget vs `THREAD_MAX_COUNT`).

Note: genromfs packs files in `readdir()` order, so mkdist stages the
rootfs inside the build directory to keep images byte-reproducible with
the legacy in-build rootfs on hash-ordered filesystems (ext4).
