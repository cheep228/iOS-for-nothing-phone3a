/*
 * PID 1 for the first HFS+ root test (rd=md0 holding an HFS+ image, built by
 * tools/mkhfsroot.py). Served as /sbin/launchd from the real filesystem.
 *
 *   open("/dev/console")            devfs mounted on the HFS+ /dev
 *   posix_spawn("/bin/hello")       second binary from HFS+, same as launchd
 *   wait4(child)                    prints the child's exit status (7)
 *   exit(42)                        -> "initproc exited" panic -> reset
 *
 * Exit codes on failure: 100+errno open, 50+errno write, 150+errno
 * posix_spawn, 30 wait4. The kernel also traces every PID 1 syscall.
 */
#define SYS_exit	1
#define SYS_write	4
#define SYS_open	5
#define SYS_wait4	7
#define SYS_posix_spawn	244
#define O_RDWR		2

	.text
	.globl	_start
	.p2align 2
_start:
	mov	x9, sp
	and	x9, x9, #~15
	mov	sp, x9

	adr	x0, path
	mov	x1, #O_RDWR
	mov	x2, #0
	mov	x16, #SYS_open
	svc	#0x80
	b.cc	1f
	add	x0, x0, #100
	b	die
1:	mov	x19, x0

	adr	x1, banner
	adr	x2, banner_end
	bl	write_range

	/* sp+0 pid, sp+8 status, sp+16 argv[0], sp+24 argv[1] = envp[0] = NULL, sp+32 digit */
	sub	sp, sp, #64
	adr	x9, hello_path
	str	x9, [sp, #16]
	str	xzr, [sp, #24]
	mov	x0, sp
	adr	x1, hello_path
	mov	x2, #0
	add	x3, sp, #16
	add	x4, sp, #24
	mov	x16, #SYS_posix_spawn
	svc	#0x80
	b.cc	2f
	add	x0, x0, #150
	b	die
2:	adr	x1, spawned
	adr	x2, spawned_end
	bl	write_range

	ldr	w0, [sp]
	add	x1, sp, #8
	mov	x2, #0
	mov	x3, #0
	mov	x16, #SYS_wait4
	svc	#0x80
	b.cc	3f
	mov	x0, #30
	b	die
3:	adr	x1, status_msg
	adr	x2, status_end
	bl	write_range
	ldr	w9, [sp, #8]
	lsr	w9, w9, #8
	and	w9, w9, #0xff
	add	w9, w9, #'0'
	strb	w9, [sp, #32]
	mov	w9, #'\n'
	strb	w9, [sp, #33]
	add	x1, sp, #32
	add	x2, sp, #34
	bl	write_range

	adr	x1, bye
	adr	x2, bye_end
	bl	write_range
	/*
	 * ramoops: the warm reset tends to clear bit 10 of the record size, so
	 * Linux drops the last 1 KB. Push our lines well away from the end.
	 */
	adr	x1, pad
	adr	x2, pad_end
	bl	write_range
	mov	x0, #42
die:
	mov	x16, #SYS_exit
	svc	#0x80
	b	die

/* write(x19, x1, x2 - x1); on error exit(50 + errno) */
write_range:
	sub	x2, x2, x1
	mov	x0, x19
	mov	x16, #SYS_write
	svc	#0x80
	b.cs	4f
	ret
4:	add	x0, x0, #50
	b	die

path:
	.asciz	"/dev/console"
hello_path:
	.asciz	"/bin/hello"
banner:
	.ascii	"\n*** VOLCANO: PID 1 running from the HFS+ root (md0) ***\n"
banner_end:
spawned:
	.ascii	"VOLCANO init: posix_spawn /bin/hello ok, waiting\n"
spawned_end:
status_msg:
	.ascii	"VOLCANO init: /bin/hello exit status "
status_end:
bye:
	.ascii	"VOLCANO init: done, exit(42) -> panic -> reset to Android\n"
bye_end:
pad:
	.fill	1300, 1, 0x0a
pad_end:
