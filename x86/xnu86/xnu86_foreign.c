// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu86's code that runs in the foreign world, next to XNU: entering XNU, the host functions XNU calls
 * (struct xnulinux_x86_host), and the trap handlers of the world switch's IDT. No Linux function and no Linux per-CPU
 * data here (the Makefile builds it without the stack protector, tracing or sanitizers); Linux runs through fxk_upcall.
 */
#include "fxk.h"
#include "xnulinux_x86_host.h"

extern struct fxk_cpu *xnu86_cpus[16];	/* xnu86_main.c, mapped in both worlds */
extern unsigned int xnu86_ncpus;

void xnu86_up_log(void *p);	/* xnu86_main.c */
void xnu86_up_disk(void *p);
void xnu86_up_hostcall(void *p);
void xnu86_up_net_send(void *p);
void xnu86_up_net_recv(void *p);
void xnu86_up_chan(void *p);
void xnu86_up_timer(void *p);
void xnu86_up_idle(void *p);
void xnu86_up_ipi(void *p);
void xnu86_up_start_cpu(void *p);
void xnu86_up_sync_cpu(void *p);
long xnu86_enter(struct fxk_cpu *c);
void xnu86_host_puts(const char *line);
void xnu86_host_stop(unsigned long long code) __attribute__((noreturn));
void xnu86_bail(void);
void xnu86_host_set_timer(unsigned long long tsc_deadline);
void xnu86_host_idle(void);
void xnu86_host_send_ipi(unsigned int cpu, unsigned int icr);
long long xnu86_host_disk_io(int op, unsigned long long length, unsigned long long offset);
long long xnu86_host_call(unsigned long long len, unsigned long long max);
long long xnu86_host_net_send(unsigned long long length);
long long xnu86_host_net_recv(void);
long long xnu86_host_chan(int op, unsigned int channel, unsigned long long length);
void xnu86_host_set_syscall(unsigned long long entry);
unsigned int xnu86_host_cpu_id(void);
void xnu86_host_set_kernel_gs(unsigned long long gs);
void xnu86_host_set_fault_stack(unsigned long long stack_top);
void xnu86_host_start_cpu(unsigned int cpu_num, unsigned long long entry, unsigned long long arg,
			  unsigned long long cr3);

/* This CPU's struct fxk_cpu, through the world switch's window indexed by Linux CPU id (RDPID) */
static __always_inline struct fxk_cpu *f_cpu(void)
{
	u64 id;

	asm volatile("rdpid %0" : "=r"(id));
	return *(struct fxk_cpu * volatile *)(FXK_PCPU_VA + ((id & 0xfffULL) << 12));
}

static __always_inline u64 f_read_cr2(void)
{
	u64 v;

	asm volatile("mov %%cr2, %0" : "=r"(v));
	return v;
}

/* The world switch's entry: XNU's vstart(boot args) or hosted_slave_pstart(cpu_num) */
long xnu86_enter(struct fxk_cpu *c)
{
	void (*entry_fn)(u64 arg) = (void (*)(u64))c->entry;

	entry_fn(c->entry_arg);
	return -2000;
}

/* Interrupts must be disabled before calling f_cpu(), so preemption cannot migrate CPUs mid-call. */
static __always_inline unsigned long f_irq_save(void)
{
	unsigned long flags;

	asm volatile("pushf; pop %0; cli" : "=r"(flags) : : "memory");
	return flags;
}

static __always_inline void f_irq_restore(unsigned long flags)
{
	if (flags & 0x200)
		asm volatile("sti" : : : "memory");
}

unsigned int xnu86_host_cpu_id(void)
{
	return f_cpu()->xnu_cpu;
}

void xnu86_host_set_kernel_gs(unsigned long long gs)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();

	c->for_gs = gs;
	asm volatile("wrgsbase %0" : : "r"(gs) : "memory");
	/* Upcall syncs PER_CPU_VAR(fxk_xnu_for_gs) in fxk_to_foreign on this CPU */
	fxk_upcall(c, xnu86_up_sync_cpu, c);
	f_irq_restore(flags);
}

void xnu86_host_set_fault_stack(unsigned long long stack_top)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();

	c->for_ist7 = stack_top;
	/* Upcall immediately loads TSS.IST7 in fxk_to_foreign on this CPU */
	fxk_upcall(c, xnu86_up_sync_cpu, c);
	f_irq_restore(flags);
}

void xnu86_host_start_cpu(unsigned int cpu_num, unsigned long long entry, unsigned long long arg,
			  unsigned long long cr3)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();

	c->start_target = cpu_num;
	c->start_entry = entry;
	c->start_arg = arg;
	c->start_cr3 = cr3;
	fxk_upcall(c, xnu86_up_start_cpu, c);
	f_irq_restore(flags);
}

void xnu86_host_puts(const char *line)
{
	char tmp[256];
	unsigned long flags;
	struct fxk_cpu *c;
	unsigned int i, j;

	for (i = 0; i < sizeof(tmp) - 1 && line[i]; i++)
		tmp[i] = line[i];
	while (i > 0 && tmp[i - 1] == '\n')
		i--;
	tmp[i] = 0;

	flags = f_irq_save();
	c = f_cpu();
	for (j = 0; j <= i; j++)
		c->logbuf[j] = tmp[j];
	fxk_upcall(c, xnu86_up_log, c);
	f_irq_restore(flags);
}

long long xnu86_host_disk_io(int op, unsigned long long length, unsigned long long offset)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();
	long long ret;

	c->disk_op = op;
	c->disk_len = length;
	c->disk_off = offset;
	fxk_upcall(c, xnu86_up_disk, c);
	ret = c->disk_ret;
	f_irq_restore(flags);
	return ret;
}

long long xnu86_host_call(unsigned long long len, unsigned long long max)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();
	long long ret;

	c->hc_len = len;
	c->hc_max = max;
	fxk_upcall(c, xnu86_up_hostcall, c);
	ret = c->hc_ret;
	f_irq_restore(flags);
	return ret;
}

long long xnu86_host_net_send(unsigned long long length)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();
	long long ret;

	c->net_len = length;
	fxk_upcall(c, xnu86_up_net_send, c);
	ret = c->net_ret;
	f_irq_restore(flags);
	return ret;
}

long long xnu86_host_chan(int op, unsigned int channel, unsigned long long length)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();
	long long ret;

	c->chan_op = op;
	c->chan_nr = channel;
	c->chan_len = length;
	fxk_upcall(c, xnu86_up_chan, c);
	ret = c->chan_ret;
	f_irq_restore(flags);
	return ret;
}

long long xnu86_host_net_recv(void)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();
	long long ret;

	fxk_upcall(c, xnu86_up_net_recv, c);
	ret = c->net_ret;
	f_irq_restore(flags);
	return ret;
}

void xnu86_host_stop(unsigned long long code)
{
	asm volatile("cli" : : : "memory");
	fxk_world_exit((long)code);
}

/*
 * XNU's timer (xnu86_main.c delivers it): a deadline earlier than the one Linux's hrtimer is set for needs the hrtimer
 * moved now, through an upcall; a later one waits for the hrtimer's interrupt, which arms it again.
 */
static inline u64 f_rdtsc(void)
{
	u32 lo, hi;

	asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((u64)hi << 32) | lo;
}

void xnu86_host_set_timer(unsigned long long tsc_deadline)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();

	c->timer_deadline = tsc_deadline;
	c->timer_sets++;
	if (tsc_deadline && (!c->timer_armed || tsc_deadline < c->timer_armed || c->timer_armed <= f_rdtsc()))
		fxk_upcall(c, xnu86_up_timer, c);
	f_irq_restore(flags);
}

/* XNU's machine_idle: Linux waits for it (xnu86_up_idle) */
void xnu86_host_idle(void)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();

	fxk_upcall(c, xnu86_up_idle, c);
	if (c->stop && *c->stop)
		fxk_world_exit(-62);
	f_irq_restore(flags);
}

void xnu86_host_send_ipi(unsigned int cpu, unsigned int icr)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();
	unsigned int dm = icr & 0x700;
	unsigned int sh = (icr >> 18) & 3;
	unsigned int vec = icr & 0xff;
	unsigned int i;

	c->ipis++;
	c->last_ipi = ((u64)cpu << 32) | icr;
	if (dm == 0x500 || dm == 0x600) {	/* INIT / STARTUP: start_cpu handles AP bring-up */
		f_irq_restore(flags);
		return;
	}
	if (vec < 32) {
		f_irq_restore(flags);
		return;
	}
	if (sh == 0) {
		if (cpu >= xnu86_ncpus || !xnu86_cpus[cpu]) {
			f_irq_restore(flags);
			return;
		}
		__sync_fetch_and_or(&xnu86_cpus[cpu]->pending_ipis[vec >> 6], 1ULL << (vec & 63));
		c->ipi_target = cpu;
	} else if (sh == 1) {
		__sync_fetch_and_or(&c->pending_ipis[vec >> 6], 1ULL << (vec & 63));
		c->ipi_target = c->xnu_cpu;
	} else {
		for (i = 0; i < xnu86_ncpus; i++) {
			if (sh == 3 && i == c->xnu_cpu)
				continue;
			if (xnu86_cpus[i])
				__sync_fetch_and_or(&xnu86_cpus[i]->pending_ipis[vec >> 6], 1ULL << (vec & 63));
		}
		c->ipi_target = ~0U;
	}
	fxk_upcall(c, xnu86_up_ipi, c);
	f_irq_restore(flags);
}

/* XNU's SYSCALL entry: IA32_LSTAR points to fxk_xnu_syscall_entry which swaps GS via Linux per-CPU and jumps to entry */
void xnu86_host_set_syscall(unsigned long long entry)
{
	unsigned long flags = f_irq_save();
	struct fxk_cpu *c = f_cpu();
	u64 tramp = (u64)fxk_xnu_syscall_entry;

	fxk_xnu_lstar = entry;
	c->for_lstar = tramp;
	asm volatile("wrmsr" : : "c"(0xc0000082), "a"((u32)tramp), "d"((u32)(tramp >> 32)) : "memory");
	f_irq_restore(flags);
}

/* Where the watchdog's NMI sends a foreign kernel that did not come back in time (xnu86_main.c) */
void xnu86_bail(void)
{
	fxk_world_exit(-62);	/* -ETIME */
}

static void f_error(struct fxk_cpu *c, struct fxk_frame *f, u64 cr2)
{
	c->err++;
	c->err_vector = f->vector;
	c->err_code = f->errcode;
	c->err_rip = f->rip;
	c->err_cs = f->cs;
	c->err_cr2 = cr2;
	if (!(f->cs & 3)) {
		/* XNU's kernel stack at the fault, for a backtrace (its frames: saved rbp, return address) */
		const u64 *sp = (const u64 *)f->rsp;
		unsigned int i;

		c->bail_rip = f->rip;
		c->bail_rsp = f->rsp;
		for (i = 0; i < sizeof(c->bail_stack) / sizeof(c->bail_stack[0]); i++)
			c->bail_stack[i] = sp[i];
	}
}

/* Until XNU has its own IDT: any exception ends the run, with where it happened */
int fxk_foreign_trap(struct fxk_cpu *c, struct fxk_frame *f)
{
	f_error(c, f, f->vector == 14 ? f_read_cr2() : 0);
	return (f->cs & 3) ? FXK_ACT_EXIT_ERR : FXK_ACT_ABORT;
}

int fxk_foreign_syscall(struct fxk_cpu *c, struct fxk_frame *f)
{
	f_error(c, f, 0);
	return FXK_ACT_EXIT_ERR;
}
