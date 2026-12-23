	.cpu cortex-m0plus

	.section ".data", "aw"
	.global __sp, __utcb
	.global itest_main_stack_base

	.align 5
	.type itest_main_stack_base, %object
itest_main_stack_base:
	.space 4096
	.size itest_main_stack_base, .-itest_main_stack_base
__sp:
	/* Slack above the stack top: root's pager start protocol
	 * (usr/root/exec.c) writes the UTCB address and GOT base at
	 * [__sp] and [__sp - 4] when starting the thread. The write at
	 * [__sp] must not hit anything important - in particular it must
	 * not overlap __utcb, otherwise it clobbers the UTCB global_id
	 * field that the kernel initialized via write_utcb(). */
	.space 16

	.align 9
	.type __utcb, %object
__utcb:
	.space 512
	.size __utcb, .-__utcb
