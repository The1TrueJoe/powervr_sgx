@ SPDX-License-Identifier: MIT
@ Copyright © 2026 Andrew Haines
@
@ _start for the glibc (Debian armhf) build of usse2c: glibc's own startup
@ objects are not in the rootfs we extract from, and lld cannot write a
@ dynamic reference to main into a non-PIC object, so this is the one piece of
@ startup we bring. Thumb-2; __libc_start_main gets (main, argc, argv, 0, 0,
@ 0, 0) with sp holding argc and sp + 4 argv on entry.
	.syntax unified
	.thumb
	.arch armv7-a
	.fpu vfpv3
	.text
	.globl _start
	.type _start, %function
	.thumb_func
_start:
	sub	sp, #8			@ stack_end, rtld_fini
	movs	r3, #0
	str	r3, [sp]
	str	r3, [sp, #4]
	ldr	r1, [sp, #8]		@ argc
	add	r2, sp, #12		@ argv
	ldr	r0, =main
	bl	__libc_start_main
	bl	abort			@ cannot return
	.size _start, .-_start
