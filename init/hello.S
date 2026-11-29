/*
 * /bin/hello on the HFS+ test root: spawned by hfs-init (PID 1), writes to
 * the inherited console fd 0, prints its pid, exits 7.
 */
#define SYS_exit	1
#define SYS_write	4
#define SYS_getpid	20

	.text
	.globl	_start
	.p2align 2
_start:
	mov	x9, sp
	and	x9, x9, #~15
	mov	sp, x9
	sub	sp, sp, #16

	adr	x1, msg
	adr	x2, msg_end
	bl	write_range

	mov	x16, #SYS_getpid
	svc	#0x80
	add	w0, w0, #'0'
	strb	w0, [sp]
	mov	w0, #'\n'
	strb	w0, [sp, #1]
	mov	x1, sp
	add	x2, sp, #2
	bl	write_range

	mov	x0, #7
die:
	mov	x16, #SYS_exit
	svc	#0x80
	b	die

write_range:
	sub	x2, x2, x1
	mov	x0, #0
	mov	x16, #SYS_write
	svc	#0x80
	b.cs	1f
	ret
1:	add	x0, x0, #50
	b	die

msg:
	.ascii	"VOLCANO hello: second process from /bin/hello on HFS+, pid "
msg_end:
