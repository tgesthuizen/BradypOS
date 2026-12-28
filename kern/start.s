	.cpu cortex-m0plus
	.syntax unified

	.global kern_stack_base, kern_stack_size
	.hidden kern_stack_base, kern_stack_size
	/* These values must match KERN_STACK_REGION_BASE and
	 * KERN_STACK_REGION_SIZE in kern/include/kern/hardware.h
	 * and the SCRATCH_X ORIGIN in boot/bootloader.ld */
	.set kern_stack_base, 0x20040000
	.set kern_stack_size, 0x200
	/* Must match KERN_STACK_CANARY_PATTERN in
	 * kern/include/kern/hardware.h */
	.set kern_stack_canary_pattern, 0xA5A5A5A5

	.section ".text", "ax"
	.global _start
	.hidden _start
	.func _start
	.thumb_func
_start:
	cpsid i
	movs  r4, #0
	mov   lr, r4
	# Store r9 at the root of the stack for restoring by IRQs
	ldr   r5, =kern_stack_base
	mov   r6, r9
	str   r6, [r5]
	ldr   r5, =(kern_stack_base + kern_stack_size)
	msr   msp, r5
	msr   control, r4
	isb

	# Stack high-water canary (issue #59): fill the kernel stack with
	# the canary pattern so that stack_canary_check() (kern/stack_canary.c,
	# run from the systick handler) can later scan it for the deepest word
	# ever overwritten. Word 0 at kern_stack_base is the r9 save slot and
	# is skipped. Clobbers only r3/r5/r7; r6 (GOT base) and r0-r2 (boot
	# args) stay live. Interrupts are still disabled and nothing has
	# pushed onto the stack yet, so the whole region is free to fill.
	ldr   r3, =(kern_stack_base + 4)
	ldr   r5, =(kern_stack_base + kern_stack_size)
	ldr   r7, =kern_stack_canary_pattern
1:
	str   r7, [r3]
	adds  r3, #4
	cmp   r3, r5
	bne   1b

	ldr   r4, .Lroot_stack_got
	ldr   r5, .Lroot_utcb_got
	ldr   r4, [r6, r4]
	str   r0, [r4]
	ldr   r5, [r6, r5]
	str   r1, [r5]
	ldr   r4, .Lroot_got_got
	ldr   r4, [r6, r4]
	str   r2, [r4]
	
	bl    main
	
busy_loop:
	wfi
	b   busy_loop

	.align 2
.Lroot_stack_got:
	.word root_stack(GOT)
.Lroot_utcb_got:
	.word root_utcb(GOT)
.Lroot_got_got:
	.word root_got(GOT)
	.pool
	.endfunc
