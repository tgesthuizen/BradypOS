# GDB Python script: fully automated debug symbol loading for BradypOS.
#
# Usage:
#   arm-none-eabi-gdb -x tools/gdb-autoload.py
#   (gdb) target remote localhost:3333
#   (gdb) autolaunch [build-dir]
#
# What it does:
#   1. Auto-detects the build directory (or takes one as argument)
#   2. Breaks at the bootloader's gdb_intercept_elf_positions_here
#   3. Loads kernel + root symbols via the elf-sniffer
#   4. Sets a breakpoint on load_elf_file() -- every program root loads
#      (pl011, bsh, spi, sdcard, sdinfo, ...) triggers it
#   5. On each load_elf_file call, reads the libelf_state* from r1 and
#      the romfs path from the caller frame, waits for the load to
#      finish, then automatically runs add-symbol-file-for-pie.
#
# No source modifications required. Works with any build directory.

import gdb
import os
import re

# ----------------------------------------------------------------?
# Build directory detection
# ----------------------------------------------------------------?

def find_build_dir(explicit=None):
    """Find the CMake build directory containing kern/kern."""
    if explicit:
        candidates = [explicit]
    else:
        repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        candidates = []
        for name in sorted(os.listdir(repo)):
            if name.startswith('build'):
                p = os.path.join(repo, name)
                if os.path.isdir(p):
                    candidates.append(p)
    for d in candidates:
        if os.path.isfile(os.path.join(d, 'kern', 'kern')):
            return d
    raise RuntimeError("No build directory with kern/kern found. "
                       "Pass one explicitly: autolaunch <build-dir>")


def find_elf_for_path(build_dir, romfs_path):
    """Map a romfs path (e.g. 'bin/sdinfo') to an ELF file in the build.

    Searches the build tree for an executable file whose basename
    matches the romfs path's basename."""
    basename = romfs_path.rstrip('/').split('/')[-1]
    # Known special cases
    if basename == 'kern':
        p = os.path.join(build_dir, 'kern', 'kern')
        return p if os.path.isfile(p) else None
    if basename == 'root':
        p = os.path.join(build_dir, 'usr', 'root', 'root')
        return p if os.path.isfile(p) else None
    # Search usr/, tests/, and top-level build dirs for the basename
    for root_dir in ('usr', 'tests', ''):
        base = os.path.join(build_dir, root_dir) if root_dir else build_dir
        if not os.path.isdir(base):
            continue
        for dirpath, _dirnames, filenames in os.walk(base):
            if basename in filenames:
                p = os.path.join(dirpath, basename)
                # Skip .o files, cmake dirs
                if '/CMakeFiles/' in p:
                    continue
                return p
    return None


# ----------------------------------------------------------------?
# Breakpoint: load_elf_file() -- fires for every program load
# ----------------------------------------------------------------?

class LoadElfBreakpoint(gdb.Breakpoint):
    """Break on load_elf_file(); auto-load symbols when the load finishes."""

    def __init__(self, build_dir):
        super(LoadElfBreakpoint, self).__init__("load_elf_file",
                                                 gdb.BP_BREAKPOINT,
                                                 internal=True)
        self.build_dir = build_dir
        self.silent = True

    def stop(self):
        # r1 = second argument = struct libelf_state *state
        try:
            state_ptr = int(gdb.parse_and_eval("$r1"))
        except gdb.error:
            return False
        if state_ptr == 0:
            return False

        # Determine the romfs path from the caller frame (load_executable's
        # second argument, or the bootloader's context for kern/root).
        romfs_path = self._caller_path()

        # Set a finish-breakpoint to run when load_elf_file returns,
        # at which point `state` is fully populated.
        LoadElfFinishBreakpoint(self.build_dir, state_ptr, romfs_path)
        return False  # never stop, always auto-continue

    def _caller_path(self):
        """Best-effort: read the romfs path from the caller frame."""
        try:
            frame = gdb.selected_frame().older()
            if frame is None:
                return None
            # load_executable(elf_base, path, privileged): path is arg 2.
            # Try to read it by name first (Debug builds have symbols).
            try:
                val = frame.read_var('path')
                if val.type.code == gdb.TYPE_CODE_PTR:
                    return val.string()
            except (gdb.error, ValueError):
                pass
            # Fall back: name of the caller function
            return frame.name()
        except gdb.error:
            return None


class LoadElfFinishBreakpoint(gdb.FinishBreakpoint):
    """Runs when load_elf_file() returns; loads symbols for the program."""

    def __init__(self, build_dir, state_ptr, romfs_path):
        super(LoadElfFinishBreakpoint, self).__init__(internal=True)
        self.build_dir = build_dir
        self.state_ptr = state_ptr
        self.romfs_path = romfs_path
        self.silent = True

    def stop(self):
        try:
            self._load_symbols()
        except Exception as e:
            gdb.write("autoload: symbol load failed: %s\n" % e,
                      gdb.STDERR)
        return False  # auto-continue

    def _load_symbols(self):
        # Skip kernel and root -- already loaded by the intercept hook.
        if self.romfs_path and ('kern' in self.romfs_path or
                                 'root' in self.romfs_path):
            return
        if self.romfs_path is None:
            return

        elf_path = find_elf_for_path(self.build_dir, self.romfs_path)
        if elf_path is None:
            gdb.write("autoload: no ELF found for '%s'\n" % self.romfs_path)
            return

        # Construct the add-symbol-file-for-pie call. The elf-sniffer
        # expects a struct libelf_state value, so dereference the pointer.
        gdb.write("autoload: %s -> %s\n" % (self.romfs_path, elf_path))
        cmd = ("add-symbol-file-for-pie %s *(struct libelf_state *)0x%08x"
               % (elf_path, self.state_ptr))
        gdb.execute(cmd, from_tty=False)


# ----------------------------------------------------------------?
# Breakpoint: bootloader intercept -- loads kernel + root symbols
# ----------------------------------------------------------------?

class InterceptBreakpoint(gdb.Breakpoint):
    """Break at gdb_intercept_elf_positions_here; load kern+root symbols."""

    def __init__(self, build_dir):
        super(InterceptBreakpoint, self).__init__(
            "gdb_intercept_elf_positions_here", gdb.BP_BREAKPOINT,
            internal=True)
        self.build_dir = build_dir
        self.silent = True

    def stop(self):
        kern = os.path.join(self.build_dir, 'kern', 'kern')
        root = os.path.join(self.build_dir, 'usr', 'root', 'root')
        try:
            gdb.execute("add-symbol-file-for-pie %s kern_state" % kern,
                        from_tty=False)
            gdb.write("autoload: kernel symbols loaded\n")
        except Exception as e:
            gdb.write("autoload: kernel symbols failed: %s\n" % e,
                      gdb.STDERR)
        try:
            gdb.execute("add-symbol-file-for-pie %s root_state" % root,
                        from_tty=False)
            gdb.write("autoload: root symbols loaded\n")
        except Exception as e:
            gdb.write("autoload: root symbols failed: %s\n" % e,
                      gdb.STDERR)

        # Now that root symbols are loaded, hook load_elf_file for
        # all subsequent userspace program loads.
        LoadElfBreakpoint(self.build_dir)
        gdb.write("autoload: watching load_elf_file for userspace programs\n")
        return False  # auto-continue


# ----------------------------------------------------------------?
# Top-level command
# ----------------------------------------------------------------?

class AutoLaunch(gdb.Command):
    """autolaunch [build-dir] -- reset, load all debug symbols automatically.

    Breaks at the bootloader intercept to load kernel+root symbols,
    then hooks load_elf_file() to auto-load symbols for every
    userspace program as root loads it."""

    def __init__(self):
        super(AutoLaunch, self).__init__("autolaunch", gdb.COMMAND_USER)

    def invoke(self, arg, from_tty):
        argv = gdb.string_to_argv(arg)
        build_dir = find_build_dir(argv[0] if argv else None)
        gdb.write("autoload: build directory: %s\n" % build_dir)

        # Load the elf-sniffer if not already loaded
        repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        sniffer = os.path.join(repo, 'lib', 'elf', 'elf-sniffer.py')
        if not os.path.isfile(sniffer):
            raise RuntimeError("elf-sniffer not found at %s" % sniffer)
        gdb.execute("source %s" % sniffer, from_tty=False)

        # Load bootloader symbols and set the intercept breakpoint
        boot_elf = os.path.join(build_dir, 'boot', 'boot.elf')
        if not os.path.isfile(boot_elf):
            # Try without .elf extension
            boot_elf = os.path.join(build_dir, 'boot', 'boot')
        gdb.execute("file %s" % boot_elf, from_tty=False)

        InterceptBreakpoint(build_dir)

        # Reset and run -- the intercept breakpoint fires during boot,
        # loads kern+root symbols, hooks load_elf_file, and continues.
        gdb.execute("monitor reset init", from_tty=False)
        gdb.execute("continue", from_tty=False)


AutoLaunch()
gdb.write("autoload: ready. Connect target, then run: autolaunch [build-dir]\n")
