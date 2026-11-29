/* Test B: open("/dev/console") then exit, no write. Reset => open returned. */
	.text
	.globl	_start
	.p2align 2
_start:
	mov	x9, sp
	and	x9, x9, #~15
	mov	sp, x9
	adr	x0, path
	mov	x1, #2		/* O_RDWR */
	mov	x2, #0
	mov	x16, #5		/* SYS_open */
	svc	#0x80
	mov	x16, #1		/* SYS_exit */
	svc	#0x80
1:	b	1b
	.p2align 3
path:	.asciz	"/dev/console"
