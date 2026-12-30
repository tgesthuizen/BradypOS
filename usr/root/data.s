	/* Uninitialized areas live in .bss: loaders (lib/elf/elf.c
	 * load_elf_file, used by boot/ and usr/root/exec.c) allocate
	 * p_memsz, copy p_filesz and memset the rest, so .bss costs
	 * RAM but no flash. */
	.section ".bss", "aw", %nobits
	.align 4
	.global __stack, __sp
	.hidden __stack
	.type __stack, %object
__stack:
	.space 1024
__sp:
	.size __stack,.-__stack

	/* 2048-byte aligned and 2048 bytes in size: the area holds root's
	 * own UTCB (+0), the romfs server's (+192) and two privileged-spawn
	 * blocks at +384/+960 (usr/root/exec.c); each block reserves three
	 * 192-byte slots (main + the framework's +192/+384 child slots).
	 * Stride 192 = 3*64 keeps every slot 64-byte aligned so each UTCB
	 * address is a valid local thread ID per L4 X.2 p.14. The .align 11
	 * also raises the rw PT_LOAD p_align to 2048, which makes the boot
	 * loader place the segment 2048-aligned at runtime. */
	.align 11
	.global __utcb
	.type __utcb, %object
__utcb:
	.space 2048
	.size __utcb,.-__utcb
