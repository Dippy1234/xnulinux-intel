/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fxk's user program: copied to FXK_USER_CODE and run at ring 3 in the foreign world. Position independent.
 * %rdi = rounds. System calls: 1 ping (n -> n + 1), 2 exit(code), 3 yield. Exit code 0 when every check held,
 * otherwise the number of the check that failed.
 */
#include "fxk.h"

	.section .rodata.fxk_user, "a"
	.balign 4096
	.globl	fxk_user_start, fxk_user_end
fxk_user_start:
	mov	%rdi, %r12			/* rounds left */
	xor	%r13d, %r13d			/* next demand page */
	movabs	$0x1122334455667788, %rax	/* SSE state that must survive interrupts, upcalls and Linux */
	movq	%rax, %xmm9
	movabs	$0x0123456789abcdef, %rax
	movq	%rax, %xmm15
	pushq	$0x5a5a
.Lround:
	mov	$1, %eax			/* ping */
	mov	%r12, %rdi
	syscall
	lea	1(%r12), %rcx
	cmp	%rcx, %rax
	jne	.Lfail10
	movabs	$FXK_TLS_MAGIC, %rcx		/* the user's %gs base */
	cmp	%gs:0, %rcx
	jne	.Lfail11
	test	$15, %r12			/* every 16 rounds: a page mapped on first touch */
	jnz	.Lspin
	mov	%r13, %rax
	and	$(FXK_DEMAND_PAGES - 1), %rax
	shl	$12, %rax
	add	$FXK_USER_DEMAND, %rax
	mov	%r12, (%rax)
	cmp	%r12, (%rax)
	jne	.Lfail12
	inc	%r13
.Lspin:						/* spin, so that Linux's timer interrupts land in user code */
	mov	$3000, %ecx
1:	pause
	dec	%ecx
	jnz	1b
	movq	%xmm9, %rax
	movabs	$0x1122334455667788, %rcx
	cmp	%rcx, %rax
	jne	.Lfail13
	test	$255, %r12			/* every 256 rounds: yield, an upcall from a system call */
	jnz	.Lnext
	mov	$3, %eax
	syscall
.Lnext:
	dec	%r12
	jnz	.Lround
	xor	%eax, %eax			/* #UD comes back with rax = 0x55 */
	ud2
	cmp	$0x55, %eax
	jne	.Lfail14
	pop	%rax
	cmp	$0x5a5a, %rax
	jne	.Lfail15
	movq	%xmm15, %rax
	movabs	$0x0123456789abcdef, %rcx
	cmp	%rcx, %rax
	jne	.Lfail16
	xor	%edi, %edi
	jmp	.Lexit
.Lfail10: mov	$10, %edi
	jmp	.Lexit
.Lfail11: mov	$11, %edi
	jmp	.Lexit
.Lfail12: mov	$12, %edi
	jmp	.Lexit
.Lfail13: mov	$13, %edi
	jmp	.Lexit
.Lfail14: mov	$14, %edi
	jmp	.Lexit
.Lfail15: mov	$15, %edi
	jmp	.Lexit
.Lfail16: mov	$16, %edi
.Lexit:
	mov	$2, %eax
	syscall
	ud2
fxk_user_end:
