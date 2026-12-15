/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fxk: a foreign x86_64 kernel small enough to read in one sitting, to prove the world switch that XNU will use
 * (docs/x86_64-port.md, milestone 1). It loads its own CR3 (Linux's kernel half grafted in, a window of its own at
 * top-level slot 256, its own user half), its own IDT and its own SYSCALL entry; runs a user program at ring 3 that
 * makes system calls, takes page faults and #UD, keeps SSE and %gs state; and hands every hardware interrupt that
 * arrives meanwhile to Linux, which keeps running on the same CPU.
 *
 * Shared by C and assembly: the offsets below are checked against the structs in fxk_main.c.
 */
#ifndef FXK_H
#define FXK_H

/* The foreign window: top-level slot 256 (the start of Linux's guard hole), the same VA on every CPU, its own pages. */
#define FXK_WIN_BASE		0xffff800000000000
#define FXK_PCPU_VA		FXK_WIN_BASE			/* pages 0..63: struct fxk_cpu indexed by Linux CPU id */
#define FXK_MAX_LCPUS		64
#define FXK_KSTACK_PAGES	8				/* 8 stack pages per CPU */
#define FXK_KSTACK_STRIDE	10				/* 1 guard + 8 stack + 1 guard */
#define FXK_KSTACK_TOP		(FXK_WIN_BASE + (FXK_MAX_LCPUS + 1 + FXK_KSTACK_PAGES) * 4096)

/* The user half */
#define FXK_USER_CODE		0x400000
#define FXK_USER_DEMAND		0x600000			/* FXK_DEMAND_PAGES pages, mapped on first touch */
#define FXK_DEMAND_PAGES	64
#define FXK_USER_TLS		0x700000			/* %gs base: one page, FXK_TLS_MAGIC at gs:0 */
#define FXK_USER_STACK_TOP	0x800000			/* 16 pages below */
#define FXK_TLS_MAGIC		0x21363253634f616d		/* "maOcS26!" */

/* Frame vectors that are not hardware vectors */
#define FXK_VEC_SYSCALL		0x100

/* What a foreign trap or system call handler asks the entry code to do */
#define FXK_ACT_RESUME		0	/* return to the interrupted context */
#define FXK_ACT_EXIT		1	/* the user program is done: fxk_run_user returns 0 */
#define FXK_ACT_EXIT_ERR	2	/* the user program faulted: fxk_run_user returns -EFAULT */
#define FXK_ACT_ABORT		3	/* the foreign kernel itself faulted: fxk_world_run returns -EIO */

/* struct fxk_cpu flags */
#define FXK_FL_IBT		1	/* swap IA32_S_CET (Linux enforces kernel IBT, the foreign code has no ENDBR) */
#define FXK_FL_SHSTK		2	/* zero IA32_U_CET before user code */
#define FXK_FL_PCID		4	/* Linux's CR3 goes back with NOFLUSH */
#define FXK_FL_UMIP		8	/* clear CR4.UMIP while the foreign world runs: its user code reads its IDT (sidt) */

/* struct fxk_cpu, as the assembly sees it */
#define FXK_C_SELF		0x000	/* this struct's Linux address */
#define FXK_C_LINUX_CR3		0x008
#define FXK_C_LINUX_GS		0x010
#define FXK_C_LINUX_LSTAR	0x018
#define FXK_C_LINUX_RSP		0x020	/* the kernel thread's stack pointer when it entered the foreign world */
#define FXK_C_LINUX_SP0		0x028
#define FXK_C_TSS_SP0		0x030	/* &TSS.RSP0 */
#define FXK_C_LINUX_SCET	0x038
#define FXK_C_FOR_CR3		0x040
#define FXK_C_FOR_LSTAR		0x048
#define FXK_C_TOS_PTR		0x050	/* &cpu_current_top_of_stack */
#define FXK_C_FOR_RSP		0x058	/* the foreign stack pointer while Linux runs */
#define FXK_C_FOR_SP0		0x060	/* TSS.RSP0 while the foreign world runs */
#define FXK_C_XSAVE		0x068
#define FXK_C_FLAGS		0x070
#define FXK_C_LINUX_KGS		0x078
#define FXK_C_LINUX_FS		0x080
#define FXK_C_SAVE_KGS		0x088
#define FXK_C_SAVE_FS		0x090
#define FXK_C_KSTACK_TOP	0x098
#define FXK_C_LINUX_IDTR	0x0a0	/* 10 bytes */
#define FXK_C_FOR_IDTR		0x0b0	/* 10 bytes */
#define FXK_C_KCTX		0x0c0	/* rbx rbp r12 r13 r14 r15 rsp */
#define FXK_C_LINUX_TOS		0x0f8
#define FXK_C_FOR_TOS		0x100
#define FXK_C_FWD_USER		0x108
#define FXK_C_FWD_KERNEL	0x110
#define FXK_C_FOR_GS		0x118	/* the foreign kernel's GS base (saved when Linux runs from its kernel mode) */
#define FXK_C_LINUX_XCR0	0x120
#define FXK_C_FOR_XCR0		0x128	/* the foreign kernel's own XCR0 (0 until it first runs: Linux's) */
#define FXK_C_FOR_CR0		0x130	/* the foreign CR0 while Linux runs (its TS bit: XNU's lazy FPU) */
#define FXK_C_FOR_IST7		0x138	/* TSS.IST7 while the foreign world runs (Linux leaves IST7 unused): XNU's fault stack */
#define FXK_C_LINUX_IST7	0x140
#define FXK_C_INJECT		0x148	/* set by fxk_after_irq: a foreign handler to enter, as if its vector had come */
#define FXK_C_FWD_CS		0x150	/* the interrupted foreign context's CS and RFLAGS (its stack is not Linux's to read) */
#define FXK_C_FWD_RFLAGS	0x158
#define FXK_C_SCRATCH		0x160	/* a word for a foreign entry or exit with no register free (XNU's, at its user boundary) */
#define FXK_C_FWD_RIP		0x168	/* the interrupted foreign context's RIP (for a profile) */
#define FXK_C_STOP		0x178	/* pointer to stop_all flag (checked in fxk_fwd_common) */

/* struct fxk_frame: general registers as pushed, then vector and error code, then the hardware frame */
#define FXK_F_RAX		0x070
#define FXK_F_VECTOR		0x078
#define FXK_F_ERR		0x080
#define FXK_F_RIP		0x088
#define FXK_F_CS		0x090
#define FXK_F_RFLAGS		0x098
#define FXK_F_RSP		0x0a0
#define FXK_F_SS		0x0a8
#define FXK_F_SIZE		0x0b0

/* struct fxk_uregs */
#define FXK_U_RIP		0x00
#define FXK_U_RSP		0x08
#define FXK_U_RFLAGS		0x10
#define FXK_U_RDI		0x18
#define FXK_U_GS		0x20
#define FXK_U_FS		0x28

#ifndef __ASSEMBLY__
#include <linux/types.h>

struct fxk_frame {
	u64 r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
	u64 vector, errcode, rip, cs, rflags, rsp, ss;
};

struct fxk_uregs {
	u64 rip, rsp, rflags, rdi, gs, fs;
};

struct fxk_cpu {
	/* the assembly's part (offsets above) */
	u64 self, linux_cr3, linux_gs, linux_lstar, linux_rsp, linux_sp0, tss_sp0, linux_scet;
	u64 for_cr3, for_lstar, tos_ptr, for_rsp, for_sp0, xsave, flags, linux_kgs;
	u64 linux_fs, save_kgs, save_fs, kstack_top;
	u8 linux_idtr[16];
	u8 for_idtr[16];
	u64 kctx[7];
	u64 linux_tos, for_tos;
	u64 fwd_user, fwd_kernel;
	u64 for_gs;
	u64 linux_xcr0, for_xcr0, for_cr0;
	u64 for_ist7, linux_ist7, inject, fwd_cs, fwd_rflags, scratch;
	u64 fwd_rip;

	/* C only */
	int cpu;
	const volatile int *stop;
	u64 tsc_per_ms;
	u64 iters, runs_per_world;
	u64 *user_pt_b;				/* Linux address of the page table for 0x600000-0x7fffff */
	u64 pool_pa[FXK_DEMAND_PAGES];
	u64 *pool_va[FXK_DEMAND_PAGES];

	u64 world_runs, user_runs, user_ok, syscalls, pagefaults, uds, upcalls, yields, kernel_window_ms;
	u64 last_vector, exit_code;
	u64 err, err_vector, err_code, err_rip, err_cs, err_cr2;

	/* a foreign kernel that is not fxk's own (x86/xnu86): where to enter it, and its console line */
	u64 entry, entry_arg;
	char logbuf[256];
	/* where a foreign kernel was when a watchdog NMI took it out (x86/xnu86) */
	u64 bail_rip, bail_rsp, bail_stack[16];
	/* XNU's local APIC timer and the IPIs it sent (x86/xnu86) */
	u64 timer_deadline, timer_sets, timer_fired, ipis, last_ipi;
	u64 timer_armed;	/* the deadline Linux's hrtimer for XNU's timer is set for (0: none) */
	/* a disk request of the foreign kernel's, for its upcall (x86/xnu86) */
	u64 disk_op, disk_len, disk_off;
	s64 disk_ret;
	/* a host call of the foreign kernel's, for its upcall (x86/xnu86) */
	u64 hc_len, hc_max;
	s64 hc_ret;
	/* SMP (x86/xnu86) */
	unsigned int xnu_cpu;
	u64 pending_ipis[4];	/* 256-bit bitmap of pending XNU IPI vectors */
	unsigned int ipi_target;
	unsigned int start_target;
	u64 start_entry, start_arg, start_cr3;
	/* a frame to or from Linux's xnu0, for its upcall (x86/xnu86) */
	u64 net_len;
	s64 net_ret;
	/* a byte channel's call (fki_chan_*), for its upcall */
	int chan_op;
	unsigned int chan_nr;
	u64 chan_len;
	s64 chan_ret;
};

/* fxk_world.S */
long fxk_world_run(struct fxk_cpu *c, long (*fn)(struct fxk_cpu *));
long fxk_run_user(struct fxk_cpu *c, struct fxk_uregs *u);
long fxk_upcall(struct fxk_cpu *c, void (*fn)(void *), void *arg);
void fxk_world_exit(long code) __attribute__((noreturn));
extern const u8 fxk_exc_stubs[], fxk_fwd_stubs[];
void fxk_syscall_entry(void);
void fxk_xnu_syscall_entry(void);
extern u64 fxk_xnu_lstar;
/* fxk_user.S */
extern const u8 fxk_user_start[], fxk_user_end[];
/* fxk_foreign.c: runs in the foreign world */
long fxk_foreign_main(struct fxk_cpu *c);
int fxk_foreign_trap(struct fxk_cpu *c, struct fxk_frame *f);
int fxk_foreign_syscall(struct fxk_cpu *c, struct fxk_frame *f);
/* fxk_main.c: Linux code the foreign world calls through fxk_upcall, or the entry code calls in Linux's world */
void fxk_up_note(void *p);
void fxk_up_idle(void *p);
void fxk_up_yield(void *p);
void fxk_after_irq(struct fxk_cpu *c, u64 vector);
#endif
#endif
