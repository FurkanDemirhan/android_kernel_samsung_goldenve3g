/*
 * drivers/gpu/ion/ion_carveout_heap.c
 *
 * Copyright (C) 2011 Google, Inc.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */
#include <linux/spinlock.h>

#include <linux/err.h>
#include <linux/genalloc.h>
#include <linux/io.h>
#include <linux/ion.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/dma-contiguous.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/ktime.h>
#include <linux/memblock.h>
#include <linux/sched.h>
#include <linux/swap.h>
#include <linux/workqueue.h>
#include "ion_priv.h"

#include <asm/cacheflush.h>
#include <asm/mach/map.h>

#define ION_FLAG_CMA	(1 << 16)

struct ion_carveout_heap {
	struct ion_heap heap;
	struct gen_pool *pool;
	ion_phys_addr_t base;
	/* jbr [AC219]: the CMA part, cma_pages == 0 means a fixed carveout */
	struct device *cma_dev;
	unsigned long cma_pages;
	atomic_long_t cma_used;
};

#ifdef CONFIG_ION_CARVEOUT_CMA
/*
 * jbr [AC219]: the carveout is [fixed pool][CMA area]. The pool is used first,
 * so a camera preview or a small video never waits for page migration.
 */
#define ION_CMA_ALIGN	(PAGE_SIZE << (MAX_ORDER - 1))
#define ION_CMA_TRIES	4
#define ION_CMA_SLOW_MS	100

static int ion_cma_on __initdata = 1;
static unsigned long ion_cma_fixed __initdata =
	CONFIG_ION_CARVEOUT_CMA_FIXED_MB << 20;
/* written once by ion_carveout_reserve(), read by the heap */
static struct device *ion_cma_dev;
static unsigned long ion_cma_heap_base, ion_cma_base, ion_cma_size;

static int __init early_ioncma(char *p)
{
	ion_cma_on = p && *p != '0';
	return 0;
}
early_param("ioncma", early_ioncma);

static int __init early_ioncma_fixed(char *p)
{
	if (p)
		ion_cma_fixed = memparse(p, NULL);
	return 0;
}
early_param("ioncma_fixed", early_ioncma_fixed);
#endif

void __init ion_carveout_reserve(struct device *dev, unsigned long base,
				 unsigned long size)
{
#ifdef CONFIG_ION_CARVEOUT_CMA
	unsigned long end = base + size;
	unsigned long start, stop;

	if (ion_cma_on && ion_cma_fixed < size) {
		start = ALIGN(base + ion_cma_fixed, ION_CMA_ALIGN);
		stop = end & ~(ION_CMA_ALIGN - 1);
		if (start < stop &&
		    !dma_declare_contiguous(dev, stop - start, start, 0)) {
			if (start > base)
				BUG_ON(memblock_reserve(base, start - base));
			if (end > stop)
				BUG_ON(memblock_reserve(stop, end - stop));
			ion_cma_dev = dev;
			ion_cma_heap_base = base;
			ion_cma_base = start;
			ion_cma_size = stop - start;
			pr_info("ion cma: %lu KiB fixed, %lu KiB shared at 0x%08lx\n",
				(size - ion_cma_size) >> 10,
				ion_cma_size >> 10, start);
			return;
		}
	}
	pr_info("ion cma: off, the whole carveout is reserved\n");
#endif
	BUG_ON(memblock_reserve(base, size));
}

#ifdef CONFIG_ION_CARVEOUT_CMA
/*
 * Pages from the CMA part held app data, and every buffer goes to user space
 * and to devices: zero and push out of L1 and L2. Lowmem only.
 */
static void ion_cma_clear(unsigned long addr, unsigned long size)
{
	void *p = phys_to_virt(addr);

	memset(p, 0, size);
	dmac_flush_range(p, p + size);
	outer_flush_range(addr, addr + size);
}

/*
 * Returns the physical address or 0. -ENOMEM in *err means the heap is full
 * (ion.c then kills another ION user), -EBUSY that pages did not move.
 * Sleeps; called from ion_buffer_create() with dev->lock (a mutex) held.
 */
static unsigned long ion_cma_alloc(struct ion_carveout_heap *h,
				   unsigned long size, unsigned long align,
				   int *err)
{
	unsigned long count = size >> PAGE_SHIFT;
	unsigned int order = align > PAGE_SIZE ? get_order(align) : 0;
	struct page *page = NULL;
	ktime_t t0 = ktime_get();
	s64 ms;
	int try = 0;

	*err = -ENOMEM;
	if (atomic_long_read(&h->cma_used) + count > h->cma_pages)
		goto out;

	*err = -EBUSY;
	for (try = 0; try < ION_CMA_TRIES; try++) {
		if (try) {
			/* 100 + 200 + 400 ms: outlasts a delayed free */
			msleep(50 << try);
			if (try == ION_CMA_TRIES - 1) {
				struct shrink_control sc = {
					.gfp_mask = GFP_KERNEL,
				};

				shrink_slab(&sc, 1000, 1000);
			}
		}
		/* alloc_contig_range() of this tree drains only this CPU */
		lru_add_drain_all();
		page = dma_alloc_from_contiguous(h->cma_dev, count, order);
		if (page || fatal_signal_pending(current) ||
		    ktime_to_ms(ktime_sub(ktime_get(), t0)) > 3000)
			break;
	}
	if (page) {
		atomic_long_add(count, &h->cma_used);
		ion_cma_clear(page_to_phys(page), size);
	}
out:
	ms = ktime_to_ms(ktime_sub(ktime_get(), t0));
	if (!page || ms > ION_CMA_SLOW_MS)
		pr_warn("ion cma: %lu KiB %s after %lld ms, try %d, used %lu of %lu KiB, free %lu cma %lu pages (%s)\n",
			size >> 10, page ? "slow" : "FAILED", ms,
			min(try + 1, ION_CMA_TRIES),
			atomic_long_read(&h->cma_used) << (PAGE_SHIFT - 10),
			h->cma_pages << (PAGE_SHIFT - 10),
			global_page_state(NR_FREE_PAGES),
			global_page_state(NR_FREE_CMA_PAGES), current->comm);
	return page ? page_to_phys(page) : 0;
}

/*
 * A process that dies with the camera or codec running drops its buffers and
 * the device fd in any order. Wait, so that late DMA does not hit pages that
 * already belong to someone else.
 */
struct ion_cma_late {
	struct delayed_work work;
	struct device *dev;
	struct page *page;
	int count;
};

static void ion_cma_late_free(struct work_struct *work)
{
	struct ion_cma_late *l =
		container_of(work, struct ion_cma_late, work.work);

	dma_release_from_contiguous(l->dev, l->page, l->count);
	kfree(l);
}

static void ion_cma_free(struct ion_carveout_heap *h, unsigned long addr,
			 unsigned long size)
{
	int count = size >> PAGE_SHIFT;
	struct ion_cma_late *l = NULL;

	atomic_long_sub(count, &h->cma_used);
	if (current->flags & PF_EXITING)
		l = kmalloc(sizeof(*l), GFP_KERNEL);
	if (!l) {
		dma_release_from_contiguous(h->cma_dev, phys_to_page(addr),
					    count);
		return;
	}
	INIT_DELAYED_WORK(&l->work, ion_cma_late_free);
	l->dev = h->cma_dev;
	l->page = phys_to_page(addr);
	l->count = count;
	schedule_delayed_work(&l->work, msecs_to_jiffies(500));
}
#endif

ion_phys_addr_t ion_carveout_allocate(struct ion_heap *heap,
				      unsigned long size,
				      unsigned long align)
{
	struct ion_carveout_heap *carveout_heap =
		container_of(heap, struct ion_carveout_heap, heap);
	unsigned long offset = gen_pool_alloc(carveout_heap->pool, size);

	if (!offset)
		return ION_CARVEOUT_ALLOCATE_FAIL;

	return offset;
}

void ion_carveout_free(struct ion_heap *heap, ion_phys_addr_t addr,
		       unsigned long size)
{
	struct ion_carveout_heap *carveout_heap =
		container_of(heap, struct ion_carveout_heap, heap);
	if (addr == ION_CARVEOUT_ALLOCATE_FAIL)
		return;
	gen_pool_free(carveout_heap->pool, addr, size);
}

static int ion_carveout_heap_phys(struct ion_heap *heap,
				  struct ion_buffer *buffer,
				  ion_phys_addr_t *addr, size_t *len)
{
	*addr = buffer->priv_phys;
	*len = buffer->size;
	return 0;
}

static int ion_carveout_heap_allocate(struct ion_heap *heap,
				      struct ion_buffer *buffer,
				      unsigned long size, unsigned long align,
				      unsigned long flags)
{
	struct page *page;
	unsigned int alignfix = get_order(size);

#ifdef CONFIG_ION_CARVEOUT_CMA
	struct ion_carveout_heap *h =
		container_of(heap, struct ion_carveout_heap, heap);

	if (h->cma_pages) {
		int err;

		buffer->priv_phys = ion_carveout_allocate(heap, size, align);
		if (buffer->priv_phys != ION_CARVEOUT_ALLOCATE_FAIL) {
			buffer->flags &= ~ION_FLAG_CMA;
			ion_cma_clear(buffer->priv_phys, size);
			return 0;
		}
		buffer->priv_phys = ion_cma_alloc(h, size, align, &err);
		if (!buffer->priv_phys) {
			buffer->priv_phys = ION_CARVEOUT_ALLOCATE_FAIL;
			return err;
		}
		buffer->flags |= ION_FLAG_CMA;
		return 0;
	}
#endif

	buffer->priv_phys = ion_carveout_allocate(heap, size, align);
	if (buffer->priv_phys != ION_CARVEOUT_ALLOCATE_FAIL) {
		buffer->flags &= ~ION_FLAG_CMA;
		return 0;
	}

	if (alignfix < get_order(align))
		alignfix = get_order(align);

	page = dma_alloc_from_contiguous(NULL, size >> PAGE_SHIFT, alignfix);

	if (!page) {
		buffer->priv_phys = ION_CARVEOUT_ALLOCATE_FAIL;
		return -ENOMEM;
	}

	buffer->flags |= ION_FLAG_CMA;
	buffer->priv_phys = page_to_phys(page);
	return 0;
}

static void ion_carveout_heap_free(struct ion_buffer *buffer)
{
	struct ion_heap *heap = buffer->heap;

#ifdef CONFIG_ION_CARVEOUT_CMA
	struct ion_carveout_heap *h =
		container_of(heap, struct ion_carveout_heap, heap);

	if (h->cma_pages && (buffer->flags & ION_FLAG_CMA)) {
		ion_cma_free(h, buffer->priv_phys, buffer->size);
		buffer->priv_phys = ION_CARVEOUT_ALLOCATE_FAIL;
		return;
	}
#endif

	if (buffer->flags & ION_FLAG_CMA)
		dma_release_from_contiguous(NULL,
			phys_to_page(buffer->priv_phys),
			buffer->size >> PAGE_SHIFT);
	else
		ion_carveout_free(heap, buffer->priv_phys, buffer->size);

	buffer->priv_phys = ION_CARVEOUT_ALLOCATE_FAIL;
}

struct sg_table *ion_carveout_heap_map_dma(struct ion_heap *heap,
					      struct ion_buffer *buffer)
{
	struct sg_table *table;
	struct scatterlist *sg;
	int ret, i;
	int nents = PAGE_ALIGN(buffer->size) / PAGE_SIZE;
	struct page *page = phys_to_page(buffer->priv_phys);

	table = kzalloc(sizeof(struct sg_table), GFP_KERNEL);
	if (!table)
		return ERR_PTR(-ENOMEM);

	ret = sg_alloc_table(table, nents, GFP_KERNEL);
	if (ret) {
		kfree(table);
		return ERR_PTR(ret);
	}

	sg = table->sgl;
	for (i = 0; i < nents; i++) {
		sg_set_page(sg, page + i, PAGE_SIZE, 0);
		sg = sg_next(sg);
	}

	return table;
}

void ion_carveout_heap_unmap_dma(struct ion_heap *heap,
				 struct ion_buffer *buffer)
{
	if (buffer->sg_table)
		sg_free_table(buffer->sg_table);
	kfree(buffer->sg_table);
}

void *ion_carveout_heap_map_kernel(struct ion_heap *heap,
				   struct ion_buffer *buffer)
{
	int mtype = MT_MEMORY_NONCACHED;

	if (buffer->flags & ION_FLAG_CACHED)
		mtype = MT_MEMORY;

	return __arm_ioremap(buffer->priv_phys, buffer->size,
			      mtype);
}

void ion_carveout_heap_unmap_kernel(struct ion_heap *heap,
				    struct ion_buffer *buffer)
{
	__arm_iounmap(buffer->vaddr);
	buffer->vaddr = NULL;
	return;
}

int ion_carveout_heap_map_user(struct ion_heap *heap, struct ion_buffer *buffer,
			       struct vm_area_struct *vma)
{
	return remap_pfn_range(vma, vma->vm_start,
			       __phys_to_pfn(buffer->priv_phys) + vma->vm_pgoff,
			       vma->vm_end - vma->vm_start,
			       vma->vm_page_prot);
}

static struct ion_heap_ops carveout_heap_ops = {
	.allocate = ion_carveout_heap_allocate,
	.free = ion_carveout_heap_free,
	.phys = ion_carveout_heap_phys,
	.map_user = ion_carveout_heap_map_user,
	.map_kernel = ion_carveout_heap_map_kernel,
	.unmap_kernel = ion_carveout_heap_unmap_kernel,
	.map_dma = ion_carveout_heap_map_dma,
	.unmap_dma = ion_carveout_heap_unmap_dma,
};

void ion_carveout_heap_debug_show_chunk(struct gen_pool *pool,
	struct gen_pool_chunk *chunk, void *data)
{
	struct seq_file *s = (struct seq_file *)data;
	int order = pool->min_alloc_order;
	unsigned long *map = chunk->bits;
	unsigned long index, end, size, start;

	size = (chunk->end_addr - chunk->start_addr) >> order;
	start = 0;
next:
	index = find_next_zero_bit(map, size, start);
	if (index >= size)
		return;

	end = find_next_bit(map, size, index + 1);
	if (end >= size)
		end = size;

	seq_printf(s, "%08lx %12.lu\n",
		chunk->start_addr + (index << order), (end - index) << order);
	start = end;
	if (start < size)
		goto next;
}

static int ion_carveout_heap_debug_show(struct ion_heap *heap,
	struct seq_file *s, void *unused)
{
	struct ion_carveout_heap *carveout_heap =
		container_of(heap, struct ion_carveout_heap, heap);

	if (carveout_heap->cma_pages)
		seq_printf(s, "\ncma part: used %lu of %lu KiB\n",
			atomic_long_read(&carveout_heap->cma_used)
				<< (PAGE_SHIFT - 10),
			carveout_heap->cma_pages << (PAGE_SHIFT - 10));

	seq_printf(s, "\ncarveout heap free list, avail: %u\n",
		gen_pool_avail(carveout_heap->pool));

	seq_printf(s, "%8.s %12.s\n", "phys", "size");
	gen_pool_for_each_chunk(carveout_heap->pool,
		ion_carveout_heap_debug_show_chunk, s);

	return 0;
}

struct ion_heap *ion_carveout_heap_create(struct ion_platform_heap *heap_data)
{
	struct ion_carveout_heap *carveout_heap;

	carveout_heap = kzalloc(sizeof(struct ion_carveout_heap), GFP_KERNEL);
	if (!carveout_heap)
		return ERR_PTR(-ENOMEM);

	carveout_heap->pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!carveout_heap->pool) {
		kfree(carveout_heap);
		return ERR_PTR(-ENOMEM);
	}
	carveout_heap->base = heap_data->base;
#ifdef CONFIG_ION_CARVEOUT_CMA
	if (ion_cma_size && heap_data->base == ion_cma_heap_base) {
		unsigned long end = heap_data->base + heap_data->size;
		unsigned long stop = ion_cma_base + ion_cma_size;

		carveout_heap->cma_dev = ion_cma_dev;
		if (ion_cma_dev->cma_area)
			carveout_heap->cma_pages = ion_cma_size >> PAGE_SHIFT;
		else
			pr_err("ion cma: no area, only the fixed part works\n");
		if (ion_cma_base > heap_data->base)
			gen_pool_add(carveout_heap->pool, heap_data->base,
				     ion_cma_base - heap_data->base, -1);
		if (end > stop)
			gen_pool_add(carveout_heap->pool, stop, end - stop, -1);
	} else
#endif
	gen_pool_add(carveout_heap->pool, carveout_heap->base, heap_data->size,
		     -1);
	carveout_heap->heap.ops = &carveout_heap_ops;
	carveout_heap->heap.type = ION_HEAP_TYPE_CARVEOUT;
	carveout_heap->heap.debug_show = ion_carveout_heap_debug_show;

	return &carveout_heap->heap;
}

void ion_carveout_heap_destroy(struct ion_heap *heap)
{
	struct ion_carveout_heap *carveout_heap =
	     container_of(heap, struct  ion_carveout_heap, heap);

	gen_pool_destroy(carveout_heap->pool);
	kfree(carveout_heap);
	carveout_heap = NULL;
}
