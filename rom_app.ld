/* Copyright (C) 2014-2023 Free Software Foundation, Inc.
   Copyright (C) 2024 Tim Gesthuizen <tim@gesthuizen.net>
   Copying and distribution of this script, with or without modification,
   are permitted in any medium without royalty provided the copyright
   notice and this notice are preserved.  */

OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")
OUTPUT_ARCH(arm)

PHDRS
{
    headers  PT_PHDR PHDRS;
    rox      PT_LOAD FILEHDR PHDRS;
    rw       PT_LOAD;
    dynamic  PT_DYNAMIC;
}

ENTRY(_start)

SECTIONS
{
    . = SIZEOF_HEADERS;
    .interp : { *(.interp) } :rox
    .note.gnu.build-id : { *(.note.gnu.build-id) } :rox
    .hash : { *(.hash) } :rox
    .gnu.hash : { *(.gnu.hash) } :rox
    .dynsym : { *(.dynsym) } :rox
    .dynstr : { *(.dynstr) } :rox
    .rel.dyn : {
      *(.rel.init)
      *(.rel.text .rel.text.* .rel.gnu.linkonce.t.*)
      *(.rel.fini)
      *(.rel.rodata .rel.rodata.* .rel.gnu.linkonce.r.*)
      *(.rel.data.rel.ro .rel.data.rel.ro.* .rel.gnu.linkonce.d.rel.ro.*)
      *(.rel.data .rel.data.* .rel.gnu.linkonce.d.*)
      *(.rel.tdata .rel.tdata.* .rel.gnu.linkonce.td.*)
      *(.rel.tbss .rel.tbss.* .rel.gnu.linkonce.tb.*)
      *(.rel.ctors)
      *(.rel.dtors)
      *(.rel.got)
      *(.rel.preinit_array)
      *(.rel.init_array)
      *(.rel.fini_array)
      *(.rel.bss .rel.bss.* .rel.gnu.linkonce.b.*)
      *(.rel.iplt)
    } :rox
    .rela.dyn : {
      *(.rela.init)
      *(.rela.text .rela.text.* .rela.gnu.linkonce.t.*)
      *(.rela.fini)
      *(.rela.rodata .rela.rodata.* .rela.gnu.linkonce.r.*)
      *(.rela.data .rela.data.* .rela.gnu.linkonce.d.*)
      *(.rela.tdata .rela.tdata.* .rela.gnu.linkonce.td.*)
      *(.rela.tbss .rela.tbss.* .rela.gnu.linkonce.tb.*)
      *(.rela.ctors)
      *(.rela.dtors)
      *(.rela.got)
      *(.rela.bss .rela.bss.* .rela.gnu.linkonce.b.*)
      *(.rela.iplt)
    } :rox
    .rel.plt : {
      *(.rel.plt)
    } :rox
    .rela.plt : {
      *(.rela.plt)
    } :rox

    .text : {
      *(.text)
      *(.text.*)
    } :rox
    .rodata : {
      *(.rodata)
      *(.rodata.*)
    } :rox

    . = ALIGN(CONSTANT(COMMONPAGESIZE));

    .dynamic : {
      *(.dynamic)
    } :rw :dynamic
    .got : {
      __global_offset_table = .;
      *(.got)
      *(.got.*)
    } :rw
    /* Constructor/destructor arrays. They must live in the writable
       segment: root's ELF loader applies R_ARM_RELATIVE relocations by
       writing to the loaded pages, and read-only segments are mapped
       straight from the romfs image (see lib/elf/elf.c). KEEP so that
       --gc-sections does not discard them. newlib's __libc_init_array /
       __libc_fini_array (libc/misc/init.c, fini.c) iterate these via the
       __*_array_start/end symbols; the BradypOS crt0 calls them. */
    .preinit_array : {
      PROVIDE_HIDDEN(__preinit_array_start = .);
      KEEP(*(SORT_BY_INIT_PRIORITY(.preinit_array.*)))
      KEEP(*(.preinit_array))
      PROVIDE_HIDDEN(__preinit_array_end = .);
    } :rw
    .init_array : {
      PROVIDE_HIDDEN(__init_array_start = .);
      KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
      KEEP(*(.init_array))
      PROVIDE_HIDDEN(__init_array_end = .);
    } :rw
    .fini_array : {
      PROVIDE_HIDDEN(__fini_array_start = .);
      KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
      KEEP(*(.fini_array))
      PROVIDE_HIDDEN(__fini_array_end = .);
    } :rw

    /* The kernel's KIP block (kern/kip.s) lives in .kipdata with its
       boot-info reservation in .kipbss. .kipdata must be the last .data
       input and .kipbss the first .bss input so the boot info region is
       contiguous across the .data/.bss boundary inside the single rw
       PT_LOAD: userspace addresses the KIP as the_kip + fixed offsets
       through the 1 KiB fpage anchored at floor512(&the_kip)
       (kern/memory.c), and the ELF loader relocates each PT_LOAD
       independently (lib/elf/elf.c), so the the_kip-relative offset
       words only stay valid within one segment. Placing .kipdata last
       also removes the alignment padding that used to precede the_kip.
       KEEP because --gc-sections applies to kern and .kipbss has no
       referenced symbols. No other binary has .kipdata/.kipbss input
       sections, so this only affects kern. */
    .data : {
      *(.data)
      *(.data.*)
      *(.kipdata)
    } :rw
    .bss (NOLOAD) : {
      KEEP(*(.kipbss))
      PROVIDE(__bss_start = .);
      *(.bss)
      *(.bss.*)
      PROVIDE(__bss_end = .);
    } :rw

    /* Stabs debugging sections.  */
    .stab          0 : { *(.stab) }
    .stabstr       0 : { *(.stabstr) }
    .stab.excl     0 : { *(.stab.excl) }
    .stab.exclstr  0 : { *(.stab.exclstr) }
    .stab.index    0 : { *(.stab.index) }
    .stab.indexstr 0 : { *(.stab.indexstr) }
    .comment 0 (INFO) : { *(.comment) }
    .gnu.build.attributes : { *(.gnu.build.attributes .gnu.build.attributes.*) }
    /* DWARF debug sections.
       Symbols in the DWARF debugging sections are relative to the beginning
       of the section so we begin them at 0.  */
    /* DWARF 1.  */
    .debug          0 : { *(.debug) }
    .line           0 : { *(.line) }
    /* GNU DWARF 1 extensions.  */
    .debug_srcinfo  0 : { *(.debug_srcinfo) }
    .debug_sfnames  0 : { *(.debug_sfnames) }
    /* DWARF 1.1 and DWARF 2.  */
    .debug_aranges  0 : { *(.debug_aranges) }
    .debug_pubnames 0 : { *(.debug_pubnames) }
    /* DWARF 2.  */
    .debug_info     0 : { *(.debug_info .gnu.linkonce.wi.*) }
    .debug_abbrev   0 : { *(.debug_abbrev) }
    .debug_line     0 : { *(.debug_line .debug_line.* .debug_line_end) }
    .debug_frame    0 : { *(.debug_frame) }
    .debug_str      0 : { *(.debug_str) }
    .debug_loc      0 : { *(.debug_loc) }
    .debug_macinfo  0 : { *(.debug_macinfo) }
    /* SGI/MIPS DWARF 2 extensions.  */
    .debug_weaknames 0 : { *(.debug_weaknames) }
    .debug_funcnames 0 : { *(.debug_funcnames) }
    .debug_typenames 0 : { *(.debug_typenames) }
    .debug_varnames  0 : { *(.debug_varnames) }
    /* DWARF 3.  */
    .debug_pubtypes 0 : { *(.debug_pubtypes) }
    .debug_ranges   0 : { *(.debug_ranges) }
    /* DWARF 5.  */
    .debug_addr     0 : { *(.debug_addr) }
    .debug_line_str 0 : { *(.debug_line_str) }
    .debug_loclists 0 : { *(.debug_loclists) }
    .debug_macro    0 : { *(.debug_macro) }
    .debug_names    0 : { *(.debug_names) }
    .debug_rnglists 0 : { *(.debug_rnglists) }
    .debug_str_offsets 0 : { *(.debug_str_offsets) }
    .debug_sup      0 : { *(.debug_sup) }
    .ARM.attributes 0 : { KEEP (*(.ARM.attributes)) KEEP (*(.gnu.attributes)) }
    .note.gnu.arm.ident 0 : { KEEP (*(.note.gnu.arm.ident)) }
    /DISCARD/ : { *(.note.GNU-stack) *(.gnu_debuglink) *(.gnu.lto_*) }
}
