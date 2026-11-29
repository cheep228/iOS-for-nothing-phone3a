/* Test C: open + one write, then exit. Reset => write returned. */
	.text
	.globl	_start
	.p2align 2
_start:
	mov	x9, sp
	and	x9, x9, #~15
	mov	sp, x9
	adr	x0, path
	mov	x1, #2
	mov	x2, #0
	mov	x16, #5
	svc	#0x80
	adr	x1, msg
	adr	x2, msg_end
	sub	x2, x2, x1
	mov	x16, #4		/* SYS_write */
	svc	#0x80
	mov	x16, #1
	svc	#0x80
1:	b	1b
	.p2align 3
path:	.asciz	"/dev/console"
msg:	.ascii	"\n*** VOLCANO test C: write from PID 1 ***\n"
msg_end:
