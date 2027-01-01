	.cpu cortex-m0plus
	.thumb
	# .kipdata is placed last in .data and .kipbss first in .bss by
	# rom_app.ld (see the comment there). the_kip must be 1024-byte
	# aligned so the runtime KIP fpage (L4_fpage_log2(&the_kip, 10),
	# kern/memory.c) starts exactly at the_kip AND forms a valid MPU
	# region: the fpage base is floor512(&the_kip) and its size is
	# 1024 bytes, so the base must be 1024-aligned for the MPU
	# (naturally aligned power-of-two regions, ARM DDI0419E B3.5).
	# With any lower alignment the fpage would also reach back into
	# the preceding .data objects and expose them to userspace (root
	# maps the KIP fpage into every program it spawns,
	# usr/root/exec.c).
	.section ".kipdata", "dwa"
	.align 10
	.global the_kip, __L4_boot_info
	.hidden the_kip
	.type the_kip, %object
the_kip:
	.ascii "L4\x230K"
.Lkip_api_version:
	.word (0x84 << 24) | (7 << 16)
.Lkip_api_flags:
	.word 0
.Lkip_kern_desc_ptr:
	.word kern_desc - the_kip

	.zero 0x44
.Lkip_memory_info:
	.word 0 /* Memory info, needs dynamic initialization */

	/* BradypOS extension in the L4-reserved area: kernel stack
	 * high-water marks in bytes, written on every systick by
	 * kern/stack_canary.c (issue #59). Offsets must match
	 * kern_stack_high_water / kern_thread_stack_high_water in
	 * include/l4/kip.h. */
	.word 0 /* kern_stack_high_water (exception stack) */
	.word 0 /* kern_thread_stack_high_water (kernel thread stack) */
	.zero 0x48
	// Minimal UTCB area size is 512 bytes, UTCBs are 2^6 = 64 byte
	// aligned (L4_UTCB_ALIGN_LOG2 in include/l4/thread.h: a thread's local
	// ID is its UTCB address and spec p.14 encodes local IDs with the 6
	// lowermost bits 0) and are sizeof(L4_utcb_t) = 140 bytes large
	.word (9 << 16) | (6 << 10) | (140 / 4)
	.word 0xA0 /* KIP is 1024 bytes */
	.word 0 /* thread_count, written by kern/thread.c (include/l4/kip.h) */
	.word 0 /* reserved */
	.word __L4_boot_info - the_kip
	.word proc_desc - the_kip
	.word 0 /* TODO: clock info */
	.word (0x40 << 20) | (0x30 << 8) | (16 << 0) /* Thread info */
	.word ~((1 << 11) - 1) | 0b111 /* Page info: all rights changeable, all page sizes supported */
	.word (4 << 28) | (0 << 0) /* Processor info: 1 Processor (for now), each record is 2^4 */

.Lkip_syscalls:
	.zero 0x2c
	.zero 0x04

	.size the_kip,.-the_kip

	.type kern_desc, %object
	.hidden kern_desc
kern_desc:
	.word (42 << 24) | (1 << 16) /* Kernel version */
	.word (24 << 9) | (5 << 4) | (1 << 0) /* Kernel gen date */
	.asciz "tim" /* Kernel supplier, idk. */
	.asciz "BradypOS", "kern", ""
	.size kern_desc, .-kern_desc

	.type proc_desc, %object
	.hidden proc_desc
proc_desc:
	.word 256 * 1024 * 1024
	.word 256 * 1024 * 1024
	.size proc_desc,.-proc_desc

	.align 3
	# Written by the boot loader (boot/bootinfo.c) after the kernel is
	# loaded. This label is the last symbol of .kipdata; rom_app.ld
	# places .kipdata last in .data and .kipbss first in .bss, so this
	# address is also the start of the NOLOAD reservation below and the
	# boot info region stays contiguous with it inside the single rw
	# PT_LOAD (the ELF loader relocates each PT_LOAD independently,
	# lib/elf/elf.c, so the the_kip-relative offset words in the_kip
	# only stay valid within one segment).
__L4_boot_info:
	.Lkip_boot_info_off = __L4_boot_info - the_kip

	# Zero-filled reservation for the boot info records up to the end of
	# the KIP page (the_kip + 1024). NOLOAD: the ELF loader memsets the
	# rw segment tail (lib/elf/elf.c load_elf_file), so these bytes do
	# not ship in the flash image. the_kip is 512-byte aligned, so the
	# KIP fpage is exactly [the_kip, the_kip + 1024) and this reservation
	# ends exactly at the fpage end; all other .data objects precede
	# .kipdata and stay outside the fpage.
	.section ".kipbss", "aw", %nobits
	.align 3
	.space 1024 - .Lkip_boot_info_off
