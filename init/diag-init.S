/*
 * Diagnostic PID 1 for volcano: like topaz tools/sweet-init.S, but it never
 * hangs. Every outcome ends in exit(), and an exiting init panics the kernel
 * with "exit status N", after which the volcano patch warm-resets to Android
 * in 15 s and the whole story is in ramoops. So one fastboot boot gives an
 * answer with nobody at the phone.
 *
 *   exit 100 + errno   open("/dev/console") failed
 *   exit  50 + errno   write() to the console failed
 *   exit  42           all fine: banner + 3 heartbeats were written
 *
 * Same constraints as sweet-init: position independent, no relocations,
 * no writable data (mkinit.py wraps the bare __text).
 */
#define SYS_exit	1
#define SYS_write	4
#define SYS_open	5
#define SYS_getpid	20
#define SYS_select	93
#define O_RDWR		2

	.text
	.globl	_start
	.p2align 2
_start:
	mov	x9, sp			/* EL0 SP alignment check: see sweet-init.S */
	and	x9, x9, #~15
	mov	sp, x9

	adr	x0, path
	mov	x1, #O_RDWR
	mov	x2, #0
	mov	x16, #SYS_open
	svc	#0x80
	b.cc	1f
	add	x0, x0, #100		/* x0 = errno on error */
	b	die
1:	mov	x19, x0

	adr	x1, hello
	adr	x2, hello_tail
	sub	x2, x2, x1
	bl	write_console

	mov	x16, #SYS_getpid
	svc	#0x80
	add	w0, w0, #'0'
	sub	sp, sp, #16
	strb	w0, [sp]
	mov	x1, sp
	mov	x2, #1
	bl	write_console
	add	sp, sp, #16

	adr	x1, hello_tail
	adr	x2, alive
	sub	x2, x2, x1
	bl	write_console

	mov	x20, #3
tick:
	mov	x0, #0
	mov	x1, #0
	mov	x2, #0
	mov	x3, #0
	adr	x4, two_sec
	mov	x16, #SYS_select
	svc	#0x80

	adr	x1, alive
	adr	x2, alive_end
	sub	x2, x2, x1
	bl	write_console
	subs	x20, x20, #1
	b.ne	tick

	adr	x1, bye
	adr	x2, bye_end
	sub	x2, x2, x1
	bl	write_console
	mov	x0, #42
die:
	mov	x16, #SYS_exit
	svc	#0x80
	b	die

/* write(x19, x1, x2); on error exit(50 + errno) */
write_console:
	mov	x0, x19
	mov	x16, #SYS_write
	svc	#0x80
	b.cs	2f
	ret
2:	add	x0, x0, #50
	b	die

	.p2align 3
two_sec:
	.quad	2
	.quad	0
path:
	.asciz	"/dev/console"
hello:
	.ascii	"\n*** VOLCANO userspace: init running as PID "
hello_tail:
	.ascii	" ***\n"
alive:
	.ascii	"VOLCANO init: still alive\n"
alive_end:
bye:
	.ascii	"VOLCANO init: done, exit(42) -> panic -> reset to Android\n"
bye_end:
