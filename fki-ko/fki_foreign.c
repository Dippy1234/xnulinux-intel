// SPDX-License-Identifier: GPL-2.0-only
/*
 * The foreign kernel's memory for Linux's drivers: pages that a request names by physical address, as a dma-buf that the
 * machine's GPU driver imports (XNU_HOSTCALL_FOREIGN, for gpu/xnu-drm/xnudrmd). The GPU then draws into, and samples from,
 * the hosted system's own pages: no copies.
 *
 * Only memory that fki gave the foreign kernel as ordinary pages (fki_contig_alloc, fki_contig_alloc_any) is lent. The
 * foreign kernel keeps the pages wired until XNU_HOSTCALL_FOREIGN_HELD says that Linux holds them no more. When it stops
 * first (it may stop at any time), its memory must not go back to Linux while a GPU can still write to it: regions
 * freed while anything is lent wait here until the last dma-buf is released. A dma-buf holds a reference to this module.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define FF_MAX_PAGES ((1UL << 30) >> PAGE_SHIFT)	/* of one dma-buf */

struct ff_region { struct list_head link; struct fki_region r; bool gone; };
struct ff_lent { struct list_head link; unsigned long n, size; struct fki_phys_range rg[]; };

static DEFINE_SPINLOCK(ff_lock);
static LIST_HEAD(ff_regions);
static LIST_HEAD(ff_lents);

static void ff_free_gone(struct work_struct *w)
{
	struct ff_region *g, *next;
	LIST_HEAD(gone);

	spin_lock(&ff_lock);
	if (list_empty(&ff_lents))
		list_for_each_entry_safe(g, next, &ff_regions, link)
			if (g->gone)
				list_move(&g->link, &gone);
	spin_unlock(&ff_lock);
	list_for_each_entry_safe(g, next, &gone, link) {
		pr_info("fki: %llu MiB at %#llx goes back to Linux now that no driver holds any of it\n", g->r.size >> 20, g->r.pa);
		fki_contig_release(&g->r);
		kfree(g);
	}
}
static DECLARE_WORK(ff_work, ff_free_gone);

/* Memory the foreign kernel got. Without a note of it (no memory for one) it is only never lent. */
void fki_foreign_region(const struct fki_region *r)
{
	struct ff_region *g = kzalloc(sizeof(*g), GFP_KERNEL);

	if (!g)
		return;
	g->r = *r;
	spin_lock(&ff_lock);
	list_add(&g->link, &ff_regions);
	spin_unlock(&ff_lock);
}

/* The foreign kernel is done with it: true when it may be freed now, false when that waits for a driver. */
bool fki_foreign_region_done(const struct fki_region *r)
{
	struct ff_region *g, *found = NULL;
	bool wait;

	spin_lock(&ff_lock);
	list_for_each_entry(g, &ff_regions, link)
		if (!g->gone && g->r.pa == r->pa) {
			found = g;
			break;
		}
	wait = found && !list_empty(&ff_lents);
	if (wait)
		found->gone = true;
	else if (found)
		list_del(&found->link);
	spin_unlock(&ff_lock);
	if (wait)
		pr_info("fki: %llu MiB at %#llx stays until a driver lets go of the foreign kernel's pages\n", r->size >> 20, r->pa);
	else
		kfree(found);
	return !wait;
}

/* [pa, pa + len) lies in the foreign kernel's memory (in one region, or in several that touch); with ff_lock held */
static bool ff_inside(u64 pa, u64 len)
{
	struct ff_region *g;

	while (len) {
		u64 got = 0;

		list_for_each_entry(g, &ff_regions, link)
			if (!g->gone && pa >= g->r.pa && pa - g->r.pa < g->r.size) {
				got = min(len, g->r.size - (pa - g->r.pa));
				break;
			}
		if (!got)
			return false;
		pa += got;
		len -= got;
	}
	return true;
}

static struct sg_table *ff_map(struct dma_buf_attachment *at, enum dma_data_direction dir)
{
	struct ff_lent *l = at->dmabuf->priv;
	const u64 most = rounddown(min_t(u64, dma_get_max_seg_size(at->dev), SZ_1G), PAGE_SIZE);
	struct scatterlist *sg;
	struct sg_table *t;
	unsigned long i, nents = 0;
	int err;

	if (!most)
		return ERR_PTR(-EINVAL);
	for (i = 0; i < l->n; i++)
		nents += DIV_ROUND_UP_ULL(l->rg[i].len, most);
	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (!t)
		return ERR_PTR(-ENOMEM);
	err = sg_alloc_table(t, nents, GFP_KERNEL);
	if (err)
		goto free;
	sg = t->sgl;
	for (i = 0; i < l->n; i++) {
		u64 pa = l->rg[i].pa, left = l->rg[i].len;

		while (left) {
			u64 k = min(left, most);

			sg_set_page(sg, pfn_to_page(pa >> PAGE_SHIFT), k, 0);
			sg = sg_next(sg);
			pa += k;
			left -= k;
		}
	}
	err = dma_map_sgtable(at->dev, t, dir, DMA_ATTR_SKIP_CPU_SYNC);
	if (!err)
		return t;
	sg_free_table(t);
free:
	kfree(t);
	return ERR_PTR(err);
}

static void ff_unmap(struct dma_buf_attachment *at, struct sg_table *t, enum dma_data_direction dir)
{
	dma_unmap_sgtable(at->dev, t, dir, DMA_ATTR_SKIP_CPU_SYNC);
	sg_free_table(t);
	kfree(t);
}

/* Without struct pages (VM_PFNMAP): nothing can pin a page through the mapping and keep it past the dma-buf. */
static int ff_mmap(struct dma_buf *d, struct vm_area_struct *vma)
{
	struct ff_lent *l = d->priv;
	u64 skip = (u64)vma->vm_pgoff << PAGE_SHIFT;
	unsigned long at = vma->vm_start, i;

	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	for (i = 0; i < l->n && at < vma->vm_end; i++) {
		u64 len = l->rg[i].len, k;
		int err;

		if (skip >= len) {
			skip -= len;
			continue;
		}
		k = min_t(u64, len - skip, vma->vm_end - at);
		err = remap_pfn_range(vma, at, (l->rg[i].pa + skip) >> PAGE_SHIFT, k, vma->vm_page_prot);
		if (err)
			return err;
		at += k;
		skip = 0;
	}
	return at == vma->vm_end ? 0 : -EINVAL;
}

static void ff_release(struct dma_buf *d)
{
	struct ff_lent *l = d->priv;
	bool last;

	spin_lock(&ff_lock);
	list_del(&l->link);
	last = list_empty(&ff_lents);
	spin_unlock(&ff_lock);
	kvfree(l);
	if (last)
		schedule_work(&ff_work);
}

static const struct dma_buf_ops ff_ops = {
	.map_dma_buf = ff_map,
	.unmap_dma_buf = ff_unmap,
	.mmap = ff_mmap,
	.release = ff_release,
};

static struct ff_lent *ff_take(u64 ranges, u64 count)
{
	struct ff_lent *l;
	unsigned long i, pages = 0;

	if (!count || count > FF_MAX_PAGES)
		return ERR_PTR(-EINVAL);
	l = kvzalloc(struct_size(l, rg, count), GFP_KERNEL);
	if (!l)
		return ERR_PTR(-ENOMEM);
	if (copy_from_user(l->rg, u64_to_user_ptr(ranges), count * sizeof(l->rg[0]))) {
		kvfree(l);
		return ERR_PTR(-EFAULT);
	}
	for (i = 0; i < count; i++) {
		if (((l->rg[i].pa | l->rg[i].len) & (PAGE_SIZE - 1)) || !l->rg[i].len ||
		    l->rg[i].len >> PAGE_SHIFT > FF_MAX_PAGES - pages) {
			kvfree(l);
			return ERR_PTR(-EINVAL);
		}
		pages += l->rg[i].len >> PAGE_SHIFT;
	}
	l->n = count;
	l->size = pages << PAGE_SHIFT;
	return l;
}

/* A dma-buf of the pages at these physical ranges, in order: its descriptor, or -errno. */
long fki_foreign_lend(u64 ranges, u64 count)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct ff_lent *l = ff_take(ranges, count);
	struct dma_buf *d;
	unsigned long i;
	long fd;

	if (IS_ERR(l))
		return PTR_ERR(l);
	/* lent from here on: a region freed meanwhile waits */
	spin_lock(&ff_lock);
	for (i = 0; i < l->n && ff_inside(l->rg[i].pa, l->rg[i].len); i++)
		;
	if (i == l->n)
		list_add(&l->link, &ff_lents);
	spin_unlock(&ff_lock);
	if (i < l->n) {
		pr_warn_ratelimited("fki: a host service asked for %#llx bytes at %#llx, which are not all the foreign kernel's\n",
				    l->rg[i].len, l->rg[i].pa);
		kvfree(l);
		return -EFAULT;
	}
	info.ops = &ff_ops;
	info.size = l->size;
	info.flags = O_RDWR | O_CLOEXEC;
	info.priv = l;
	d = dma_buf_export(&info);
	if (IS_ERR(d)) {
		spin_lock(&ff_lock);
		list_del(&l->link);
		spin_unlock(&ff_lock);
		kvfree(l);
		schedule_work(&ff_work);
		return PTR_ERR(d);
	}
	fd = dma_buf_fd(d, O_CLOEXEC);
	if (fd < 0)
		dma_buf_put(d);		/* releases l */
	return fd;
}

/* 1 while a dma-buf of exactly these ranges is there (the foreign kernel asks with the ranges it lent), 0 when none is */
long fki_foreign_held(u64 ranges, u64 count)
{
	struct ff_lent *l = ff_take(ranges, count), *o;
	long held = 0;

	if (IS_ERR(l))
		return PTR_ERR(l);
	spin_lock(&ff_lock);
	list_for_each_entry(o, &ff_lents, link)
		if (o->n == l->n && !memcmp(o->rg, l->rg, l->n * sizeof(l->rg[0]))) {
			held = 1;
			break;
		}
	spin_unlock(&ff_lock);
	kvfree(l);
	return held;
}

/* The module goes: nothing is lent (each dma-buf holds it), the last release's work may still be waiting. */
void fki_foreign_exit(void)
{
	struct ff_region *g, *next;

	flush_work(&ff_work);
	list_for_each_entry_safe(g, next, &ff_regions, link)
		kfree(g);
	INIT_LIST_HEAD(&ff_regions);
}
