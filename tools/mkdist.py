#!/usr/bin/env python3
"""mkdist -- assemble a BradypOS distribution flash image from a YAML spec.

Reads the build manifest (build/dist/manifest.json, emitted by the CMake
build) and a YAML distribution spec, stages a romfs root filesystem in a
temporary directory, copies + strips (objcopy -S) the selected binaries,
generates /etc/inittab, /etc/version, /etc/motd.txt and any extra /etc
files, runs genromfs and concatenates bootloader + romfs into a flash
image (a Python port of the retired dist/create_image.sh).

Usage:
    mkdist.py --build DIR --spec FILE [-o OUT] [--hex]
              [--only-suite NAME] [--emit-suite-manifest FILE]

Spec format (YAML), all keys optional except where noted:

    base: other-spec.yaml     # inheritance, see "Inheritance" below
    volume: bradypos          # genromfs -V volume name (default: bradypos)
    alignments:               # genromfs -A flags, passed in order
      - "512,/sbin/*"
      - "512,/bin/*"
    components:               # romfs binaries, by manifest component name
      sbin: [kern, root]      #   (required: at least one list)
      bin: [shterm, bsh, pl011]
      libexec/tests: [itest_thread, ...]  # auto-discovered test suites
    init:                     # /etc/inittab entries, in order; written as
      - bsh                   #   "<mode>:/<dir>/<output_name>". A plain
      - pl011                 #   string takes the mode from the component's
      # - {prog: bsh, mode: spawn, children: 1}   # INIT_TASK property in the
                              #   manifest; the map form overrides it.
                              #   `children` is the estimated peak number of
                              #   concurrent child threads (default 0), used
                              #   only for the thread-budget check.
    suites: [itest_thread, ...]   # components treated as test suites by
                                  # --only-suite (must be bin components)
    etc:
      version: true           # /etc/version  <- configured version file
      motd: true              # /etc/motd.txt <- dist/motd.txt
      extra:                  # arbitrary additional /etc files:
        issue: issue.txt      #   dest name -> source path (relative to
                              #   this spec file)
    system_threads: 4         # override the base-system thread count used
                              # for the thread-budget check (default 4:
                              # kernel main + kernel idle + root main +
                              # root romfs server)

Inheritance: `base` names another spec, resolved relative to the
including file (chains allowed, cycles are an error). Maps merge
recursively (child keys win); lists REPLACE the parent list entirely;
scalars replace. This lets a test spec inherit the default etc files and
sbin components while replacing the bin and init lists.

Validations (all errors are fatal with a clear message):
  * romfs file names longer than 15 characters (the romfs driver reads
    char name[16]; longer names are silently skipped at boot)
  * unknown components (not compiled into this build), duplicate
    components, spec directory contradicting the manifest directory
  * init entries referencing components outside the spec's component lists
    or without an init mode
  * inittab thread-budget estimate vs THREAD_MAX_COUNT from the manifest:
    system_threads + sum(1 + children per init entry) must not exceed it
  * missing input files (component ELFs, version file, motd, extra files,
    boot ELF, manifest)

--only-suite NAME stamps a single-suite image from the same build: all
suites listed in the spec's `suites:` key except NAME are dropped from the
bin and init lists (non-suite entries such as bsh/pl011 are kept), so a
kernel hang in one suite cannot mask the others. NAME must be one of the
spec's suites.

--emit-suite-manifest FILE writes the suites contained in the stamped
image (one per line), for the host-side emulator runner
(tests/emulator/run-integration-tests.ts).

--hex additionally emits an Intel HEX image (objcopy -I binary -O ihex
-B arm --change-addresses 0x10000000) next to OUT (.bin -> .hex).

Setting MKDIST_KEEP_STAGE=1 in the environment keeps the temporary
staging directory (with the generated rootfs) for debugging instead of
deleting it.

Note on byte-identical images: genromfs packs files in readdir() order.
On hash-ordered filesystems (ext4) that order depends only on the file
names, but on creation-ordered filesystems (tmpfs) it depends on
creation order. mkdist therefore stages the rootfs in a temporary
directory INSIDE the build directory -- the same filesystem the legacy
in-build rootfs (build/dist/rootfs) used -- and creates entries in the
legacy order (etc/version, /sbin, /bin, etc/inittab, etc/motd.txt).
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

try:
    import yaml
except ImportError:
    sys.stderr.write("mkdist: error: PyYAML is required (install it with "
                     "'apt-get install python3-yaml' or 'pip install "
                     "pyyaml')\n")
    sys.exit(2)

ROMFS_NAME_MAX = 15      # romfs_file_info reads char name[16]
FLASH_BASE = 0x10000000
ROMFS_SECTOR = 1024      # create_image.sh used bs=1024
DEFAULT_VOLUME = "bradypos"
# Base-system threads always alive before any inittab spawn: kernel main,
# kernel idle (kern/systhread.c), root main and root's romfs server thread
# (usr/root/romfs_server.c). Overridable per spec via `system_threads`.
DEFAULT_SYSTEM_THREADS = 4


class SpecError(Exception):
    """A spec or manifest validation error (exit code 2)."""


def fail(msg):
    raise SpecError(msg)


# --- spec loading -----------------------------------------------------------


def _merge(parent, child):
    """Merge child spec onto parent: maps merge recursively, lists and
    scalars replace."""
    merged = dict(parent)
    for key, value in child.items():
        if (key in merged and isinstance(merged[key], dict)
                and isinstance(value, dict)):
            merged[key] = _merge(merged[key], value)
        else:
            merged[key] = value
    return merged


def load_spec(path, _chain=()):
    path = os.path.abspath(path)
    if path in _chain:
        fail("spec inheritance cycle: " + " -> ".join(_chain + (path,)))
    if not os.path.isfile(path):
        fail(f"spec file not found: {path}")
    try:
        with open(path) as f:
            data = yaml.safe_load(f)
    except yaml.YAMLError as e:
        fail(f"invalid YAML in {path}: {e}")
    if data is None:
        data = {}
    if not isinstance(data, dict):
        fail(f"spec {path} must be a YAML mapping, got {type(data).__name__}")
    data = dict(data)
    base = data.pop("base", None)
    if base is not None:
        if not isinstance(base, str):
            fail(f"spec {path}: 'base' must be a file name string")
        parent = load_spec(os.path.join(os.path.dirname(path), base),
                           _chain + (path,))
        data = _merge(parent, data)
    data["__spec_dir__"] = os.path.dirname(path)
    return data


# --- validation / resolution -------------------------------------------------


def check_logical_name(name, what):
    """Validation for logical (manifest) names, which are not romfs file
    names and therefore not subject to the 15-character romfs limit."""
    if not isinstance(name, str) or not name:
        fail(f"{what} must be a non-empty string, got {name!r}")
    if "/" in name:
        fail(f"{what} '{name}' must not contain '/'")


def check_romfs_name(name, what):
    """Validation for names that end up as romfs file names."""
    check_logical_name(name, what)
    if len(name) > ROMFS_NAME_MAX:
        fail(f"{what} '{name}' is {len(name)} characters; romfs file names "
             f"are limited to {ROMFS_NAME_MAX} (the romfs driver reads "
             f"char name[16] and silently skips longer names at boot)")


def resolve_components(spec, manifest):
    """Return the ordered list of (name, dir, component-info) the spec
    selects, after validation."""
    components = spec.get("components")
    if not isinstance(components, dict):
        fail("spec has no 'components' mapping (with 'sbin'/'bin'/"
             "'libexec/tests' lists)")
    manifest_components = manifest.get("components") or {}
    selected = []
    seen = set()
    for directory in ("sbin", "bin", "libexec/tests"):
        names = components.get(directory)
        if names is None:
            continue
        if not isinstance(names, list):
            fail(f"spec 'components.{directory}' must be a list")
        for name in names:
            check_logical_name(name, f"component name in components.{directory}")
            if name in seen:
                fail(f"duplicate component '{name}' in spec")
            seen.add(name)
            info = manifest_components.get(name)
            if info is None:
                fail(f"unknown component '{name}': not in the build "
                     f"manifest ({manifest.get('__manifest_path__')}). Is "
                     f"it compiled in this build? Available components: "
                     f"{', '.join(sorted(manifest_components)) or '(none)'}")
            if info.get("dir") != directory:
                fail(f"component '{name}' is registered in /"
                     f"{info.get('dir')} by the build, but the spec places "
                     f"it in /{directory}")
            selected.append((name, directory, info))
    if not selected:
        fail("spec selects no components")
    return selected


def resolve_init(spec, manifest, component_dirs):
    """Return the ordered list of init entries as dicts
    {prog, mode, output_name, children, dir}.

    component_dirs maps component name -> romfs directory."""
    entries = spec.get("init")
    if entries is None:
        return []
    if not isinstance(entries, list):
        fail("spec 'init' must be a list")
    manifest_components = manifest.get("components") or {}
    resolved = []
    for entry in entries:
        children = 0
        if isinstance(entry, str):
            prog, mode = entry, None
        elif isinstance(entry, dict):
            prog = entry.get("prog")
            mode = entry.get("mode")
            children = entry.get("children", 0)
            if not isinstance(children, int) or children < 0:
                fail(f"init entry for '{prog}': 'children' must be a "
                     f"non-negative integer, got {children!r}")
            unknown_keys = set(entry) - {"prog", "mode", "children"}
            if unknown_keys:
                fail(f"init entry for '{prog}': unknown keys "
                     f"{sorted(unknown_keys)}")
        else:
            fail(f"init entries must be strings or mappings, got "
                 f"{entry!r}")
        check_logical_name(prog, "init entry prog")
        if prog not in component_dirs:
            fail(f"init entry '{prog}' is not in the spec's components "
                 f"(inittab lines are '<mode>:/<dir>/<output_name>')")
        if mode is None:
            mode = manifest_components[prog].get("init")
            if mode is None:
                fail(f"init entry '{prog}' has no 'mode' and the component "
                     f"has no INIT_TASK property in this build")
        if not isinstance(mode, str) or not mode:
            fail(f"init entry '{prog}': 'mode' must be a non-empty string")
        resolved.append({
            "prog": prog,
            "mode": mode,
            "output_name": manifest_components[prog]["output_name"],
            "children": children,
            "dir": component_dirs[prog],
        })
    return resolved


def check_thread_budget(spec, manifest, init_entries):
    budget = manifest.get("thread_max_count")
    if not isinstance(budget, int):
        fail("manifest has no integer 'thread_max_count'")
    system = spec.get("system_threads", DEFAULT_SYSTEM_THREADS)
    if not isinstance(system, int) or system < 0:
        fail(f"spec 'system_threads' must be a non-negative integer, got "
             f"{system!r}")
    estimate = system + sum(1 + e["children"] for e in init_entries)
    if estimate > budget:
        detail = ", ".join(
            f"{e['prog']}={1 + e['children']}" for e in init_entries)
        fail(f"inittab thread budget exceeded: estimated {estimate} "
             f"threads ({system} system + {detail}) > THREAD_MAX_COUNT "
             f"{budget} from the manifest. Drop init entries, reduce "
             f"'children' estimates, or raise the kernel's "
             f"THREAD_MAX_COUNT (kern/thread.c)")
    return estimate


def _suite_component_names(spec):
    """Return all component names that can be suites (bin + libexec/tests).
    """
    components = spec.get("components") or {}
    names = []
    for directory in ("bin", "libexec/tests"):
        names.extend(components.get(directory) or [])
    return names


def check_suites(spec):
    """Every declared suite must be a component of the (unfiltered) spec,
    in either bin or libexec/tests."""
    suites = spec.get("suites") or []
    if not isinstance(suites, list):
        fail("spec 'suites' must be a list")
    available = _suite_component_names(spec)
    for suite in suites:
        if suite not in available:
            fail(f"spec suite '{suite}' is not in components.bin or "
                 f"components.libexec/tests")


def apply_only_suite(spec, only_suite):
    """Filter the spec's component/init lists down to a single suite
    (plus all non-suite entries). Returns the modified spec (a copy)."""
    suites = spec.get("suites")
    if not suites:
        fail("--only-suite requires the spec to declare a 'suites:' list")
    if not isinstance(suites, list):
        fail("spec 'suites' must be a list")
    if only_suite not in suites:
        fail(f"unknown suite '{only_suite}'; spec suites: "
             f"{', '.join(str(s) for s in suites)}")
    spec = dict(spec)
    components = dict(spec.get("components") or {})
    for directory in ("bin", "libexec/tests"):
        lst = components.get(directory) or []
        components[directory] = [n for n in lst
                                 if n not in suites or n == only_suite]
    spec["components"] = components
    init = spec.get("init") or []
    kept = []
    for entry in init:
        prog = entry if isinstance(entry, str) else entry.get("prog")
        if prog not in suites or prog == only_suite:
            kept.append(entry)
    spec["init"] = kept
    return spec


def included_suites(spec, component_names):
    """Suites of the spec present in the (possibly filtered) component
    lists, in order."""
    suites = spec.get("suites") or []
    return [n for n in component_names if n in suites]


# --- image assembly -----------------------------------------------------------


def run(cmd):
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        fail(f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
             f"{proc.stderr.strip()}")
    return proc.stdout


def find_romfs_start(objdump, boot_elf):
    """Port of create_image.sh's objdump -x | grep __romfs_start parsing."""
    out = run([objdump, "-x", boot_elf])
    for line in out.splitlines():
        if "__romfs_start" in line:
            token = line.split()[0]
            try:
                return int(token, 16)
            except ValueError:
                break
    fail(f"could not find '__romfs_start' in 'objdump -x {boot_elf}' "
         f"output; cannot locate the romfs in the flash image")


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Assemble a BradypOS distribution flash image from a "
                    "YAML spec (see the module docstring for the format).")
    parser.add_argument("--build", required=True,
                        help="cmake build directory (reads "
                             "<build>/dist/manifest.json)")
    parser.add_argument("--spec", required=True, help="YAML distribution spec")
    parser.add_argument("-o", "--output", default=None,
                        help="output flash image (default: "
                             "<build>/dist/bradypos.bin)")
    parser.add_argument("--hex", action="store_true",
                        help="also emit an Intel HEX image next to the "
                             "output (.bin -> .hex)")
    parser.add_argument("--only-suite", metavar="NAME", default=None,
                        help="stamp a single-suite image: drop all other "
                             "suites listed in the spec's 'suites:' key")
    parser.add_argument("--emit-suite-manifest", metavar="FILE", default=None,
                        help="write the suites contained in the image (one "
                             "per line) for the emulator runner")
    args = parser.parse_args(argv)

    try:
        return run_mkdist(args)
    except SpecError as e:
        print(f"mkdist: error: {e}", file=sys.stderr)
        return 2


def run_mkdist(args):
    build = os.path.abspath(args.build)
    manifest_path = os.path.join(build, "dist", "manifest.json")
    if not os.path.isfile(manifest_path):
        fail(f"build manifest not found: {manifest_path} (run the cmake "
             f"build first)")
    with open(manifest_path) as f:
        manifest = json.load(f)
    manifest["__manifest_path__"] = manifest_path

    spec = load_spec(args.spec)
    check_suites(spec)
    if args.only_suite:
        spec = apply_only_suite(spec, args.only_suite)

    tools = manifest.get("tools") or {}
    for tool in ("objcopy", "objdump", "genromfs"):
        if not tools.get(tool):
            fail(f"manifest has no path for tool '{tool}'")
    objcopy, objdump, genromfs = (tools["objcopy"], tools["objdump"],
                                  tools["genromfs"])

    selected = resolve_components(spec, manifest)
    component_dirs = {name: directory for name, directory, _ in selected}
    all_component_names = [name for name, _, _ in selected]
    init_entries = resolve_init(spec, manifest, component_dirs)
    estimate = check_thread_budget(spec, manifest, init_entries)

    out_path = (os.path.abspath(args.output) if args.output
                else os.path.join(build, "dist", "bradypos.bin"))

    # --- validate all input files exist before staging -------------------
    for name, _, info in selected:
        check_romfs_name(info["output_name"],
                         f"output name of component '{name}'")
        elf = info.get("elf")
        if not elf or not os.path.isfile(elf):
            fail(f"component '{name}': ELF not found: {elf} (build the "
                 f"target first)")
    boot_elf = manifest.get("boot_elf")
    if not boot_elf or not os.path.isfile(boot_elf):
        fail(f"boot ELF not found: {boot_elf}")
    etc = spec.get("etc") or {}
    if not isinstance(etc, dict):
        fail("spec 'etc' must be a mapping")
    version_file = manifest.get("version_file")
    motd_file = manifest.get("motd_file")
    if etc.get("version"):
        if not version_file or not os.path.isfile(version_file):
            fail(f"/etc/version requested but the configured version file "
                 f"is missing: {version_file}")
    if etc.get("motd"):
        if not motd_file or not os.path.isfile(motd_file):
            fail(f"/etc/motd.txt requested but the motd file is missing: "
                 f"{motd_file}")
    extra = etc.get("extra") or {}
    if not isinstance(extra, dict):
        fail("spec 'etc.extra' must be a mapping of dest name -> source")
    spec_dir = spec["__spec_dir__"]
    extra_files = []
    for dest, src in extra.items():
        check_romfs_name(dest, "etc.extra destination name")
        src_path = os.path.join(spec_dir, src)
        if not os.path.isfile(src_path):
            fail(f"etc.extra source not found: {src_path} (for /etc/{dest})")
        extra_files.append((dest, src_path))

    # --- stage the rootfs --------------------------------------------------
    # Inside the build directory: genromfs packs files in readdir() order,
    # and only on the build filesystem does that order match the legacy
    # in-build rootfs (see the module docstring).
    stage = tempfile.mkdtemp(prefix=".mkdist-", dir=os.path.join(build, "dist"))
    try:
        rootfs = os.path.join(stage, "rootfs")
        os.makedirs(rootfs)
        # Legacy creation order: etc (version first), sbin, bin, then
        # inittab and motd. libexec/tests is created on demand below.
        for directory in ("etc", "sbin", "bin"):
            os.makedirs(os.path.join(rootfs, directory), exist_ok=True)
        os.makedirs(os.path.join(rootfs, "libexec", "tests"), exist_ok=True)

        def place(src, dest):
            shutil.copy(src, dest)
            run([objcopy, "-S", dest])

        if etc.get("version"):
            shutil.copy(version_file, os.path.join(rootfs, "etc", "version"))
        for name, directory, info in selected:
            dest = os.path.join(rootfs, directory, info["output_name"])
            place(info["elf"], dest)
        if "init" in spec:
            inittab = "".join(f"{e['mode']}:/{e['dir']}/{e['output_name']}\n"
                              for e in init_entries)
            with open(os.path.join(rootfs, "etc", "inittab"), "w") as f:
                f.write(inittab)
        # /etc/privileged (issue #52): romfs file names of the components
        # whose CMake target sets PRIVILEGED_MAIN, spawned by root inside
        # its own address space (L4 X.2 p.7 privileged threads). Only
        # written when non-empty so images without privileged programs
        # stay byte-identical.
        manifest_components = manifest.get("components") or {}
        priv_names = [
            info["output_name"]
            for name, _directory, info in selected
            if manifest_components.get(name, {}).get("privileged")
        ]
        if priv_names:
            with open(os.path.join(rootfs, "etc", "privileged"), "w") as f:
                f.write("".join(n + "\n" for n in priv_names))
        if etc.get("motd"):
            shutil.copy(motd_file, os.path.join(rootfs, "etc", "motd.txt"))
        for dest, src_path in extra_files:
            shutil.copy(src_path, os.path.join(rootfs, "etc", dest))

        # --- genromfs ------------------------------------------------------
        romfs_path = os.path.join(stage, "root.romfs")
        cmd = [genromfs, "-V", spec.get("volume", DEFAULT_VOLUME),
               "-d", rootfs, "-f", romfs_path]
        alignments = spec.get("alignments") or []
        if not isinstance(alignments, list):
            fail("spec 'alignments' must be a list")
        for alignment in alignments:
            cmd += ["-A", str(alignment)]
        run(cmd)

        # --- flash image (port of dist/create_image.sh) --------------------
        boot_bin = os.path.join(stage, "boot.bin")
        run([objcopy, "-O", "binary", boot_elf, boot_bin])
        romfs_start = find_romfs_start(objdump, boot_elf)
        fs_offset = (romfs_start - FLASH_BASE) // ROMFS_SECTOR
        if fs_offset < 0:
            fail(f"__romfs_start {hex(romfs_start)} is below the flash base "
                 f"{hex(FLASH_BASE)}")
        os.makedirs(os.path.dirname(out_path), exist_ok=True)
        with open(boot_bin, "rb") as f:
            boot_image = f.read()
        with open(romfs_path, "rb") as f:
            romfs_image = f.read()
        with open(out_path, "wb") as out:
            out.write(boot_image)
            out.seek(fs_offset * ROMFS_SECTOR)
            out.write(romfs_image)

        if args.hex:
            hex_path = (re.sub(r"\.bin$", "", out_path) + ".hex"
                        if out_path.endswith(".bin") else out_path + ".hex")
            run([objcopy, "-I", "binary", "-O", "ihex", "-B", "arm",
                 "--change-addresses", hex(FLASH_BASE), out_path, hex_path])
    finally:
        if os.environ.get("MKDIST_KEEP_STAGE"):
            print(f"mkdist: keeping staging directory {stage}",
                  file=sys.stderr)
        else:
            shutil.rmtree(stage, ignore_errors=True)

    if args.emit_suite_manifest:
        suites = included_suites(spec, all_component_names)
        with open(args.emit_suite_manifest, "w") as f:
            for suite in suites:
                f.write(suite + "\n")

    print(f"mkdist: wrote {out_path} "
          f"({len(selected)} components, {len(init_entries)} init entries, "
          f"estimated {estimate}/{manifest['thread_max_count']} threads)")
    if args.hex:
        print(f"mkdist: wrote {hex_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
