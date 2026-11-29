/* Test A: PID 1 calls exit(7) as its very first act. A panic
 * "initproc exited ... exit status 7" proves exec + EL0 entry + svc work. */
	.text
	.globl	_start
	.p2align 2
_start:
	mov	x0, #7
	mov	x16, #1		/* SYS_exit */
	svc	#0x80
1:	b	1b
