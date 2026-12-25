/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The x86_64 world switch (docs/x86_64-port.md).
 *
 * Linux's world: Linux's CR3, IDT, IA32_LSTAR, GS base (its per-CPU area), TSS.RSP0, IA32_S_CET, top-of-stack word.
 * The foreign world: its own CR3 (whose slots 256..511 are Linux's, so Linux's code, data and this module stay mapped),
 * its own IDT and SYSCALL entry, GS base = this CPU's struct fxk_cpu in kernel mode. Linux's GDT and TSS stay loaded
 * in both, and the IDT gates for NMI, #DF and #MC are Linux's own, so those always reach Linux on Linux's IST stacks.
 *
 * Interrupts are off whenever this code runs; the foreign kernel may turn them on (sti) between its own instructions.
 *
 * Foreign user mode: GS base = the user's, KERNEL_GS_BASE = Linux's per-CPU base. That is what Linux's own entry code
 * expects of user mode, so an NMI or #MC through Linux's gates works; every entry here swapgs's to Linux's per-CPU
 * base first and then sets the foreign one.
 *
 * Every hardware interrupt that reaches the foreign IDT (vectors 32..255) belongs to Linux: the foreign state is
 * saved, Linux's world loaded, the vector raised again with `int` through Linux's IDT (the local APIC still has it in
 * service; Linux's handler ends it), then the foreign world comes back.
 */
#include <linux/linkage.h>
#include <asm/nospec-branch.h>
#include <asm/processor-flags.h>
#include <asm/segment.h>
#include "fxk.h"

#define MSR_LSTAR_	0xc0000082
#define MSR_KGS_	0xc0000102
#define MSR_S_CET_	0x6a2
#define MSR_U_CET_	0x6a0
#define CET_ENDBR_EN_	4

/* %rax = MSR (clobbers %rcx, %rdx) */
.macro RDMSR64 msr
	mov	$\msr, %ecx
	rdmsr
	shl	$32, %rdx
	or	%rdx, %rax
.endm
/* MSR = %rax (clobbers %rcx, %rdx) */
.macro WRMSR64 msr
	mov	$\msr, %ecx
	mov	%rax, %rdx
	shr	$32, %rdx
	wrmsr
.endm

.macro PUSH_GPRS
	push	%rax
	push	%rbx
	push	%rcx
	push	%rdx
	push	%rsi
	push	%rdi
	push	%rbp
	push	%r8
	push	%r9
	push	%r10
	push	%r11
	push	%r12
	push	%r13
	push	%r14
	push	%r15
.endm
.macro POP_GPRS
	pop	%r15
	pop	%r14
	pop	%r13
	pop	%r12
	pop	%r11
	pop	%r10
	pop	%r9
	pop	%r8
	pop	%rbp
	pop	%rdi
	pop	%rsi
	pop	%rdx
	pop	%rcx
	pop	%rbx
	pop	%rax
.endm

/* %rbx = this CPU's struct fxk_cpu, found through the foreign window indexed by Linux CPU id (RDPID) */
.macro FIND_CPU
	push	%rax
	rdpid	%rbx
	andl	$0xfff, %ebx
	shlq	$12, %rbx
	movabs	$FXK_PCPU_VA, %rax
	add	%rax, %rbx
	mov	FXK_C_SELF(%rbx), %rbx
	pop	%rax
.endm

	.text

/* struct x86_hw_tss: sp0 at 4, ist[0] at 36, so IST7 (ist[6]) is 80 bytes after sp0 */
#define TSS_IST7_FROM_SP0	80

/*
 * Before the foreign FPU state is saved: the foreign CR0 kept, and TS cleared (XNU sets it for its lazy FPU switch; xsave
 * would fault on it, and Linux's code expects it clear). %rbx = c; clobbers %rax.
 */
.macro SAVE_FOREIGN_CR0
	mov	%cr0, %rax
	mov	%rax, FXK_C_FOR_CR0(%rbx)
	clts
.endm

/*
 * fxk_to_linux: %rbx = c. Loads Linux's world. Called on a stack that both worlds map (the kernel thread's).
 * Clobbers %rax, %rcx, %rdx.
 */
SYM_FUNC_START_LOCAL(fxk_to_linux)
	clts				/* the world's way out without SAVE_FOREIGN_CR0 (fxk_world_exit, aborts) */
	testb	$FXK_FL_UMIP, FXK_C_FLAGS(%rbx)
	jz	7f
	mov	%cr4, %rax		/* Linux's UMIP back (fxk_to_foreign) */
	bts	$X86_CR4_UMIP_BIT, %rax
	mov	%rax, %cr4
7:
	lidt	FXK_C_LINUX_IDTR(%rbx)
	mov	FXK_C_LINUX_CR3(%rbx), %rax
	testb	$FXK_FL_PCID, FXK_C_FLAGS(%rbx)
	jz	1f
	bts	$63, %rax		/* NOFLUSH: Linux's entries for its PCID are still good */
1:	mov	%rax, %cr3
	mov	FXK_C_LINUX_LSTAR(%rbx), %rax
	WRMSR64	MSR_LSTAR_
	mov	FXK_C_TSS_SP0(%rbx), %rcx
	mov	FXK_C_LINUX_SP0(%rbx), %rax
	mov	%rax, (%rcx)
	mov	FXK_C_LINUX_IST7(%rbx), %rax
	mov	%rax, TSS_IST7_FROM_SP0(%rcx)
	mov	FXK_C_TOS_PTR(%rbx), %rcx
	mov	FXK_C_LINUX_TOS(%rbx), %rax
	mov	%rax, (%rcx)
	testb	$FXK_FL_IBT, FXK_C_FLAGS(%rbx)
	jz	2f
	mov	FXK_C_LINUX_SCET(%rbx), %rax
	WRMSR64	MSR_S_CET_
2:	push	%rdx
	xor	%ecx, %ecx		/* XCR0: a foreign kernel may set its own (XNU does), Linux's xrstor needs Linux's */
	xgetbv
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, FXK_C_FOR_XCR0(%rbx)
	cmp	FXK_C_LINUX_XCR0(%rbx), %rax
	je	3f
	mov	FXK_C_LINUX_XCR0(%rbx), %rax
	mov	%rax, %rdx
	shr	$32, %rdx
	xsetbv
3:	pop	%rdx
	mov	FXK_C_LINUX_GS(%rbx), %rax
	wrgsbase %rax
	RET
SYM_FUNC_END(fxk_to_linux)

/*
 * fxk_save_foreign: %rbx = c, in the foreign world's kernel mode. What a foreign kernel may change on its own and the
 * world switch must give back to it: its CR3 (its own page tables), its IDT, its GS base. Clobbers %rax.
 */
SYM_FUNC_START_LOCAL(fxk_save_foreign)
	mov	%cr3, %rax
	btr	$63, %rax
	mov	%rax, FXK_C_FOR_CR3(%rbx)
	sidt	FXK_C_FOR_IDTR(%rbx)
	rdgsbase %rax
	mov	%rax, FXK_C_FOR_GS(%rbx)
	RET
SYM_FUNC_END(fxk_save_foreign)

/*
 * fxk_to_foreign: %rbx = c. Saves Linux's world as it is now (CR3 may have changed since the last time: Linux may have
 * switched tasks in between) and loads the foreign one, XCR0 and the FPU state included. Clobbers %rax, %rcx, %rdx,
 * %rdi.
 */
SYM_FUNC_START_LOCAL(fxk_to_foreign)
	mov	%cr3, %rax
	mov	%rax, FXK_C_LINUX_CR3(%rbx)
	sidt	FXK_C_LINUX_IDTR(%rbx)
	rdgsbase %rax
	mov	%rax, FXK_C_LINUX_GS(%rbx)
	RDMSR64	MSR_LSTAR_
	mov	%rax, FXK_C_LINUX_LSTAR(%rbx)
	mov	FXK_C_TSS_SP0(%rbx), %rcx
	mov	(%rcx), %rax
	mov	%rax, FXK_C_LINUX_SP0(%rbx)
	mov	FXK_C_FOR_SP0(%rbx), %rax
	mov	%rax, (%rcx)
	mov	TSS_IST7_FROM_SP0(%rcx), %rax
	mov	%rax, FXK_C_LINUX_IST7(%rbx)
	mov	FXK_C_FOR_IST7(%rbx), %rax
	mov	%rax, TSS_IST7_FROM_SP0(%rcx)
	mov	FXK_C_TOS_PTR(%rbx), %rcx
	mov	(%rcx), %rax
	mov	%rax, FXK_C_LINUX_TOS(%rbx)
	mov	FXK_C_FOR_TOS(%rbx), %rax
	mov	%rax, (%rcx)
	testb	$FXK_FL_IBT, FXK_C_FLAGS(%rbx)
	jz	1f
	RDMSR64	MSR_S_CET_
	mov	%rax, FXK_C_LINUX_SCET(%rbx)
	and	$~CET_ENDBR_EN_, %rax	/* the foreign code has no ENDBR64 at its branch targets */
	WRMSR64	MSR_S_CET_
1:	mov	FXK_C_FOR_LSTAR(%rbx), %rax
	WRMSR64	MSR_LSTAR_
	testb	$FXK_FL_UMIP, FXK_C_FLAGS(%rbx)
	jz	7f
	mov	%cr4, %rax		/* UMIP off: the foreign user code reads its CPU number with sidt (XNU's libsystem) */
	btr	$X86_CR4_UMIP_BIT, %rax
	mov	%rax, %cr4
7:	rdpid	%rcx
	andl	$0x3f, %ecx
	mov	FXK_C_FOR_GS(%rbx), %rax	/* the foreign kernel's GS base, as it left it */
	movq	%rax, fxk_for_gs_table(,%rcx,8)
	mov	FXK_C_FOR_CR3(%rbx), %rax	/* PCID 0, which Linux never uses: its entries are flushed here */
	mov	%rax, %cr3
	lidt	FXK_C_FOR_IDTR(%rbx)
	mov	FXK_C_FOR_GS(%rbx), %rax
	wrgsbase %rax
	xor	%ecx, %ecx
	xgetbv
	shl	$32, %rdx
	or	%rdx, %rax
	mov	%rax, FXK_C_LINUX_XCR0(%rbx)
	mov	FXK_C_FOR_XCR0(%rbx), %rdx
	test	%rdx, %rdx
	jz	1f
	cmp	%rax, %rdx
	je	1f
	mov	%rdx, %rax		/* the foreign XCR0 before its FPU state goes back in */
	shr	$32, %rdx
	xsetbv
1:	mov	FXK_C_XSAVE(%rbx), %rdi
	xgetbv				/* %ecx is still 0 */
	shl	$32, %rdx
	or	%rdx, %rax
	and	%rax, 512(%rdi)		/* XSTATE_BV: xsave leaves bits outside XCR0 as they were, xrstor faults on them */
	mov	$-1, %eax
	mov	$-1, %edx
	xrstor64 (%rdi)
	testb	$X86_CR0_TS, FXK_C_FOR_CR0(%rbx)
	jz	2f
	mov	%cr0, %rax
	or	$X86_CR0_TS, %rax
	mov	%rax, %cr0
2:	RET
SYM_FUNC_END(fxk_to_foreign)

/*
 * long fxk_world_run(struct fxk_cpu *c, long (*fn)(struct fxk_cpu *)): fn(c) in the foreign world, on the foreign
 * kernel stack. From a kernel thread bound to this CPU, inside fki_enter() (no preemption, no interrupts, the FPU
 * forgotten by Linux).
 */
SYM_FUNC_START(fxk_world_run)
	push	%rbp
	mov	%rsp, %rbp
	push	%rbx
	push	%r12
	push	%r13
	push	%r14
	push	%r15
	mov	%rdi, %rbx
	mov	%rsi, %r12
	RDMSR64	MSR_KGS_		/* the thread's own user GS and FS bases: foreign user code changes both */
	mov	%rax, FXK_C_LINUX_KGS(%rbx)
	rdfsbase %rax
	mov	%rax, FXK_C_LINUX_FS(%rbx)
	mov	%rsp, FXK_C_LINUX_RSP(%rbx)
	call	fxk_to_foreign
	mov	FXK_C_KSTACK_TOP(%rbx), %rsp
	mov	%rbx, %rdi
	CALL_NOSPEC r12
	mov	%rax, %r13
SYM_INNER_LABEL(fxk_world_out, SYM_L_LOCAL)	/* %rbx = c, %r13 = result; any stack */
	mov	FXK_C_LINUX_RSP(%rbx), %rsp
	call	fxk_to_linux
	mov	FXK_C_LINUX_KGS(%rbx), %rax
	WRMSR64	MSR_KGS_
	mov	FXK_C_LINUX_FS(%rbx), %rax
	wrfsbase %rax
SYM_INNER_LABEL(fxk_world_out_linux, SYM_L_LOCAL)	/* %rbx = c, %r13 = result; already in Linux's world on Linux stack */
	mov	%r13, %rax
	pop	%r15
	pop	%r14
	pop	%r13
	pop	%r12
	pop	%rbx
	pop	%rbp
	RET
SYM_FUNC_END(fxk_world_run)

/*
 * long fxk_upcall(struct fxk_cpu *c, void (*fn)(void *), void *arg): from the foreign kernel, fn(arg) in Linux's world
 * on the kernel thread's stack, then back. fn is called with interrupts off and may let Linux run (fki_yield,
 * fki_idle_until), switch tasks included.
 */
SYM_FUNC_START(fxk_upcall)
	push	%rbp
	mov	%rsp, %rbp
	push	%rbx
	push	%r12
	push	%r13
	push	%r14
	push	%r15
	mov	%rdi, %rbx
	mov	%rsi, %r12
	mov	%rdx, %r13
	call	fxk_save_foreign
	SAVE_FOREIGN_CR0
	mov	FXK_C_XSAVE(%rbx), %rdi
	mov	$-1, %eax
	mov	$-1, %edx
	xsave64	(%rdi)
	RDMSR64	MSR_KGS_
	mov	%rax, FXK_C_SAVE_KGS(%rbx)
	rdfsbase %rax
	mov	%rax, FXK_C_SAVE_FS(%rbx)
	mov	%rsp, FXK_C_FOR_RSP(%rbx)
	mov	FXK_C_LINUX_RSP(%rbx), %rsp
	call	fxk_to_linux
	mov	FXK_C_LINUX_KGS(%rbx), %rax
	WRMSR64	MSR_KGS_
	mov	FXK_C_LINUX_FS(%rbx), %rax
	wrfsbase %rax
	mov	%r13, %rdi
	CALL_NOSPEC r12
	mov	%rax, %r14
	mov	FXK_C_STOP(%rbx), %rax
	test	%rax, %rax
	jz	1f
	cmpl	$0, (%rax)
	je	1f
	mov	$-62, %r13			/* -ETIME: clean exit without re-entering foreign world */
	jmp	fxk_world_out_linux
1:	call	fxk_to_foreign
	mov	FXK_C_SAVE_KGS(%rbx), %rax
	WRMSR64	MSR_KGS_
	mov	FXK_C_SAVE_FS(%rbx), %rax
	wrfsbase %rax
	mov	FXK_C_FOR_RSP(%rbx), %rsp
	mov	%r14, %rax
	pop	%r15
	pop	%r14
	pop	%r13
	pop	%r12
	pop	%rbx
	pop	%rbp
	RET
SYM_FUNC_END(fxk_upcall)

/*
 * long fxk_run_user(struct fxk_cpu *c, struct fxk_uregs *u): from the foreign kernel (GS base = c), run user code
 * until it exits (0) or faults (-EFAULT). Its traps and system calls land below this frame.
 */
SYM_FUNC_START(fxk_run_user)
	mov	%rbx, FXK_C_KCTX+0x00(%rdi)
	mov	%rbp, FXK_C_KCTX+0x08(%rdi)
	mov	%r12, FXK_C_KCTX+0x10(%rdi)
	mov	%r13, FXK_C_KCTX+0x18(%rdi)
	mov	%r14, FXK_C_KCTX+0x20(%rdi)
	mov	%r15, FXK_C_KCTX+0x28(%rdi)
	mov	%rsp, FXK_C_KCTX+0x30(%rdi)
	mov	%rdi, %rbx
	mov	%rsi, %r12
	mov	%rsp, %rax
	and	$-16, %rax
	mov	%rax, FXK_C_FOR_SP0(%rbx)
	mov	FXK_C_TSS_SP0(%rbx), %rcx
	mov	%rax, (%rcx)
	mov	FXK_U_FS(%r12), %rax
	wrfsbase %rax
	mov	FXK_U_GS(%r12), %rax	/* live after the swapgs below */
	WRMSR64	MSR_KGS_
	testb	$FXK_FL_SHSTK, FXK_C_FLAGS(%rbx)
	jz	1f
	xor	%eax, %eax		/* no shadow stack left over from a Linux task */
	WRMSR64	MSR_U_CET_
1:	pushq	$__USER_DS
	pushq	FXK_U_RSP(%r12)
	pushq	FXK_U_RFLAGS(%r12)
	pushq	$__USER_CS
	pushq	FXK_U_RIP(%r12)
	mov	FXK_U_RDI(%r12), %rdi
	mov	FXK_C_LINUX_GS(%rbx), %rax
	wrgsbase %rax			/* swapgs leaves it in KERNEL_GS_BASE, where Linux's NMI entry looks */
	xor	%eax, %eax
	xor	%ebx, %ebx
	xor	%ecx, %ecx
	xor	%edx, %edx
	xor	%esi, %esi
	xor	%ebp, %ebp
	xor	%r8d, %r8d
	xor	%r9d, %r9d
	xor	%r10d, %r10d
	xor	%r11d, %r11d
	xor	%r12d, %r12d
	xor	%r13d, %r13d
	xor	%r14d, %r14d
	xor	%r15d, %r15d
	swapgs
	iretq
SYM_FUNC_END(fxk_run_user)

/* The user program is over: back to fxk_run_user's caller with %eax = 0 (FXK_ACT_EXIT) or -EFAULT. GS base = c. */
SYM_CODE_START_LOCAL(fxk_user_exit)
	FIND_CPU
	xor	%ecx, %ecx
	mov	$-14, %edx
	cmp	$FXK_ACT_EXIT, %eax
	cmovne	%edx, %ecx
	movslq	%ecx, %rax
	mov	FXK_C_KCTX+0x30(%rbx), %rsp
	mov	FXK_C_KCTX+0x28(%rbx), %r15
	mov	FXK_C_KCTX+0x20(%rbx), %r14
	mov	FXK_C_KCTX+0x18(%rbx), %r13
	mov	FXK_C_KCTX+0x10(%rbx), %r12
	mov	FXK_C_KCTX+0x08(%rbx), %rbp
	mov	FXK_C_KCTX+0x00(%rbx), %rbx
	RET
SYM_CODE_END(fxk_user_exit)

/* void fxk_world_exit(long code): from foreign code, leave the foreign world for good; fxk_world_run returns code */
SYM_FUNC_START(fxk_world_exit)
	mov	%rdi, %r13
	FIND_CPU
	jmp	fxk_world_out
SYM_FUNC_END(fxk_world_exit)

/* The foreign kernel faulted: leave the foreign world, fxk_world_run returns -EIO */
SYM_CODE_START_LOCAL(fxk_world_abort)
	FIND_CPU
	mov	$-5, %r13
	jmp	fxk_world_out
SYM_CODE_END(fxk_world_abort)

/* %eax = what the handler asked for; %rsp = the frame */
SYM_CODE_START_LOCAL(fxk_trap_dispatch)
	cmp	$FXK_ACT_RESUME, %eax
	je	fxk_ret_common
	cmp	$FXK_ACT_ABORT, %eax
	je	fxk_world_abort
	jmp	fxk_user_exit
SYM_CODE_END(fxk_trap_dispatch)

/* Back to the frame at %rsp: to user mode with the user's GS live and Linux's per-CPU base in KERNEL_GS_BASE */
SYM_CODE_START_LOCAL(fxk_ret_common)
	FIND_CPU
	testb	$3, FXK_F_CS(%rsp)
	jz	1f
	mov	FXK_C_LINUX_GS(%rbx), %rax
	wrgsbase %rax
	POP_GPRS
	add	$16, %rsp
	swapgs
	iretq
1:	POP_GPRS
	add	$16, %rsp
	iretq
SYM_CODE_END(fxk_ret_common)

/* Exceptions the foreign kernel handles (its own IDT, vectors 0..31 but NMI, #DF, #MC): frame, then C */
SYM_CODE_START_LOCAL(fxk_exc_common)
	testb	$3, 0x18(%rsp)
	jz	1f
	swapgs
1:	lfence
	PUSH_GPRS
	FIND_CPU
	wrgsbase %rbx
	cld
	mov	%rbx, %rdi
	mov	%rsp, %rsi
	call	fxk_foreign_trap
	jmp	fxk_trap_dispatch
SYM_CODE_END(fxk_exc_common)

/*
 * SYSCALL from foreign user code (IA32_LSTAR while the foreign world runs). Interrupts off (Linux's IA32_FMASK).
 * The user's %rsp waits in a Linux per-CPU word until the foreign kernel stack is found through the window.
 */
	.bss
	.balign 64
	.globl fxk_for_gs_table
fxk_for_gs_table:
	.space	FXK_MAX_LCPUS * 8
fxk_user_rsp_table:
	.space	FXK_MAX_LCPUS * 8
fxk_user_rax_table:
	.space	FXK_MAX_LCPUS * 8

	.data
	.balign 8
	.globl fxk_xnu_lstar
fxk_xnu_lstar:
	.quad	0
	.text

/*
 * SYSCALL from XNU user code (IA32_LSTAR while XNU runs).
 * Runs with interrupts off and user %rsp (do NOT touch the stack). Uses RDPID to index fxk_for_gs_table[lcpu]
 * in .bss (mapped in both Linux and XNU CR3s) and loads this CPU's XNU cpu_data pointer into GS_BASE, then jumps
 * to XNU's hi64_syscall (which skips its initial swapgs).
 */
SYM_CODE_START(fxk_xnu_syscall_entry)
	shlq	$32, %rax
	orq	%rax, %r11
	swapgs
	rdpid	%rax
	andl	$0x3f, %eax
	movq	fxk_for_gs_table(,%rax,8), %rax
	wrgsbase %rax
	movq	%r11, %rax
	shrq	$32, %rax
	movl	%r11d, %r11d
	jmp	*fxk_xnu_lstar(%rip)
SYM_CODE_END(fxk_xnu_syscall_entry)

SYM_CODE_START(fxk_syscall_entry)
	swapgs
	stac
	pushq	%rax
	rdpid	%rax
	andl	$0x3f, %eax
	movq	%rsp, fxk_user_rsp_table(,%rax,8)
	movq	(%rsp), %rsp
	movq	%rsp, fxk_user_rax_table(,%rax,8)
	movq	fxk_user_rsp_table(,%rax,8), %rsp
	addq	$8, %rsp
	movq	%rsp, fxk_user_rsp_table(,%rax,8)
	clac
	shlq	$12, %rax
	movabs	$FXK_PCPU_VA, %rsp
	addq	%rax, %rsp
	mov	FXK_C_FOR_SP0(%rsp), %rsp
	pushq	$__USER_DS
	rdpid	%rax
	andl	$0x3f, %eax
	pushq	fxk_user_rsp_table(,%rax,8)
	movq	fxk_user_rax_table(,%rax,8), %rax
	pushq	%r11
	pushq	$__USER_CS
	pushq	%rcx
	pushq	$0
	pushq	$FXK_VEC_SYSCALL
	PUSH_GPRS
	FIND_CPU
	wrgsbase %rbx
	cld
	mov	%rbx, %rdi
	mov	%rsp, %rsi
	call	fxk_foreign_syscall
	jmp	fxk_trap_dispatch
SYM_CODE_END(fxk_syscall_entry)

/*
 * A hardware interrupt in the foreign world, from its user or kernel mode: Linux takes it, in Linux's world, on the
 * kernel thread's stack; the foreign world resumes where it was.
 */
SYM_CODE_START_LOCAL(fxk_fwd_common)
	testb	$3, 0x18(%rsp)
	jz	1f
	swapgs
1:	lfence
	PUSH_GPRS
	FIND_CPU
	cld
	testb	$3, FXK_F_CS(%rsp)
	jz	2f
	incq	FXK_C_FWD_USER(%rbx)
	mov	%cr3, %rax			/* the user's address space: the foreign kernel may have switched tasks */
	mov	%rax, FXK_C_FOR_CR3(%rbx)	/* since it last left through here, and goes back to user mode itself */
	jmp	3f
2:	incq	FXK_C_FWD_KERNEL(%rbx)
	call	fxk_save_foreign
3:	SAVE_FOREIGN_CR0
	mov	FXK_C_XSAVE(%rbx), %rdi		/* Linux's interrupt code may use the FPU */
	mov	$-1, %eax
	mov	$-1, %edx
	xsave64	(%rdi)
	RDMSR64	MSR_KGS_
	mov	%rax, FXK_C_SAVE_KGS(%rbx)
	rdfsbase %rax
	mov	%rax, FXK_C_SAVE_FS(%rbx)
	mov	FXK_F_VECTOR(%rsp), %r12
	mov	FXK_F_CS(%rsp), %rax
	mov	%rax, FXK_C_FWD_CS(%rbx)
	mov	FXK_F_RFLAGS(%rsp), %rax
	mov	%rax, FXK_C_FWD_RFLAGS(%rbx)
	mov	FXK_F_RIP(%rsp), %rax
	mov	%rax, FXK_C_FWD_RIP(%rbx)
	mov	%rsp, FXK_C_FOR_RSP(%rbx)
	mov	FXK_C_LINUX_RSP(%rbx), %rsp
	call	fxk_to_linux
	mov	FXK_C_LINUX_KGS(%rbx), %rax
	WRMSR64	MSR_KGS_
	mov	FXK_C_LINUX_FS(%rbx), %rax
	wrfsbase %rax
	mov	%r12, %r13
	shl	$4, %r12
	lea	fxk_int_table(%rip), %rax
	add	%r12, %rax
	CALL_NOSPEC rax				/* int $vector, through Linux's IDT */
	mov	%rbx, %rdi
	mov	%r13, %rsi
	call	fxk_after_irq			/* may let Linux switch tasks */
	mov	FXK_C_STOP(%rbx), %rax
	test	%rax, %rax
	jz	4f
	cmpl	$0, (%rax)
	je	4f
	mov	$-62, %r13			/* -ETIME: clean exit from user mode or IF=1 kernel */
	jmp	fxk_world_out_linux
4:	call	fxk_to_foreign
	mov	FXK_C_SAVE_KGS(%rbx), %rax
	WRMSR64	MSR_KGS_
	mov	FXK_C_SAVE_FS(%rbx), %rax
	wrfsbase %rax
	mov	FXK_C_FOR_RSP(%rbx), %rsp
	mov	FXK_C_INJECT(%rbx), %rax
	test	%rax, %rax
	jz	fxk_ret_common
	/*
	 * Deliver one of the foreign kernel's own interrupts (fxk_after_irq chose it: the frame is from its user mode, or
	 * from its kernel mode with interrupts on): its handler starts on this same stack with the same hardware frame,
	 * as if that vector had come instead of Linux's. The handler's address goes where the error code was; ret takes
	 * it. From user mode the handler finds what any entry from user mode does: the user's GS base live and Linux's
	 * per-CPU base in KERNEL_GS_BASE.
	 */
	movq	$0, FXK_C_INJECT(%rbx)
	mov	%rax, FXK_F_ERR(%rsp)
	testb	$3, FXK_F_CS(%rsp)
	jz	1f
	mov	FXK_C_LINUX_GS(%rbx), %rax
	wrgsbase %rax
	swapgs
1:	POP_GPRS
	add	$8, %rsp
	ANNOTATE_UNRET_SAFE
	ret
SYM_CODE_END(fxk_fwd_common)

/* Gate targets: 16 bytes each. Vectors without a hardware error code push a 0 in its place. */
	.balign 16
SYM_CODE_START(fxk_exc_stubs)
	vector = 0
	.rept 32
	.balign 16
	.if (vector == 8) || (vector == 10) || (vector == 11) || (vector == 12) || (vector == 13) || (vector == 14) || (vector == 17) || (vector == 21) || (vector == 29) || (vector == 30)
	.else
	pushq	$0
	.endif
	pushq	$vector
	jmp	fxk_exc_common
	vector = vector + 1
	.endr
SYM_CODE_END(fxk_exc_stubs)

	.balign 16
SYM_CODE_START(fxk_fwd_stubs)
	vector = 0
	.rept 256
	.balign 16
	pushq	$0
	pushq	$vector
	jmp	fxk_fwd_common
	vector = vector + 1
	.endr
SYM_CODE_END(fxk_fwd_stubs)

/*
 * int $n; ret, 16 bytes each, for n = 32..255 (0x80, Linux's 32-bit system call gate, is never a hardware vector).
 * Called through a pointer in Linux's world, where kernel IBT may be on: each entry starts with ENDBR64.
 */
	.balign 16
SYM_CODE_START_LOCAL(fxk_int_table)
	vector = 0
	.rept 256
	.balign 16
	endbr64
	.if (vector >= 32) && (vector != 0x80)
	int	$vector
	.else
	ud2
	.endif
	RET
	vector = vector + 1
	.endr
SYM_CODE_END(fxk_int_table)
