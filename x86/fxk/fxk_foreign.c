// SPDX-License-Identifier: GPL-2.0-only
/*
 * fxk's foreign kernel: everything here runs in the foreign world (GS base = this CPU's struct fxk_cpu, the foreign
 * CR3 and IDT). It calls no Linux function and touches no Linux per-CPU data: Linux runs only through fxk_upcall().
 * Built without the stack protector, tracing or sanitizers (the Makefile), which all reach for Linux's %gs.
 */
#include "fxk.h"

#define PTE_P	0x001ULL
#define PTE_W	0x002ULL
#define PTE_U	0x004ULL
#define PTE_NX	(1ULL << 63)

static __always_inline u64 f_rdtsc(void)
{
	u32 lo, hi;

	asm volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
	return ((u64)hi << 32) | lo;
}

static __always_inline u64 f_read_cr2(void)
{
	u64 v;

	asm volatile("mov %%cr2, %0" : "=r"(v));
	return v;
}

static __always_inline void f_invlpg(u64 va)
{
	asm volatile("invlpg (%0)" :: "r"(va) : "memory");
}

static __always_inline void f_sti(void) { asm volatile("sti" ::: "memory"); }
static __always_inline void f_cli(void) { asm volatile("cli" ::: "memory"); }
static __always_inline void f_pause(void) { asm volatile("pause" ::: "memory"); }

static void f_zero_page(u64 *p)
{
	int i;

	for (i = 0; i < 512; i++)
		((volatile u64 *)p)[i] = 0;
}

/* Every demand page goes away before a run, so that each run takes its page faults again */
static void f_unmap_demand(struct fxk_cpu *c)
{
	int i;

	for (i = 0; i < FXK_DEMAND_PAGES; i++) {
		if (!c->user_pt_b[i])
			continue;
		c->user_pt_b[i] = 0;
		f_invlpg(FXK_USER_DEMAND + i * 4096UL);
		f_zero_page(c->pool_va[i]);
	}
}

static void f_error(struct fxk_cpu *c, struct fxk_frame *f, u64 cr2)
{
	c->err++;
	c->err_vector = f->vector;
	c->err_code = f->errcode;
	c->err_rip = f->rip;
	c->err_cs = f->cs;
	c->err_cr2 = cr2;
}

int fxk_foreign_trap(struct fxk_cpu *c, struct fxk_frame *f)
{
	u64 cr2 = f->vector == 14 ? f_read_cr2() : 0;

	if (!(f->cs & 3)) {
		f_error(c, f, cr2);	/* the foreign kernel itself */
		return FXK_ACT_ABORT;
	}
	switch (f->vector) {
	case 14:	/* a demand page not mapped yet: map it */
		if (cr2 >= FXK_USER_DEMAND && cr2 < FXK_USER_DEMAND + FXK_DEMAND_PAGES * 4096UL && !(f->errcode & 1)) {
			u64 i = (cr2 - FXK_USER_DEMAND) >> 12;

			c->user_pt_b[i] = c->pool_pa[i] | PTE_P | PTE_W | PTE_U | PTE_NX;
			f_invlpg(cr2 & ~0xfffULL);
			c->pagefaults++;
			return FXK_ACT_RESUME;
		}
		break;
	case 6:		/* #UD: the program checks that it comes back with rax = 0x55 after its ud2 */
		c->uds++;
		f->rax = 0x55;
		f->rip += 2;
		return FXK_ACT_RESUME;
	case 1:		/* #DB: nothing set one on purpose */
		f->rflags &= ~0x100ULL;
		return FXK_ACT_RESUME;
	}
	f_error(c, f, cr2);
	return FXK_ACT_EXIT_ERR;
}

int fxk_foreign_syscall(struct fxk_cpu *c, struct fxk_frame *f)
{
	c->syscalls++;
	switch (f->rax) {
	case 1:		/* ping: n -> n + 1 */
		f->rax = f->rdi + 1;
		return FXK_ACT_RESUME;
	case 2:		/* exit(code) */
		c->exit_code = f->rdi;
		return FXK_ACT_EXIT;
	case 3:		/* yield: an upcall from a system call, with the user frame on the foreign stack */
		fxk_upcall(c, fxk_up_yield, c);
		f->rax = 0;
		return FXK_ACT_RESUME;
	}
	f->rax = -38ULL;	/* ENOSYS */
	return FXK_ACT_RESUME;
}

long fxk_foreign_main(struct fxk_cpu *c)
{
	struct fxk_uregs u;
	u64 t0, i;
	long rc;

	c->world_runs++;

	/* Interrupts on in the foreign kernel for a while: Linux takes its timer ticks from foreign kernel mode */
	t0 = f_rdtsc();
	f_sti();
	while (f_rdtsc() - t0 < c->tsc_per_ms * 3)
		f_pause();
	f_cli();
	c->kernel_window_ms += 3;

	/* Upcalls: one that only notes it came, one that sleeps in Linux until a deadline */
	fxk_upcall(c, fxk_up_note, c);
	fxk_upcall(c, fxk_up_idle, c);

	for (i = 0; i < c->runs_per_world && !*c->stop; i++) {
		f_unmap_demand(c);
		c->exit_code = ~0ULL;
		u.rip = FXK_USER_CODE;
		u.rsp = FXK_USER_STACK_TOP;
		u.rflags = 0x202;	/* IF: Linux's interrupts reach it from user mode */
		u.rdi = c->iters;
		u.gs = FXK_USER_TLS;
		u.fs = 0;
		rc = fxk_run_user(c, &u);
		c->user_runs++;
		if (rc || c->exit_code) {
			if (!rc)
				c->err++;
			return rc ? rc : -(long)(1000 + c->exit_code);
		}
		c->user_ok++;
	}
	return 0;
}
