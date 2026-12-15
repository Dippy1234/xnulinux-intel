// SPDX-License-Identifier: GPL-2.0-only
/*
 * fxk, Linux's side: builds each CPU's foreign world (page tables, IDT, stacks, the user program) and runs it from a
 * kernel thread bound to that CPU, round after round, with Linux running on the same CPU in between and underneath.
 *
 *   insmod fki.ko && insmod fxk.ko [cpus=1,2] [seconds=10] [iters=1000] [runs=4]
 *
 * Every ~2 s and at the end each CPU reports its counters; "fxk: cpuN: done ... errors 0" is a pass.
 */
#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/sched.h>
#include <asm/desc.h>
#include <asm/nmi.h>
#include <asm/special_insns.h>
#include <asm/segment.h>
#include <asm/trapnr.h>
#include "fki.h"
#include "fxk.h"

#define PTE_P	0x001ULL
#define PTE_W	0x002ULL
#define PTE_U	0x004ULL
#define PTE_NX	(1ULL << 63)

static int cpus[8];
static int ncpus;
module_param_array(cpus, int, &ncpus, 0444);
MODULE_PARM_DESC(cpus, "CPUs to run a foreign world on (default: CPU 1, or 0 on a single CPU)");
static uint seconds = 10;
module_param(seconds, uint, 0444);
MODULE_PARM_DESC(seconds, "how long to run (0: until rmmod)");
static ulong iters = 1000;
module_param(iters, ulong, 0444);
MODULE_PARM_DESC(iters, "rounds of the user program per run");
static ulong runs = 4;
module_param(runs, ulong, 0444);
MODULE_PARM_DESC(runs, "user program runs per entry into the foreign world");

/* The assembly's view of the structs (fxk.h) */
#define AT(f, o) static_assert(offsetof(struct fxk_cpu, f) == (o))
AT(self, FXK_C_SELF); AT(linux_cr3, FXK_C_LINUX_CR3); AT(linux_gs, FXK_C_LINUX_GS); AT(linux_lstar, FXK_C_LINUX_LSTAR);
AT(linux_rsp, FXK_C_LINUX_RSP); AT(linux_sp0, FXK_C_LINUX_SP0); AT(tss_sp0, FXK_C_TSS_SP0);
AT(linux_scet, FXK_C_LINUX_SCET); AT(for_cr3, FXK_C_FOR_CR3); AT(for_lstar, FXK_C_FOR_LSTAR); AT(tos_ptr, FXK_C_TOS_PTR);
AT(for_rsp, FXK_C_FOR_RSP); AT(for_sp0, FXK_C_FOR_SP0); AT(xsave, FXK_C_XSAVE); AT(flags, FXK_C_FLAGS);
AT(linux_kgs, FXK_C_LINUX_KGS); AT(linux_fs, FXK_C_LINUX_FS); AT(save_kgs, FXK_C_SAVE_KGS); AT(save_fs, FXK_C_SAVE_FS);
AT(kstack_top, FXK_C_KSTACK_TOP); AT(linux_idtr, FXK_C_LINUX_IDTR); AT(for_idtr, FXK_C_FOR_IDTR); AT(kctx, FXK_C_KCTX);
AT(linux_tos, FXK_C_LINUX_TOS); AT(for_tos, FXK_C_FOR_TOS); AT(fwd_user, FXK_C_FWD_USER); AT(fwd_kernel, FXK_C_FWD_KERNEL); AT(for_gs, FXK_C_FOR_GS);
AT(linux_xcr0, FXK_C_LINUX_XCR0); AT(for_xcr0, FXK_C_FOR_XCR0); AT(for_cr0, FXK_C_FOR_CR0);
AT(for_ist7, FXK_C_FOR_IST7); AT(linux_ist7, FXK_C_LINUX_IST7); AT(inject, FXK_C_INJECT); AT(fwd_cs, FXK_C_FWD_CS); AT(fwd_rflags, FXK_C_FWD_RFLAGS); AT(scratch, FXK_C_SCRATCH); AT(fwd_rip, FXK_C_FWD_RIP);
static_assert(offsetof(struct fxk_frame, rax) == FXK_F_RAX);
static_assert(offsetof(struct fxk_frame, vector) == FXK_F_VECTOR);
static_assert(offsetof(struct fxk_frame, cs) == FXK_F_CS);
static_assert(offsetof(struct fxk_frame, ss) == FXK_F_SS);
static_assert(sizeof(struct fxk_frame) == FXK_F_SIZE);
static_assert(offsetof(struct fxk_uregs, fs) == FXK_U_FS);
static_assert(sizeof(struct fxk_cpu) <= PAGE_SIZE);

static volatile int fxk_stop;
static gate_desc *fxk_idt;

/* NMIs no one else claimed (a test injects them): where did each land? Linux's NMI code tells by the CR3 it finds. */
static atomic_t nmi_foreign_user, nmi_foreign_kernel, nmi_linux;
static u64 fxk_foreign_cr3[8];
static bool fxk_nmi_registered;

static int fxk_nmi(unsigned int type, struct pt_regs *regs)
{
	u64 cr3 = __read_cr3() & CR3_ADDR_MASK;
	int i;

	for (i = 0; i < ARRAY_SIZE(fxk_foreign_cr3); i++)
		if (fxk_foreign_cr3[i] && cr3 == fxk_foreign_cr3[i]) {
			atomic_inc(user_mode(regs) ? &nmi_foreign_user : &nmi_foreign_kernel);
			return NMI_HANDLED;
		}
	atomic_inc(&nmi_linux);
	return NMI_HANDLED;
}

/* What one CPU's foreign world owns */
struct fxk_res {
	struct fxk_cpu *c;
	void *thread;
	int cpu;
	u64 *pml4, *pdpt_w, *pd_w, *pt_w, *pdpt_u, *pd_u, *pt_a, *pt_b, *code, *tls;
	struct page *kstack, *ustack, *xsave, *nmi_stack;
	unsigned int xsave_order;
	long result;
	bool done;
};
static struct fxk_res res[8];

#define KSTACK_ORDER	3	/* FXK_KSTACK_PAGES */
#define USTACK_ORDER	4	/* 16 pages */
#define NMI_STACK_ORDER	2	/* Linux's entry stack for NMIs taken in foreign user mode */

static u64 *zpage(void)
{
	return (u64 *)get_zeroed_page(GFP_KERNEL);
}

static void fxk_report(struct fxk_cpu *c, const char *what)
{
	pr_info("fxk: cpu%d: %s: worlds %llu, user runs %llu ok %llu, syscalls %llu, page faults %llu, #UD %llu, upcalls %llu, yields %llu, interrupts to Linux from user %llu / from kernel %llu (last vector %#llx), errors %llu\n",
		c->cpu, what, c->world_runs, c->user_runs, c->user_ok, c->syscalls, c->pagefaults, c->uds, c->upcalls,
		c->yields, c->fwd_user, c->fwd_kernel, c->last_vector, c->err);
	if (c->err)
		pr_info("fxk: cpu%d: last error: vector %llu error code %#llx at %#llx (cs %#llx) cr2 %#llx, exit code %lld\n",
			c->cpu, c->err_vector, c->err_code, c->err_rip, c->err_cs, c->err_cr2, (long long)c->exit_code);
}

/* ---- called in Linux's world from the foreign world ---- */

void fxk_up_note(void *p)
{
	struct fxk_cpu *c = p;

	c->upcalls++;
	if (c->world_runs == 1)
		pr_info("fxk: cpu%d: first upcall from the foreign world (on CPU %d, interrupts %s)\n", c->cpu,
			smp_processor_id(), irqs_disabled() ? "off" : "on");
}

void fxk_up_idle(void *p)
{
	struct fxk_cpu *c = p;

	c->upcalls++;
	fki_idle_until(fki_counter() + c->tsc_per_ms, 1000000, NULL);
}

void fxk_up_yield(void *p)
{
	struct fxk_cpu *c = p;

	c->upcalls++;
	c->yields++;
	fki_yield();
}

/* After Linux took a hardware interrupt for the foreign world: let it switch tasks if it wants this CPU */
void fxk_after_irq(struct fxk_cpu *c, u64 vector)
{
	bool resched = need_resched();

#ifdef TIF_NEED_RESCHED_LAZY
	resched |= test_thread_flag(TIF_NEED_RESCHED_LAZY);
#endif
	c->last_vector = vector;
	if (resched) {
		c->yields++;
		fki_yield();
	}
}

/* ---- building a foreign world ---- */

static void fxk_build_idt(void)
{
	struct desc_ptr dt;
	gate_desc *lin;
	int v;

	store_idt(&dt);
	lin = (gate_desc *)dt.address;
	for (v = 0; v < 256; v++) {
		/* Linux's own gates, on Linux's IST stacks: NMI, #DF, #MC (and #VE, #VC in confidential guests) */
		if (v == X86_TRAP_NMI || v == X86_TRAP_DF || v == X86_TRAP_MC || v == X86_TRAP_VE || v == X86_TRAP_VC) {
			if ((v + 1) * 16 - 1 <= dt.size)
				fxk_idt[v] = lin[v];
			continue;
		}
		if (v < 32)
			pack_gate(&fxk_idt[v], GATE_INTERRUPT, (unsigned long)fxk_exc_stubs + 16 * v,
				  v == X86_TRAP_BP ? 3 : 0, 0, __KERNEL_CS);
		else
			pack_gate(&fxk_idt[v], GATE_INTERRUPT, (unsigned long)fxk_fwd_stubs + 16 * v, 0, 0, __KERNEL_CS);
	}
}

static void fxk_free_cpu(struct fxk_res *r)
{
	struct fxk_cpu *c = r->c;
	int i;

	if (c) {
		for (i = 0; i < FXK_DEMAND_PAGES; i++)
			if (c->pool_va[i])
				free_page((unsigned long)c->pool_va[i]);
		free_page((unsigned long)c);
	}
	free_page((unsigned long)r->pml4);
	free_page((unsigned long)r->pdpt_w);
	free_page((unsigned long)r->pd_w);
	free_page((unsigned long)r->pt_w);
	free_page((unsigned long)r->pdpt_u);
	free_page((unsigned long)r->pd_u);
	free_page((unsigned long)r->pt_a);
	free_page((unsigned long)r->pt_b);
	free_page((unsigned long)r->code);
	free_page((unsigned long)r->tls);
	if (r->kstack)
		__free_pages(r->kstack, KSTACK_ORDER);
	if (r->ustack)
		__free_pages(r->ustack, USTACK_ORDER);
	if (r->xsave)
		__free_pages(r->xsave, r->xsave_order);
	if (r->nmi_stack)
		__free_pages(r->nmi_stack, NMI_STACK_ORDER);
	memset(r, 0, sizeof(*r));
}

static int fxk_setup_cpu(struct fxk_res *r, int cpu, const struct fki_x86_host *h, unsigned long caps)
{
	struct fxk_cpu *c;
	struct desc_ptr *idtr;
	u8 *xs;
	int i;

	r->cpu = cpu;
	r->c = c = (struct fxk_cpu *)zpage();
	r->pml4 = zpage();
	r->pdpt_w = zpage();
	r->pd_w = zpage();
	r->pt_w = zpage();
	r->pdpt_u = zpage();
	r->pd_u = zpage();
	r->pt_a = zpage();
	r->pt_b = zpage();
	r->code = zpage();
	r->tls = zpage();
	r->kstack = alloc_pages(GFP_KERNEL | __GFP_ZERO, KSTACK_ORDER);
	r->ustack = alloc_pages(GFP_KERNEL | __GFP_ZERO, USTACK_ORDER);
	r->xsave_order = get_order(h->xsave_size);
	r->xsave = alloc_pages(GFP_KERNEL | __GFP_ZERO, r->xsave_order);
	r->nmi_stack = alloc_pages(GFP_KERNEL | __GFP_ZERO, NMI_STACK_ORDER);
	if (!c || !r->pml4 || !r->pdpt_w || !r->pd_w || !r->pt_w || !r->pdpt_u || !r->pd_u || !r->pt_a || !r->pt_b ||
	    !r->code || !r->tls || !r->kstack || !r->ustack || !r->xsave || !r->nmi_stack)
		return -ENOMEM;
	for (i = 0; i < FXK_DEMAND_PAGES; i++) {
		c->pool_va[i] = zpage();
		if (!c->pool_va[i])
			return -ENOMEM;
		c->pool_pa[i] = __pa(c->pool_va[i]);
	}

	/* Linux's kernel half, so that Linux, this module and the kernel thread's stack stay mapped */
	fki_x86_kernel_top(&r->pml4[256]);
	if (r->pml4[256])
		return -EBUSY;

	/* The window (slot 256): this CPU's struct fxk_cpu at pt_w[cpu], a guard page, the foreign kernel stack */
	if (cpu >= FXK_MAX_LCPUS)
		return -EINVAL;
	r->pml4[256] = __pa(r->pdpt_w) | PTE_P | PTE_W;
	r->pdpt_w[0] = __pa(r->pd_w) | PTE_P | PTE_W;
	r->pd_w[0] = __pa(r->pt_w) | PTE_P | PTE_W;
	r->pt_w[cpu] = __pa(c) | PTE_P | PTE_W | PTE_NX;
	for (i = 0; i < FXK_KSTACK_PAGES; i++)
		r->pt_w[FXK_MAX_LCPUS + 1 + i] = (page_to_phys(r->kstack) + i * PAGE_SIZE) | PTE_P | PTE_W | PTE_NX;

	/* The user half: code at 4 MiB, demand pages at 6 MiB, TLS page at 7 MiB, stack below 8 MiB */
	r->pml4[0] = __pa(r->pdpt_u) | PTE_P | PTE_W | PTE_U;
	r->pdpt_u[0] = __pa(r->pd_u) | PTE_P | PTE_W | PTE_U;
	r->pd_u[FXK_USER_CODE >> 21] = __pa(r->pt_a) | PTE_P | PTE_W | PTE_U;
	r->pd_u[FXK_USER_DEMAND >> 21] = __pa(r->pt_b) | PTE_P | PTE_W | PTE_U;
	memcpy(r->code, fxk_user_start, fxk_user_end - fxk_user_start);
	r->pt_a[0] = __pa(r->code) | PTE_P | PTE_U;
	r->tls[0] = FXK_TLS_MAGIC;
	r->pt_b[(FXK_USER_TLS - FXK_USER_DEMAND) >> 12] = __pa(r->tls) | PTE_P | PTE_W | PTE_U | PTE_NX;
	for (i = 0; i < 16; i++)
		r->pt_b[((FXK_USER_STACK_TOP - FXK_USER_DEMAND) >> 12) - 16 + i] =
			(page_to_phys(r->ustack) + i * PAGE_SIZE) | PTE_P | PTE_W | PTE_U | PTE_NX;

	c->self = (u64)c;
	c->for_gs = (u64)c;
	c->cpu = cpu;
	c->stop = &fxk_stop;
	c->iters = iters;
	c->runs_per_world = runs;
	c->tsc_per_ms = fki_counter_frequency() / 1000;
	c->user_pt_b = r->pt_b;
	c->for_cr3 = __pa(r->pml4);
	c->for_lstar = (u64)fxk_syscall_entry;
	c->kstack_top = FXK_KSTACK_TOP;
	c->for_sp0 = FXK_KSTACK_TOP;
	c->for_tos = (u64)page_address(r->nmi_stack) + (PAGE_SIZE << NMI_STACK_ORDER);
	idtr = (struct desc_ptr *)c->for_idtr;
	idtr->size = 256 * 16 - 1;
	idtr->address = (unsigned long)fxk_idt;
	xs = page_address(r->xsave);
	*(u32 *)(xs + 24) = 0x1f80;	/* MXCSR: exceptions masked, as after reset */
	c->xsave = (u64)xs;
	if (caps & FKI_CAP_X86_IBT)
		c->flags |= FXK_FL_IBT;
	if (caps & FKI_CAP_X86_SHSTK)
		c->flags |= FXK_FL_SHSTK;
	if (caps & FKI_CAP_X86_PCID)
		c->flags |= FXK_FL_PCID;
	return 0;
}

static int fxk_thread(void *p)
{
	struct fxk_res *r = p;
	struct fxk_cpu *c = r->c;
	struct fki_x86_host h;
	unsigned long next_report = jiffies + 2 * HZ;
	unsigned long end = jiffies + (unsigned long)seconds * HZ;
	long rc;

	/* What only this CPU can say: where its TSS.RSP0 and top-of-stack word are */
	preempt_disable();
	rc = fki_x86_host(&h);
	preempt_enable();
	if (rc) {
		pr_err("fxk: cpu%d: no host state (%ld)\n", c->cpu, rc);
		goto out;
	}
	c->tss_sp0 = h.tss_sp0;
	c->tos_ptr = h.top_of_stack;
	pr_info("fxk: cpu%d: foreign world: CR3 %#llx, window %#lx, IDT %px, %llu-byte XSAVE\n", c->cpu, c->for_cr3,
		FXK_WIN_BASE, fxk_idt, h.xsave_size);

	while (!fki_thread_should_stop() && !READ_ONCE(fxk_stop)) {
		unsigned long cookie = fki_enter(NULL, NULL);

		rc = fxk_world_run(c, fxk_foreign_main);
		fki_leave(cookie, NULL);
		if (rc)
			break;
		if (time_after(jiffies, next_report)) {
			fxk_report(c, "running");
			next_report += 2 * HZ;
		}
		if (seconds && time_after(jiffies, end))
			break;
		cond_resched();
	}
out:
	r->result = rc;
	r->done = true;
	fxk_report(c, rc ? "FAILED" : "done");
	if (rc)
		pr_err("fxk: cpu%d: the foreign world returned %ld\n", c->cpu, rc);
	while (!fki_thread_should_stop())
		fki_msleep(100);
	return 0;
}

static void fxk_cleanup(void)
{
	int i;

	WRITE_ONCE(fxk_stop, 1);
	for (i = 0; i < ARRAY_SIZE(res); i++)
		if (res[i].thread)
			fki_thread_stop(res[i].thread);
	if (fxk_nmi_registered) {
		unregister_nmi_handler(NMI_UNKNOWN, "fxk");
		fxk_nmi_registered = false;
		pr_info("fxk: unclaimed NMIs: %d in foreign user mode, %d in the foreign kernel, %d in Linux\n",
			atomic_read(&nmi_foreign_user), atomic_read(&nmi_foreign_kernel), atomic_read(&nmi_linux));
	}
	for (i = 0; i < ARRAY_SIZE(res); i++)
		fxk_free_cpu(&res[i]);
	free_page((unsigned long)fxk_idt);
	fxk_idt = NULL;
}

static int __init fxk_init(void)
{
	unsigned long caps = fki_caps();
	struct fki_x86_host h;
	int i, err;

	if (!(caps & FKI_CAP_X86_64))
		return -ENODEV;
	preempt_disable();
	err = fki_x86_host(&h);
	preempt_enable();
	if (err)
		return err;
	if (!(h.top_level_free & 1)) {
		pr_err("fxk: top-level slot 256 is in use here; the window needs it\n");
		return -EBUSY;
	}
	if (ncpus == 0) {
		cpus[0] = num_online_cpus() > 1 ? 1 : 0;
		ncpus = 1;
	}
	fxk_idt = (gate_desc *)get_zeroed_page(GFP_KERNEL);
	if (!fxk_idt)
		return -ENOMEM;
	fxk_build_idt();
	pr_info("fxk: caps %#lx, XCR0 %#llx, TSC %llu Hz, %d CPU(s), %u s\n", caps, h.xcr0, h.tsc_hz, ncpus, seconds);
	for (i = 0; i < ncpus; i++) {
		if (cpus[i] < 0 || cpus[i] >= nr_cpu_ids || !cpu_online(cpus[i])) {
			err = -EINVAL;
			goto fail;
		}
		err = fxk_setup_cpu(&res[i], cpus[i], &h, caps);
		if (err)
			goto fail;
		fxk_foreign_cr3[i] = res[i].c->for_cr3;
	}
	fxk_nmi_registered = !register_nmi_handler(NMI_UNKNOWN, fxk_nmi, 0, "fxk");
	for (i = 0; i < ncpus; i++) {
		res[i].thread = fki_thread_start(fxk_thread, &res[i], cpus[i], "fxk");
		if (!res[i].thread) {
			err = -ENOMEM;
			goto fail;
		}
	}
	return 0;
fail:
	fxk_cleanup();
	return err;
}

static void __exit fxk_exit(void)
{
	fxk_cleanup();
}

module_init(fxk_init);
module_exit(fxk_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("xnulinux x86_64 world-switch proof: a small foreign kernel next to Linux");
