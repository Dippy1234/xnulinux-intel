/* SPDX-License-Identifier: GPL-2.0-only */
/* fki_run_on_stack(fn, arg, top): fn(arg) on another stack (x86_64), for Linux code called from a foreign stack. */
#include <linux/linkage.h>
#include <asm/nospec-branch.h>

	.text
SYM_FUNC_START(fki_run_on_stack)
	push	%rbp
	mov	%rsp, %rbp
	mov	%rdx, %rsp
	and	$-16, %rsp
	mov	%rdi, %rax
	mov	%rsi, %rdi
	CALL_NOSPEC rax
	mov	%rbp, %rsp
	pop	%rbp
	RET
SYM_FUNC_END(fki_run_on_stack)

/*
 * unsigned long fki_call_raw(fn, a, b, c, d, e): fn(a, b, c, d, e) for a kernel function found through kallsyms.
 * With kernel IBT on (Fedora, on CPUs that have it), an indirect call must land on ENDBR64, and these targets may
 * have none: Linux seals the ENDBR64 of functions it never calls through a pointer, and a kprobe's address is past
 * it. So fn is entered by pushing a return address and fn, then `ret`, which IBT does not check (as a retpoline).
 */
SYM_FUNC_START(fki_call_raw)
	push	%rbp
	mov	%rsp, %rbp
	mov	%rdi, %rax
	mov	%rsi, %rdi
	mov	%rdx, %rsi
	mov	%rcx, %rdx
	mov	%r8, %rcx
	mov	%r9, %r8
	lea	1f(%rip), %r11
	push	%r11
	push	%rax
	ANNOTATE_UNRET_SAFE
	ret
1:	pop	%rbp
	RET
SYM_FUNC_END(fki_call_raw)
