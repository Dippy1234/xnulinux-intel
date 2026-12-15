// SPDX-License-Identifier: GPL-2.0-only
/* The foreign kernel's part and the GPU driver's, for ff.c: memory as xnu86.ko takes it from fki, and an import. */
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include "fki-ko/fki.h"
static struct fki_region r[2];
static bool have[2];
static struct platform_device *pdev;
static struct dma_buf *db; static struct dma_buf_attachment *at; static struct sg_table *t;
static void drop(void)
{
	if (t) dma_buf_unmap_attachment_unlocked(at, t, DMA_BIDIRECTIONAL);
	if (at) dma_buf_detach(db, at);
	if (db) dma_buf_put(db);
	t = NULL; at = NULL; db = NULL;
}
static long io(struct file *f, unsigned int c, unsigned long a)
{
	int i;
	switch (c) {
	case 0xf01: {	/* two regions of 4 MiB; their addresses, and every page filled with its own number */
		u64 pa[2];
		for (i = 0; i < 2; i++) {
			u64 k;
			int e = fki_contig_alloc_any(SZ_4M, &r[i]);
			if (e) return e;
			have[i] = true; pa[i] = r[i].pa;
			for (k = 0; k < SZ_4M; k += 8) *(u64 *)(r[i].va + k) = r[i].pa + k;
		}
		return copy_to_user((void __user *)a, pa, 16) ? -EFAULT : 0;
	}
	case 0xf02: for (i = 0; i < 2; i++) if (have[i]) { fki_contig_free(&r[i]); have[i] = false; } return 0;
	case 0xf03: {	/* import descriptor a; every byte of the list's pages must be what the caller's order says: its sum */
		struct scatterlist *sg; u64 sum = 0, n = 0;
		db = dma_buf_get(a); if (IS_ERR(db)) { long e = PTR_ERR(db); db = NULL; return e; }
		at = dma_buf_attach(db, &pdev->dev); if (IS_ERR(at)) { long e = PTR_ERR(at); at = NULL; drop(); return e; }
		t = dma_buf_map_attachment_unlocked(at, DMA_BIDIRECTIONAL); if (IS_ERR(t)) { long e = PTR_ERR(t); t = NULL; drop(); return e; }
		for_each_sgtable_dma_sg(t, sg, i) { pr_info("fftest: segment %d: %#llx + %#x\n", i, (u64)sg_dma_address(sg), sg_dma_len(sg)); sum = sum * 31 + sg_dma_address(sg); n += sg_dma_len(sg); }
		pr_info("fftest: %llu bytes\n", n);
		return n >> 12;
	}
	case 0xf04: drop(); return 0;
	case 0xf05: {	/* the page at pa a[0]: its first word, and whether the page still belongs to somebody */
		u64 v[2]; struct page *pg;
		if (copy_from_user(v, (void __user *)a, 8)) return -EFAULT;
		pg = pfn_to_page(v[0] >> 12); v[1] = page_count(pg); v[0] = *(u64 *)page_address(pg);
		return copy_to_user((void __user *)a, v, 16) ? -EFAULT : 0;
	}
	}
	return -ENOTTY;
}
static const struct file_operations fo = { .owner = THIS_MODULE, .unlocked_ioctl = io };
static struct miscdevice md = { .minor = MISC_DYNAMIC_MINOR, .name = "fftest", .fops = &fo };
static int __init in(void)
{
	pdev = platform_device_register_simple("fftest", -1, NULL, 0);
	if (IS_ERR(pdev)) return PTR_ERR(pdev);
	dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	dma_set_max_seg_size(&pdev->dev, SZ_1M);
	return misc_register(&md);
}
static void __exit out(void) { drop(); misc_deregister(&md); platform_device_unregister(pdev); }
module_init(in); module_exit(out);
MODULE_LICENSE("GPL"); MODULE_DESCRIPTION("fki's lent pages, tested"); MODULE_IMPORT_NS("DMA_BUF");
