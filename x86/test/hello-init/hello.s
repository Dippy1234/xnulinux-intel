/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * A first process 1 for XNU hosted on Linux (docs/x86_64-boot.md, user mode): no dyld, no libSystem, BSD system
 * calls by number. It opens the console, says hello with its pid, then counts five ticks with a busy loop between
 * them (XNU's timer has to reach it in user mode, and its system calls come back each time), and exits with 0: XNU
 * then panics "initproc failed to start" with exit status 0 (it never reached launchd's main), the end of the test.
 * A failed open or write ends it early instead, with a status that says which (fail, say). Before the ticks it prints
 * the names sysctl gives macOS's user space (hw.machine, hw.model, hw.product, hw.target; launchd's libignition gives
 * up without hw.target), the platform UUID (gethostuuid), hw.memsize (and a memory test), and the CPU number as libsystem reads it (sidt: XNU puts it in its IDT's limit; with Linux's
 * UMIP on, sidt faults in user mode and the process dies of SIGSEGV). Last, it forks: both processes spin checking
 * their own memory while XNU switches between them (a wrong CR3 after an interrupt shows as the other's pid).
 */
#define SYS_exit	0x2000001
#define SYS_write	0x2000004
#define SYS_open	0x2000005
#define SYS_fork	0x2000002
#define SYS_wait4	0x2000007
#define SYS_getpid	0x2000014
#define SYS_sysctlbyname 0x2000112
#define SYS_gethostuuid	0x200008e
#define SYS_mmap	0x20000c5

	.text
	.globl	start
start:
	leaq	console(%rip), %rdi
	movl	$2, %esi			/* O_RDWR */
	xorl	%edx, %edx
	movl	$SYS_open, %eax
	syscall
	jc	fail
	movl	%eax, %r12d			/* the console */

	movl	$SYS_getpid, %eax
	syscall
	addb	$'0', %al			/* process 1 */
	movb	%al, pid(%rip)
	leaq	hello(%rip), %rsi
	movl	$(hello_end - hello), %edx
	call	say

	leaq	n_machine(%rip), %r14
	call	shownm
	leaq	n_model(%rip), %r14
	call	shownm
	leaq	n_product(%rip), %r14
	call	shownm
	leaq	n_target(%rip), %r14
	call	shownm

	/* kern.hv_vmm_present, an int: whether macOS thinks it runs under a VMM (XNU's vmm-shown= names who reads 1) */
	movq	$4, vlen(%rip)
	movl	$0, val(%rip)
	leaq	n_vmm(%rip), %rdi
	movl	$(n_vmm_end - n_vmm), %esi
	leaq	val(%rip), %rdx
	leaq	vlen(%rip), %r10
	xorl	%r8d, %r8d
	xorl	%r9d, %r9d
	movl	$SYS_sysctlbyname, %eax
	syscall
	movl	val(%rip), %eax
	addb	$'0', %al
	movb	%al, vmmd(%rip)
	leaq	vmm(%rip), %rsi
	movl	$(vmm_end - vmm), %edx
	call	say

	/*
	 * gethostuuid, with 2 s to wait: the platform UUID IOKit derives from /efi/platform's system-id. Without one it
	 * waits (forever, for launchd's daemons); here it fails with ETIMEDOUT and says so.
	 */
	leaq	uuid(%rip), %rdi
	leaq	twosec(%rip), %rsi
	movl	$SYS_gethostuuid, %eax
	syscall
	jc	4f
	movl	uuid(%rip), %eax
	bswapl	%eax				/* the UUID's first 4 bytes, as uuid_unparse writes them */
	leaq	uuidd+8(%rip), %rdi
	leaq	hexd(%rip), %r8
	movl	$8, %ecx
3:	movl	%eax, %edx
	andl	$15, %edx
	movb	(%r8,%rdx), %dl
	decq	%rdi
	movb	%dl, (%rdi)
	shrl	$4, %eax
	loop	3b
	leaq	uuidm(%rip), %rsi
	movl	$(uuidm_end - uuidm), %edx
	call	say
	jmp	5f
4:	leaq	nouuid(%rip), %rsi
	movl	$(nouuid_end - nouuid), %edx
	call	say
5:
	/*
	 * hw.memsize, and with at least 1 GiB a memory test: half of it mapped, each page written with its own address
	 * and read back, so that XNU hands out pages from every range of its memory map (with xnu86's extra_mb=, some
	 * well above 4 GiB). Exit 79 on a page that does not read back.
	 */
	movq	$8, vlen(%rip)
	movq	$0, memsz(%rip)
	leaq	n_memsize(%rip), %rdi
	movl	$(n_memsize_end - n_memsize), %esi
	leaq	memsz(%rip), %rdx
	leaq	vlen(%rip), %r10
	xorl	%r8d, %r8d
	xorl	%r9d, %r9d
	movl	$SYS_sysctlbyname, %eax
	syscall
	movq	memsz(%rip), %rsi
	shrq	$20, %rsi
	leaq	memd+6(%rip), %rdi
	call	dec6
	leaq	memm(%rip), %rsi
	movl	$(memm_end - memm), %edx
	call	say
	cmpq	$(1 << 30), memsz(%rip)
	jb	7f
	xorl	%edi, %edi
	movq	memsz(%rip), %rsi
	shrq	$1, %rsi
	movq	%rsi, %rbx			/* the length */
	movl	$3, %edx			/* PROT_READ | PROT_WRITE */
	movl	$0x1002, %r10d			/* MAP_ANON | MAP_PRIVATE */
	movq	$-1, %r8
	xorl	%r9d, %r9d
	movl	$SYS_mmap, %eax
	syscall
	jc	8f
	movq	%rax, %r14			/* the base */
	xorl	%ecx, %ecx
6:	leaq	(%r14,%rcx), %rdx
	movq	%rdx, (%rdx)
	addq	$4096, %rcx
	cmpq	%rbx, %rcx
	jb	6b
	xorl	%ecx, %ecx
6:	leaq	(%r14,%rcx), %rdx
	cmpq	%rdx, (%rdx)
	jne	9f
	addq	$4096, %rcx
	cmpq	%rbx, %rcx
	jb	6b
	movq	%rbx, %rsi
	shrq	$20, %rsi
	leaq	memtd+6(%rip), %rdi
	call	dec6
	leaq	memt(%rip), %rsi
	movl	$(memt_end - memt), %edx
	call	say
	jmp	7f
8:	leaq	memf(%rip), %rsi
	movl	$(memf_end - memf), %edx
	call	say
	jmp	7f
9:	movl	$79, %edi
	movl	$SYS_exit, %eax
	syscall
7:
	/* what libsystem's _os_cpu_number does: sidt, the CPU number in the IDT limit's low 12 bits (XNU's 0x1000 + n) */
	sidt	idtr(%rip)
	movzwl	idtr(%rip), %eax
	andl	$0xfff, %eax
	leaq	cpud+3(%rip), %rdi
	leaq	hexd(%rip), %r8
	movl	$3, %ecx
3:	movl	%eax, %edx
	andl	$15, %edx
	movb	(%r8,%rdx), %dl
	decq	%rdi
	movb	%dl, (%rdi)
	shrl	$4, %eax
	loop	3b
	leaq	cpu(%rip), %rsi
	movl	$(cpu_end - cpu), %edx
	call	say

	movl	$1, %r13d
1:	movl	$200000000, %ecx		/* user time between ticks */
2:	decl	%ecx
	jnz	2b
	movl	%r13d, %eax
	addb	$'0', %al
	movb	%al, tickn(%rip)
	leaq	tick(%rip), %rsi
	movl	$(tick_end - tick), %edx
	call	say
	incl	%r13d
	cmpl	$5, %r13d
	jbe	1b

	/*
	 * Two processes: fork, and each spins checking that its own memory still holds its own pid, while XNU's
	 * scheduler switches between them and Linux takes interrupts in their user mode. One that ever sees the other's
	 * pid runs in the other's address space (a CR3 the world switch got wrong) and says so.
	 */
	movl	$SYS_fork, %eax
	syscall
	jc	fail
	movl	%edx, %r14d			/* 1 in the child */
	movl	$SYS_getpid, %eax
	syscall
	movl	%eax, %r15d
	movl	%eax, mypid(%rip)
	movl	$8, %r13d			/* rounds */
4:	movl	$100000000, %ecx
5:	cmpl	mypid(%rip), %r15d
	jne	mixup
	decl	%ecx
	jnz	5b
	movl	$SYS_getpid, %eax		/* a system call between rounds */
	syscall
	cmpl	%eax, %r15d
	jne	mixup
	decl	%r13d
	jnz	4b
	testl	%r14d, %r14d
	jz	6f
	xorl	%edi, %edi			/* the child is done */
	movl	$SYS_exit, %eax
	syscall
	hlt
6:	movl	$-1, %edi			/* the parent waits for it */
	leaq	wstatus(%rip), %rsi
	xorl	%edx, %edx
	xorl	%r10d, %r10d
	movl	$SYS_wait4, %eax
	syscall
	jc	fail
	cmpl	$0, wstatus(%rip)
	jne	mixup2
	leaq	forkok(%rip), %rsi
	movl	$(forkok_end - forkok), %edx
	call	say

	leaq	bye(%rip), %rsi
	movl	$(bye_end - bye), %edx
	call	say
	xorl	%edi, %edi
	movl	$SYS_exit, %eax
	syscall
	hlt

mixup:	leaq	mix(%rip), %rsi			/* this process saw another's memory */
	movl	$(mix_end - mix), %edx
	call	say
	movl	$77, %edi
	movl	$SYS_exit, %eax
	syscall
	hlt
mixup2:	leaq	mix2(%rip), %rsi		/* the child did */
	movl	$(mix2_end - mix2), %edx
	call	say
	movl	$78, %edi
	movl	$SYS_exit, %eax
	syscall
	hlt

fail:	movl	%eax, %edi			/* the open's errno: initproc's exit status */
	movl	$SYS_exit, %eax
	syscall
	hlt

/* write(console, %rsi, %edx); a failed or short write ends the process with 100 + errno, or 99 */
say:	movl	%r12d, %edi
	movl	%edx, %ebx
	movl	$SYS_write, %eax
	syscall
	jc	1f
	cmpl	%ebx, %eax
	jne	2f
	ret
1:	leal	100(%rax), %edi
	jmp	3f
2:	movl	$99, %edi
3:	movl	$SYS_exit, %eax
	syscall
	hlt

/* dec6: %rsi in decimal, right-aligned in the 6 bytes before %rdi */
dec6:	movq	%rsi, %rax
	movl	$10, %r8d
	movl	$6, %ecx
1:	xorl	%edx, %edx
	divq	%r8
	addb	$'0', %dl
	decq	%rdi
	movb	%dl, (%rdi)
	decl	%ecx
	jz	3f
	testq	%rax, %rax
	jnz	1b
2:	decq	%rdi
	movb	$' ', (%rdi)
	decl	%ecx
	jnz	2b
3:	ret

/* shownm: "hello-init: NAME = VALUE" for the sysctl string named by %r14 ("(error)" if sysctlbyname fails) */
shownm:	leaq	prefix(%rip), %rsi
	movl	$(prefix_end - prefix), %edx
	call	say
	xorl	%r15d, %r15d
1:	cmpb	$0, (%r14,%r15)
	je	2f
	incl	%r15d
	jmp	1b
2:	movq	%r14, %rsi
	movl	%r15d, %edx
	call	say
	leaq	eq(%rip), %rsi
	movl	$3, %edx
	call	say
	movq	$64, vlen(%rip)
	movq	%r14, %rdi
	movl	%r15d, %esi
	leaq	val(%rip), %rdx
	leaq	vlen(%rip), %r10
	xorl	%r8d, %r8d
	xorl	%r9d, %r9d
	movl	$SYS_sysctlbyname, %eax
	syscall
	jc	3f
	movq	vlen(%rip), %rdx
	decl	%edx				/* without its NUL */
	jle	4f
	leaq	val(%rip), %rsi
	call	say
	jmp	4f
3:	leaq	err(%rip), %rsi
	movl	$(err_end - err), %edx
	call	say
4:	leaq	nl(%rip), %rsi
	movl	$1, %edx
	jmp	say

	.data
console: .asciz	"/dev/console"
n_machine: .asciz "hw.machine"
n_model: .asciz	"hw.model"
n_product: .asciz "hw.product"
n_target: .asciz "hw.target"
prefix:	.ascii	"hello-init: "
prefix_end:
eq:	.ascii	" = "
err:	.ascii	"(error)"
err_end:
nl:	.ascii	"\n"
	.p2align 3
vlen:	.quad	0
val:	.space	72
hello:	.ascii	"hello-init: process "
pid:	.ascii	"?, in user mode on XNU hosted by Linux\n"
hello_end:
tick:	.ascii	"hello-init: tick "
tickn:	.ascii	"?\n"
tick_end:
bye:	.ascii	"hello-init: exiting\n"
bye_end:
cpu:	.ascii	"hello-init: cpu number (sidt) = 0x"
cpud:	.ascii	"???\n"
cpu_end:
hexd:	.ascii	"0123456789abcdef"
n_vmm:	.ascii	"kern.hv_vmm_present"
n_vmm_end:
n_memsize: .ascii "hw.memsize"
n_memsize_end:
memm:	.ascii	"hello-init: hw.memsize = "
memd:	.ascii	"      MiB\n"
memm_end:
memt:	.ascii	"hello-init: memory test: "
memtd:	.ascii	"      MiB written and read back, page by page\n"
memt_end:
memf:	.ascii	"hello-init: memory test: mmap failed\n"
memf_end:
vmm:	.ascii	"hello-init: kern.hv_vmm_present = "
vmmd:	.ascii	"?\n"
vmm_end:
uuidm:	.ascii	"hello-init: gethostuuid = "
uuidd:	.ascii	"xxxxxxxx-...\n"
uuidm_end:
nouuid:	.ascii	"hello-init: gethostuuid failed (no platform UUID)\n"
nouuid_end:
forkok:	.ascii	"hello-init: fork test: two processes, each kept its own memory\n"
forkok_end:
mix:	.ascii	"hello-init: fork test: a process saw the other's memory (wrong address space)\n"
mix_end:
mix2:	.ascii	"hello-init: fork test: the child failed\n"
mix2_end:
	.p2align 2
mypid:	.long	0
wstatus: .long	0
	.p2align 3
idtr:	.space	16
uuid:	.space	16
twosec:	.quad	2, 0
memsz:	.quad	0
