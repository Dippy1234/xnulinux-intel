// SPDX-License-Identifier: GPL-2.0-only
/*
 * Foreign kernel interface: native x86_64 (ring 0) backend.
 *
 * The x86_64 foreign world (docs/x86_64-port.md) keeps Linux's GDT and TSS loaded and Linux's kernel half mapped, and
 * swaps CR3 (user half and its own top-level slots), the IDT, IA32_LSTAR and the GS base while it runs. Everything
 * here is what Linux must lend it for that: the host state of a CPU, the kernel half's top-level entries, the FPU,
 * memory, the TSC. The world switch itself belongs to the foreign module (as world.S does on arm64).
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/efi.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/irqflags.h>
#include <linux/kprobes.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/smp.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <asm/cpufeature.h>
#if __has_include(<asm/cpuid/api.h>)
#include <asm/cpuid/api.h>	/* cpuid(), cpuid_count(): their own header since 6.15, no longer pulled in by processor.h in 7.3 */
#endif
#include <asm/desc.h>
#include <asm/fpu/api.h>
#include <asm/fpu/xcr.h>
#include <asm/msr.h>
#include <asm/pgtable.h>
#include <asm/processor.h>
#include <asm/segment.h>
#include <asm/special_insns.h>
#include <asm/tlbflush.h>
#include <asm/tsc.h>

#ifndef rdmsrq	/* before 6.16 the 64-bit MSR accessors were rdmsrl/wrmsrl */
#define rdmsrq(msr, val) rdmsrl(msr, val)
#endif

unsigned long fki_caps(void)
{
	unsigned long caps = FKI_CAP_X86_64;

	if (cpu_feature_enabled(X86_FEATURE_IBT))
		caps |= FKI_CAP_X86_IBT;
#ifdef X86_FEATURE_USER_SHSTK
	if (cpu_feature_enabled(X86_FEATURE_USER_SHSTK))
		caps |= FKI_CAP_X86_SHSTK;
#endif
	if (cpu_feature_enabled(X86_FEATURE_PCID) && (__read_cr4() & X86_CR4_PCIDE))
		caps |= FKI_CAP_X86_PCID;
	if (cpu_feature_enabled(X86_FEATURE_OSPKE))
		caps |= FKI_CAP_X86_PKU;
	return caps;
}
EXPORT_SYMBOL(fki_caps);

int fki_cpu_id(void)
{
	return smp_processor_id();
}
EXPORT_SYMBOL(fki_cpu_id);

/*
 * Out-of-tree form: set_memory_x() and the contiguous allocators are not exported; found once through kallsyms and
 * called with fki_call_raw() (fki_x86_stack.S), which kernel IBT lets through.
 */
unsigned long fki_call_raw(unsigned long fn, unsigned long a, unsigned long b, unsigned long c, unsigned long d,
			   unsigned long e);
static unsigned long p_lookup, p_set_memory_x, p_set_memory_nx, p_alloc_contig, p_free_contig;
static unsigned long p_cma_alloc, p_cma_release, p_efi_mem_type;
struct cma;
static struct cma **p_cma_area;
static unsigned long p_top_of_stack;	/* the per-CPU cpu_current_top_of_stack (not exported) */

static unsigned long fki_lookup(const char *name)
{
	return fki_call_raw(p_lookup, (unsigned long)name, 0, 0, 0, 0);
}

static int set_memory_x_(unsigned long addr, int n)
{
	return (int)fki_call_raw(p_set_memory_x, addr, n, 0, 0, 0);
}

static int set_memory_nx_(unsigned long addr, int n)
{
	return (int)fki_call_raw(p_set_memory_nx, addr, n, 0, 0, 0);
}

static struct page *alloc_contig_(unsigned long nr, gfp_t gfp, int nid)
{
	return (struct page *)fki_call_raw(p_alloc_contig, nr, (unsigned long)gfp, nid, 0, 0);
}

static void free_contig_(unsigned long pfn, unsigned long nr)
{
	fki_call_raw(p_free_contig, pfn, nr, 0, 0, 0);
}

static struct page *cma_alloc_(unsigned long count, unsigned int align)
{
	return (struct page *)fki_call_raw(p_cma_alloc, (unsigned long)*p_cma_area, count, align, 1, 0);
}

static void cma_release_(const struct page *pg, unsigned long count)
{
	fki_call_raw(p_cma_release, (unsigned long)*p_cma_area, (unsigned long)pg, count, 0, 0);
}

static int efi_mem_type_(unsigned long pa)
{
	return (int)fki_call_raw(p_efi_mem_type, pa, 0, 0, 0, 0);
}

static int fki_resolve(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };

	if (p_set_memory_x)
		return 0;
	if (!p_lookup) {
		if (register_kprobe(&kp))
			return -ENOENT;
		p_lookup = (unsigned long)kp.addr;
		unregister_kprobe(&kp);
	}
	p_set_memory_x = fki_lookup("set_memory_x");
	p_set_memory_nx = fki_lookup("set_memory_nx");
	p_alloc_contig = fki_lookup("alloc_contig_pages_noprof");
	if (!p_alloc_contig)
		p_alloc_contig = fki_lookup("alloc_contig_pages");
	p_free_contig = fki_lookup("free_contig_range");
	p_cma_area = (struct cma **)fki_lookup("dma_contiguous_default_area");
	p_cma_alloc = fki_lookup("cma_alloc");
	p_cma_release = fki_lookup("cma_release");
	p_efi_mem_type = fki_lookup("efi_mem_type");
	p_top_of_stack = fki_lookup("cpu_current_top_of_stack");
	return p_set_memory_x && p_set_memory_nx ? 0 : -ENOENT;
}

int fki_region_alloc(unsigned long size, struct fki_region *r)
{
	unsigned long n = PAGE_ALIGN(size) >> PAGE_SHIFT;
	void *va;
	int err;

	err = fki_resolve();
	if (err)
		return err;
	va = vzalloc(n << PAGE_SHIFT);
	if (!va)
		return -ENOMEM;
	err = set_memory_x_((unsigned long)va, n);
	if (err) {
		vfree(va);
		return err;
	}
	r->va = va;
	r->pa = page_to_phys(vmalloc_to_page(va));
	r->size = n << PAGE_SHIFT;
	r->handle = NULL;
	return 0;
}
EXPORT_SYMBOL(fki_region_alloc);

void fki_region_free(struct fki_region *r)
{
	set_memory_nx_((unsigned long)r->va, r->size >> PAGE_SHIFT);
	vfree(r->va);
}
EXPORT_SYMBOL(fki_region_free);

/*
 * The FPU registers become the foreign kernel's: Linux saves what a user task had in them (a kernel thread has nothing
 * to save) and stops trusting them, so that it reloads a task's state from memory before that task runs again. With
 * preemption off and interrupts on (kernel_fpu_end() may run softirqs).
 */
void fki_fpsimd_forget(void)
{
	kernel_fpu_begin();
	kernel_fpu_end();
}

/* x86_64 has no pointer authentication keys: foreign and saved are not used (NULL is fine). */
unsigned long fki_enter(const struct fki_pac_keys *foreign, struct fki_pac_keys *saved)
{
	unsigned long flags;

	preempt_disable();
	fki_fpsimd_forget();
	local_irq_save(flags);
	return flags;
}
EXPORT_SYMBOL(fki_enter);

void fki_leave(unsigned long cookie, const struct fki_pac_keys *saved)
{
	local_irq_restore(cookie);
	preempt_enable();
}
EXPORT_SYMBOL(fki_leave);

int fki_pac_swap(const struct fki_pac_keys *load, struct fki_pac_keys *save)
{
	return 0;
}
EXPORT_SYMBOL(fki_pac_swap);

/* The counter is the TSC (invariant on every CPU this supports; XNU's x86 timebase is the TSC as well). */
fki_u64 fki_counter_frequency(void)
{
	return (fki_u64)tsc_khz * 1000ULL;
}
EXPORT_SYMBOL(fki_counter_frequency);

fki_u64 fki_counter(void)
{
	return rdtsc_ordered();
}
EXPORT_SYMBOL(fki_counter);

/* ---- foreign kernel faults ----
 * The x86_64 foreign world loads its own IDT, so its kernel faults reach its own handlers and none of this is used.
 * The register accessors still work on a struct pt_regs, for a foreign kernel that calls Linux with one.
 */
unsigned long fki_regs_pc(void *regs) { return ((struct pt_regs *)regs)->ip; }
EXPORT_SYMBOL(fki_regs_pc);
unsigned long fki_regs_lr(void *regs) { return 0; }	/* no link register */
EXPORT_SYMBOL(fki_regs_lr);
unsigned long fki_regs_pstate(void *regs) { return ((struct pt_regs *)regs)->flags; }
EXPORT_SYMBOL(fki_regs_pstate);
void fki_regs_set_pc(void *regs, unsigned long pc) { ((struct pt_regs *)regs)->ip = pc; }
EXPORT_SYMBOL(fki_regs_set_pc);

/* n: 0 rax, 1 rbx, 2 rcx, 3 rdx, 4 rsi, 5 rdi, 6 rbp, 7 rsp, 8..15 r8..r15 */
static unsigned long *fki_regs_slot(struct pt_regs *r, unsigned int n)
{
	switch (n) {
	case 0: return &r->ax;	case 1: return &r->bx;	case 2: return &r->cx;	case 3: return &r->dx;
	case 4: return &r->si;	case 5: return &r->di;	case 6: return &r->bp;	case 7: return &r->sp;
	case 8: return &r->r8;	case 9: return &r->r9;	case 10: return &r->r10; case 11: return &r->r11;
	case 12: return &r->r12; case 13: return &r->r13; case 14: return &r->r14; case 15: return &r->r15;
	}
	return NULL;
}

void fki_regs_set_reg(void *regs, unsigned int n, unsigned long v)
{
	unsigned long *p = fki_regs_slot(regs, n);

	if (p)
		*p = v;
}
EXPORT_SYMBOL(fki_regs_set_reg);

unsigned long fki_regs_reg(void *regs, unsigned int n)
{
	unsigned long *p = fki_regs_slot(regs, n);

	return p ? *p : 0;
}
EXPORT_SYMBOL(fki_regs_reg);

int fki_fault_register(unsigned long lo, unsigned long hi, int (*handler)(unsigned long far, unsigned long esr, void *regs))
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(fki_fault_register);

void fki_fault_unregister(void) {}
EXPORT_SYMBOL(fki_fault_unregister);

fki_u64 fki_phys_peek(fki_u64 pa)
{
	if (!pfn_valid(PHYS_PFN(pa)))
		return ~0ULL;
	return READ_ONCE(*(u64 *)phys_to_virt(pa & ~7ULL));
}
EXPORT_SYMBOL(fki_phys_peek);

/* ---- contiguous memory ---- */

static unsigned long carve_base, carve_mb, reserve_mb;
module_param(carve_base, ulong, 0444);
module_param(carve_mb, ulong, 0444);
module_param(reserve_mb, ulong, 0444);
static struct page *resv_pg;
static unsigned long resv_cnt;
static bool resv_used, carve_used;

static void fki_reserve(void)
{
	unsigned long cnt = ALIGN(reserve_mb << 20, SZ_2M) >> PAGE_SHIFT;

	if (carve_mb)
		pr_info("fki: %lu MiB at %#lx for the foreign kernel's DRAM (outside the host's memory)\n", carve_mb, carve_base);
	if (!reserve_mb || fki_resolve() || !p_cma_area || !*p_cma_area || !p_cma_alloc)
		return;
	resv_pg = cma_alloc_(cnt, get_order(SZ_2M));
	if (resv_pg)
		resv_cnt = cnt;
	pr_info("fki: %lu MiB for the foreign kernel's DRAM %s\n", reserve_mb, resv_pg ? "reserved" : "NOT reserved (CMA)");
}

static int fki_carve_check(unsigned long base, unsigned long len)
{
	unsigned long end = base + len;

	if (end < base)
		return -EINVAL;
	if (p_efi_mem_type && efi_mem_type_(base) != -ENOTSUPP) {
		unsigned long a;

		for (a = base; a < end; a += SZ_2M) {
			int t = efi_mem_type_(a);

			if (t != EFI_LOADER_CODE && t != EFI_LOADER_DATA && t != EFI_BOOT_SERVICES_CODE &&
			    t != EFI_BOOT_SERVICES_DATA && t != EFI_CONVENTIONAL_MEMORY) {
				pr_err("fki: carve-out [%#lx, %#lx) is not all RAM (EFI type %d at %#lx)\n", base, end, t, a);
				return -EINVAL;
			}
		}
	}
	if (region_intersects(base, len, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_err("fki: carve-out [%#lx, %#lx) overlaps System RAM (check mem= and carve_base)\n", base, end);
		return -EBUSY;
	}
	if (region_intersects(base, len, IORESOURCE_MEM, IORES_DESC_NONE) != REGION_DISJOINT) {
		pr_err("fki: carve-out [%#lx, %#lx) overlaps a busy or reserved range (/proc/iomem)\n", base, end);
		return -EBUSY;
	}
	return 0;
}

int fki_contig_alloc(unsigned long size, struct fki_region *r)
{
	unsigned long n = 1;
	struct page *pg;
	int err = fki_resolve();

	if (err)
		return err;
	if (carve_mb && !carve_used && ALIGN(size, SZ_2M) <= carve_mb << 20 && !(carve_base & (SZ_2M - 1))) {
		unsigned long clen = ALIGN(size, SZ_2M);
		void *va;

		err = fki_carve_check(carve_base, clen);
		if (err)
			return err;
		va = memremap(carve_base, clen, MEMREMAP_WB);
		if (va) {
			carve_used = true;
			r->va = va;
			r->size = clen;
			memset(r->va, 0, r->size);
			r->pa = carve_base;
			r->handle = (void *)4UL;
			return 0;
		}
		pr_warn("fki: carve-out at %#lx not mappable\n", carve_base);
	}
	if (resv_pg && !resv_used && ALIGN(size, SZ_2M) >> PAGE_SHIFT <= resv_cnt) {
		resv_used = true;
		r->va = page_address(resv_pg);
		r->size = ALIGN(size, SZ_2M);
		memset(r->va, 0, r->size);
		r->pa = page_to_phys(resv_pg);
		r->handle = (void *)((unsigned long)resv_pg | 2);
		fki_foreign_region(r);
		return 0;
	}
	if (size >= (64UL << 20) && p_cma_area && *p_cma_area && p_cma_alloc && p_cma_release) {
		unsigned long cnt = ALIGN(size, SZ_2M) >> PAGE_SHIFT;

		pg = cma_alloc_(cnt, get_order(SZ_2M));
		if (pg) {
			r->va = page_address(pg);
			memset(r->va, 0, cnt << PAGE_SHIFT);
			r->pa = page_to_phys(pg);
			r->size = cnt << PAGE_SHIFT;
			r->handle = (void *)((unsigned long)pg | 1);
			fki_foreign_region(r);
			return 0;
		}
	}
	if (!p_alloc_contig)
		return -ENOENT;
	while ((n << PAGE_SHIFT) < size)
		n <<= 1;
	/* below 4 GiB (ZONE_DMA32): Intel XNU's boot structures hold 32-bit physical addresses (docs/x86_64-boot.md) */
	pg = alloc_contig_(n, GFP_KERNEL | __GFP_DMA32 | __GFP_NOWARN, numa_node_id());
	if (!pg)
		return -ENOMEM;
	r->va = page_address(pg);
	memset(r->va, 0, n << PAGE_SHIFT);
	r->pa = page_to_phys(pg);
	r->size = n << PAGE_SHIFT;
	r->handle = pg;
	fki_foreign_region(r);
	return 0;
}
EXPORT_SYMBOL(fki_contig_alloc);

/*
 * More of the foreign kernel's memory, anywhere in RAM (no 4 GiB limit): size bytes, a power of two of at least 2 MiB,
 * which the page allocator places at a multiple of size. Released by fki_contig_free.
 */
static int fki_contig_alloc_any_gfp(unsigned long size, gfp_t gfp, struct fki_region *r)
{
	struct page *pg;
	int err = fki_resolve();

	if (err)
		return err;
	if (size < SZ_2M || (size & (size - 1)))
		return -EINVAL;
	if (!p_alloc_contig)
		return -ENOENT;
	pg = alloc_contig_(size >> PAGE_SHIFT, gfp, numa_node_id());
	if (!pg)
		return -ENOMEM;
	r->va = page_address(pg);
	r->pa = page_to_phys(pg);
	r->size = size;
	r->handle = pg;
	fki_foreign_region(r);
	return 0;
}

int fki_contig_alloc_any(unsigned long size, struct fki_region *r)
{
	return fki_contig_alloc_any_gfp(size, GFP_KERNEL | __GFP_NOWARN | __GFP_ZERO, r);
}
EXPORT_SYMBOL(fki_contig_alloc_any);

/* Unzeroed variant for bulk guest conventional RAM (XNU zeroes pages as it initializes/allocates them). */
int fki_contig_alloc_any_raw(unsigned long size, struct fki_region *r)
{
	return fki_contig_alloc_any_gfp(size, GFP_KERNEL | __GFP_NOWARN, r);
}
EXPORT_SYMBOL(fki_contig_alloc_any_raw);

void fki_contig_free(struct fki_region *r)
{
	if (fki_foreign_region_done(r))		/* else freed once no driver holds the foreign kernel's pages */
		fki_contig_release(r);
}
EXPORT_SYMBOL(fki_contig_free);

void fki_contig_release(struct fki_region *r)
{
	if ((unsigned long)r->handle == 4) {
		memunmap(r->va);
		carve_used = false;
		return;
	}
	if ((unsigned long)r->handle & 2) {
		resv_used = false;
		return;
	}
	if ((unsigned long)r->handle & 1) {
		cma_release_((struct page *)((unsigned long)r->handle & ~1UL), r->size >> PAGE_SHIFT);
		return;
	}
	if (p_free_contig)
		free_contig_(page_to_pfn((struct page *)r->handle), r->size >> PAGE_SHIFT);
}

/* arm64's TTBR1 window: on x86_64 the foreign kernel owns whole top-level slots of its own CR3 instead. */
int fki_window_l1(unsigned long va, unsigned long long **l1_va, fki_u64 *l1_pa)
{
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(fki_window_l1);

void fki_window_set(unsigned long long *slot, fki_u64 desc) {}
EXPORT_SYMBOL(fki_window_set);

/* ---- x86_64 host state ---- */

static pgd_t *fki_x86_pgd(void)
{
	return (pgd_t *)__va(__read_cr3() & CR3_ADDR_MASK);
}

int fki_x86_host(struct fki_x86_host *h)
{
	struct desc_ptr dt;
	unsigned int a, b, c, d, n;
	pgd_t *pgd = fki_x86_pgd();

	memset(h, 0, sizeof(*h));
	store_idt(&dt);
	h->idt_base = dt.address;
	h->idt_limit = dt.size;
	rdmsrq(MSR_LSTAR, h->lstar);
	rdmsrq(MSR_GS_BASE, h->gs_base);
	h->tss_sp0 = (fki_u64)&this_cpu_ptr(&cpu_tss_rw)->x86_tss.sp0;
	if (cpu_feature_enabled(X86_FEATURE_IBT))
		rdmsrq(MSR_IA32_S_CET, h->s_cet);
	h->kernel_cs = __KERNEL_CS;
	h->kernel_ds = __KERNEL_DS;
	h->user_cs = __USER_CS;
	h->user_ds = __USER_DS;
	cpuid_count(0xd, 0, &a, &b, &c, &d);
	h->xsave_size = b;
	h->xcr0 = xgetbv(XCR_XFEATURE_ENABLED_MASK);
	h->tsc_hz = (fki_u64)tsc_khz * 1000ULL;
	for (n = 0; n < 16; n++)
		if (!pgd_val(pgd[256 + n]))
			h->top_level_free |= 1ULL << n;
	if (!p_top_of_stack)	/* resolved in fki_arch_init(): kallsyms may sleep, this runs with preemption off */
		return -ENOENT;
	h->top_of_stack = (fki_u64)this_cpu_ptr((unsigned long __percpu *)p_top_of_stack);
	if (*(unsigned long *)h->top_of_stack != (unsigned long)(task_pt_regs(current) + 1))
		return -EPROTO;	/* not the word Linux's entry code reads (a pcpu_hot kernel: not supported yet) */
	return 0;
}
EXPORT_SYMBOL(fki_x86_host);

int fki_x86_kernel_top(fki_u64 *entries)
{
	pgd_t *pgd = fki_x86_pgd();
	int i;

	for (i = 0; i < 256; i++)
		entries[i] = pgd_val(pgd[256 + i]);
	return 0;
}
EXPORT_SYMBOL(fki_x86_kernel_top);

/* ---- running Linux from the foreign world ---- */

static void *fki_alt_stack[NR_CPUS];
#define FKI_ALT_STACK_ORDER get_order(2 * THREAD_SIZE)

void fki_run_on_stack(void (*fn)(void *), void *arg, void *top);	/* fki_x86_stack.S */

static bool fki_on_task_stack(unsigned long sp)
{
	return sp - (unsigned long)task_stack_page(current) < THREAD_SIZE;
}

void fki_arch_linux_runs(void (*fn)(void *), void *arg)
{
	unsigned long flags;
	int cpu = smp_processor_id();

	local_save_flags(flags);
	if (fki_on_task_stack(current_stack_pointer))
		fn(arg);
	else
		fki_run_on_stack(fn, arg, (char *)fki_alt_stack[cpu] + 2 * THREAD_SIZE);
	local_irq_restore(flags);
}

static void fki_read_apicid(void *p)
{
	unsigned int a, b, c, d;

	if (boot_cpu_data.cpuid_level >= 0xb) {
		cpuid_count(0xb, 0, &a, &b, &c, &d);
		*(u64 *)p = d;		/* x2APIC ID */
	} else {
		cpuid(1, &a, &b, &c, &d);
		*(u64 *)p = b >> 24;	/* initial APIC ID */
	}
}

/* x86_64: the CPU's APIC ID (the foreign kernel's hardware CPU number, as MPIDR is on arm64) */
int fki_cpu_mpidr(int cpu, fki_u64 *mpidr)
{
	u64 v = 0;
	int err;

	cpu = fki_cpu_map(cpu);
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	err = smp_call_function_single(cpu, fki_read_apicid, &v, 1);
	*mpidr = v;
	return err;
}
EXPORT_SYMBOL(fki_cpu_mpidr);

/* ---- FKI v1 EL0-host primitives (arm64 only) ---- */

int fki_kmem_alloc(unsigned long size, unsigned long high_va, fki_u64 pa_base, struct fki_region *r) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_kmem_alloc);
int fki_kmem_alias(struct fki_region *r, unsigned long va, unsigned long size) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_kmem_alias);
void fki_kmem_free(struct fki_region *r) {}
EXPORT_SYMBOL(fki_kmem_free);
int fki_high_map(unsigned long va, fki_u64 xpa, unsigned long size, int prot) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_high_map);
void fki_high_unmap(unsigned long va, unsigned long size) {}
EXPORT_SYMBOL(fki_high_unmap);
void fki_high_flush(void) {}
EXPORT_SYMBOL(fki_high_flush);
int fki_high_txn_begin(unsigned long va, unsigned long size, void **handle_out)
{
	if (handle_out)
		*handle_out = NULL;
	return -EOPNOTSUPP;
}
EXPORT_SYMBOL(fki_high_txn_begin);
void fki_high_txn_restore(void *txn) {}
EXPORT_SYMBOL(fki_high_txn_restore);
void fki_high_txn_end(void *txn) {}
EXPORT_SYMBOL(fki_high_txn_end);
int fki_high_read_u64x2(unsigned long va, fki_u64 *out0, fki_u64 *out1)
{
	fki_u64 pair[2];

	if (!out0 || !out1 || (va & 7UL))
		return -EFAULT;
	if (copy_from_kernel_nofault(pair, (const void *)va, sizeof(pair)) != 0)
		return -EFAULT;
	*out0 = pair[0];
	*out1 = pair[1];
	return 0;
}
EXPORT_SYMBOL(fki_high_read_u64x2);
void fki_icache_flush(unsigned long va, unsigned long size) {}	/* x86 keeps instruction fetch coherent */
EXPORT_SYMBOL(fki_icache_flush);

void *fki_as_create(void) { return NULL; }
EXPORT_SYMBOL(fki_as_create);
void fki_as_destroy(void *as) {}
EXPORT_SYMBOL(fki_as_destroy);
int fki_as_map(void *as, unsigned long va, fki_u64 xpa, unsigned long size, int prot) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_as_map);
void fki_as_unmap(void *as, unsigned long va, unsigned long size) {}
EXPORT_SYMBOL(fki_as_unmap);
void fki_as_flush(void *as) {}
EXPORT_SYMBOL(fki_as_flush);

void *fki_utcb_create(void *as) { return NULL; }
EXPORT_SYMBOL(fki_utcb_create);
void fki_utcb_destroy(void *utcb) {}
EXPORT_SYMBOL(fki_utcb_destroy);
int fki_utcb_set_as(void *utcb, void *as) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_set_as);
int fki_utcb_set_pac(void *utcb, const struct fki_pac_keys *keys) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_set_pac);
int fki_utcb_run(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_run);
int fki_utcb_resume(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop) { return -ENOSYS; }
EXPORT_SYMBOL(fki_utcb_resume);
int fki_utcb_sync_regs(void *utcb, struct fki_utcb_regs *regs) { return -ENOSYS; }
EXPORT_SYMBOL(fki_utcb_sync_regs);
int fki_utcb_fpu_read(void *utcb, void *buf, unsigned long len) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_fpu_read);
int fki_utcb_fpu_write(void *utcb, const void *buf, unsigned long len) { return -EOPNOTSUPP; }
EXPORT_SYMBOL(fki_utcb_fpu_write);

/* ---- arch init / exit ---- */

static void fki_free_alt_stacks(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		if (fki_alt_stack[cpu])
			free_pages((unsigned long)fki_alt_stack[cpu], FKI_ALT_STACK_ORDER);
		fki_alt_stack[cpu] = NULL;
	}
}

int fki_arch_init(void)
{
	int cpu;

	/*
	 * Hosts refused before a foreign kernel can run on them (docs/x86_64-port.md, "What the host must be"):
	 * - page-table isolation: Linux would switch to a user CR3 on its NMI and entry paths, which the foreign CR3 is not.
	 *   CPUs that do not need it (Ice Lake and later, Zen) run without it; pti=off on the others.
	 * - FRED: events no longer go through an IDT. fred=off.
	 * - 5-level paging: the foreign kernel's address space is 4-level. no5lvl.
	 * - no FSGSBASE or XSAVE; Xen PV.
	 */
	if (boot_cpu_has(X86_FEATURE_PTI)) {
		pr_err("fki: Linux uses page-table isolation here; the foreign world needs it off (pti=off, on a CPU that does not need it)\n");
		return -ENODEV;
	}
#ifdef X86_FEATURE_FRED
	if (cpu_feature_enabled(X86_FEATURE_FRED)) {
		pr_err("fki: FRED is on; the foreign world needs the IDT (boot with fred=off)\n");
		return -ENODEV;
	}
#endif
	if (pgtable_l5_enabled()) {
		pr_err("fki: 5-level paging is on; the foreign world is 4-level (boot with no5lvl)\n");
		return -ENODEV;
	}
	if (!boot_cpu_has(X86_FEATURE_FSGSBASE) || !(__read_cr4() & X86_CR4_FSGSBASE)) {
		pr_err("fki: no FSGSBASE (rd/wrgsbase) on this CPU or kernel\n");
		return -ENODEV;
	}
	if (!boot_cpu_has(X86_FEATURE_XSAVE)) {
		pr_err("fki: no XSAVE\n");
		return -ENODEV;
	}
#ifdef X86_FEATURE_CALL_DEPTH
	if (cpu_feature_enabled(X86_FEATURE_CALL_DEPTH)) {
		pr_err("fki: retbleed=stuff call-depth tracking patches %%gs accesses into every call; the foreign world's GS is its own\n");
		return -ENODEV;
	}
#endif
	if (boot_cpu_has(X86_FEATURE_XENPV)) {
		pr_err("fki: Xen PV guests are not supported\n");
		return -ENODEV;
	}
	if (fki_resolve() || !p_top_of_stack) {
		pr_err("fki: kernel symbols not found (set_memory_x, cpu_current_top_of_stack)\n");
		return -ENOENT;
	}
	for_each_possible_cpu(cpu) {
		struct page *pg = alloc_pages(GFP_KERNEL, FKI_ALT_STACK_ORDER);

		if (!pg) {
			fki_free_alt_stacks();
			return -ENOMEM;
		}
		fki_alt_stack[cpu] = page_address(pg);
	}
	fki_reserve();
	pr_info("fki: x86_64 host, caps %#lx, TSC %u kHz\n", fki_caps(), tsc_khz);
	return 0;
}

void fki_arch_exit(void)
{
	if (resv_pg && !resv_used)
		cma_release_(resv_pg, resv_cnt);
	fki_free_alt_stacks();
}
