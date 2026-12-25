	.cpu cortex-m0+
	.thumb
	.text
	.global _start
	.type _start, %function
_start:
	movs r4, #0
	movs lr, r4
	pop  {r5, r6}
	movs r9, r6

	ldr r0, .Lfini_got
	ldr r0, [r6, r0]
	ldr r1, .Latexit_got
	ldr r1, [r6, r1]
	bl  r1

	ldr r1, .Linit_got
	ldr r1, [r6, r1]
	bl  r1
	# TODO: Load arguments for main
	ldr r7, main_got
	ldr r7, [r6, r7]
	bl  r7

	ldr r1, .Lexit_got
	ldr r1, [r6, r1]
	bl  r1
	.pool
.Linit_got:
	.word __libc_init_array(GOT)
.Lfini_got:
	.word __libc_fini_array(GOT)
.Latexit_got:
	.word atexit(GOT)
.Lmain_got:
	.word main(GOT)
.Lexit_got:
	.word exit(GOT)
	.size _start,.-_start

	.section ".data", "aw"
	.align 9
	.global __utcb
	.type __utcb, %object
__utcb:
	.space 512
	.size __utcb, .-__utcb

	.align 4
	.global __stack, %object
	.type __stack, %object
__stack:
	.space 512
	.size __stack, .-__stack
	.global __sp
__sp:
