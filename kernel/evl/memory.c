/*
 * SPDX-License-Identifier: GPL-2.0
 *
 * Derived from Xenomai Cobalt, https://xenomai.org/
 * Copyright (C) 2018 Philippe Gerum  <rpm@xenomai.org>
 */

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include <linux/slab.h>
#include <linux/log2.h>
#include <linux/bitops.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <evl/memory.h>
#include <evl/monitor.h>
#include <evl/assert.h>
#include <evl/init.h>
#include <evl/lkl.h>

static unsigned long sysheap_size_arg;
module_param_named(sysheap_size, sysheap_size_arg, ulong, 0444);

struct evl_heap evl_system_heap;
EXPORT_SYMBOL_GPL(evl_system_heap);

struct evl_heap evl_shared_heap;

size_t evl_shm_size;

enum evl_heap_pgtype {
	page_free =0,
	page_cont =1,
	page_list =2
};

__always_inline static u32 gen_block_mask(int log2size)
{
	return -1U >> (32 - (EVL_HEAP_PAGE_SIZE >> log2size));
}

static inline  __always_inline
int addr_to_pagenr(struct evl_heap *heap, void *p)
{
	return ((void *)p - heap->membase) >> EVL_HEAP_PAGE_SHIFT;
}

static inline  __always_inline
void *pagenr_to_addr(struct evl_heap *heap, int pg)
{
	return heap->membase + (pg << EVL_HEAP_PAGE_SHIFT);
}

#ifdef CONFIG_EVL_DEBUG_MEMORY
/*
 * Setting page_cont/page_free in the page map is only required for
 * enabling full checking of the block address in free requests, which
 * may be extremely time-consuming when deallocating huge blocks
 * spanning thousands of pages. We only do such marking when running
 * in memory debug mode.
 */
static inline bool
page_is_valid(struct evl_heap *heap, int pg)
{
	switch (heap->pagemap[pg].type) {
	case page_free:
	case page_cont:
		return false;
	case page_list:
	default:
		return true;
	}
}

static void mark_pages(struct evl_heap *heap,
		int pg, int nrpages,
		enum evl_heap_pgtype type)
{
	while (nrpages-- > 0)
		heap->pagemap[pg++].type = type;
}

#else

static inline bool
page_is_valid(struct evl_heap *heap, int pg)
{
	return true;
}

static void mark_pages(struct evl_heap *heap,
		int pg, int nrpages,
		enum evl_heap_pgtype type)
{ }

#endif

static struct evl_heap_range *
search_size_ge(struct rb_root *t, size_t size)
{
	struct rb_node *rb, *deepest = NULL;
	struct evl_heap_range *r;

	/*
	 * We first try to find an exact match. If that fails, we walk
	 * the tree in logical order by increasing size value from the
	 * deepest node traversed until we find the first successor to
	 * that node, or nothing beyond it, whichever comes first.
	 */
	rb = t->rb_node;
	while (rb) {
		deepest = rb;
		r = rb_entry(rb, struct evl_heap_range, size_node);
		if (size < r->size) {
			rb = rb->rb_left;
			continue;
		}
		if (size > r->size) {
			rb = rb->rb_right;
			continue;
		}
		return r;
	}

	rb = deepest;
	while (rb) {
		r = rb_entry(rb, struct evl_heap_range, size_node);
		if (size <= r->size)
			return r;
		rb = lkl_evl_rb_next(rb);
	}

	return NULL;
}

static struct evl_heap_range *
search_left_mergeable(struct evl_heap *heap, struct evl_heap_range *r)
{
	struct rb_node *node = heap->addr_tree.rb_node;
	struct evl_heap_range *p;

	while (node) {
		p = rb_entry(node, struct evl_heap_range, addr_node);
		if ((void *)p + p->size == (void *)r)
			return p;
		if (&r->addr_node < node)
			node = node->rb_left;
		else
			node = node->rb_right;
	}

	return NULL;
}

static struct evl_heap_range *
search_right_mergeable(struct evl_heap *heap, struct evl_heap_range *r)
{
	struct rb_node *node = heap->addr_tree.rb_node;
	struct evl_heap_range *p;

	while (node) {
		p = rb_entry(node, struct evl_heap_range, addr_node);
		if ((void *)r + r->size == (void *)p)
			return p;
		if (&r->addr_node < node)
			node = node->rb_left;
		else
			node = node->rb_right;
	}

	return NULL;
}

static void insert_range_bysize(struct evl_heap *heap, struct evl_heap_range *r)
{
	struct rb_node **new = &heap->size_tree.rb_node, *parent = NULL;
	struct evl_heap_range *p;

	while (*new) {
		p = container_of(*new, struct evl_heap_range, size_node);
		parent = *new;
		if (r->size <= p->size)
			new = &((*new)->rb_left);
		else
			new = &((*new)->rb_right);
	}

	rb_link_node(&r->size_node, parent, new);
	lkl_evl_rb_insert_color(&r->size_node, &heap->size_tree);
}

static void insert_range_byaddr(struct evl_heap *heap, struct evl_heap_range *r)
{
	struct rb_node **new = &heap->addr_tree.rb_node, *parent = NULL;
	struct evl_heap_range *p;

	while (*new) {
		p = container_of(*new, struct evl_heap_range, addr_node);
		parent = *new;
		if (r < p)
			new = &((*new)->rb_left);
		else
			new = &((*new)->rb_right);
	}

	rb_link_node(&r->addr_node, parent, new);
	lkl_evl_rb_insert_color(&r->addr_node, &heap->addr_tree);
}

static int reserve_page_range(struct evl_heap *heap, size_t size)
{
	struct evl_heap_range *new, *splitr;

	/* Find a suitable range of pages covering 'size'. */
	new = search_size_ge(&heap->size_tree, size);
	if (new == NULL)
		return -1;

	lkl_evl_rb_erase(&new->size_node, &heap->size_tree);
	if (new->size == size) {
		lkl_evl_rb_erase(&new->addr_node, &heap->addr_tree);
		return addr_to_pagenr(heap, new);
	}

	/*
	 * The free range fetched is larger than what we need: split
	 * it in two, the upper part is returned to the caller, the
	 * lower part is sent back to the free list, which makes
	 * reindexing by address pointless.
	 */
	splitr = new;
	splitr->size -= size;
	new = (struct evl_heap_range *)((void *)new + splitr->size);
	insert_range_bysize(heap, splitr);

	return addr_to_pagenr(heap, new);
}

static void release_page_range(struct evl_heap *heap,
			void *page, size_t size)
{
	struct evl_heap_range *freed = page, *left, *right;
	bool addr_linked = false;

	freed->size = size;

	left = search_left_mergeable(heap, freed);
	if (left) {
		lkl_evl_rb_erase(&left->size_node, &heap->size_tree);
		left->size += freed->size;
		freed = left;
		addr_linked = true;
	}

	right = search_right_mergeable(heap, freed);
	if (right) {
		lkl_evl_rb_erase(&right->size_node, &heap->size_tree);
		freed->size += right->size;
		if (addr_linked)
			lkl_evl_rb_erase(&right->addr_node, &heap->addr_tree);
		else
			lkl_evl_rb_replace_node(&right->addr_node, &freed->addr_node,
					&heap->addr_tree);
	} else if (!addr_linked)
		insert_range_byaddr(heap, freed);

	insert_range_bysize(heap, freed);
	mark_pages(heap, addr_to_pagenr(heap, page),
		size >> EVL_HEAP_PAGE_SHIFT, page_free);
}

static void add_page_front(struct evl_heap *heap,
			int pg, int log2size)
{
	struct evl_heap_pgentry *new, *head, *next;
	int ilog;

	/* Insert page at front of the per-bucket page list. */

	ilog = log2size - EVL_HEAP_MIN_LOG2;
	new = &heap->pagemap[pg];
	if (heap->buckets[ilog] == -1U) {
		heap->buckets[ilog] = pg;
		new->prev = new->next = pg;
	} else {
		head = &heap->pagemap[heap->buckets[ilog]];
		new->prev = heap->buckets[ilog];
		new->next = head->next;
		next = &heap->pagemap[new->next];
		next->prev = pg;
		head->next = pg;
		heap->buckets[ilog] = pg;
	}
}

static void remove_page(struct evl_heap *heap,
			int pg, int log2size)
{
	struct evl_heap_pgentry *old, *prev, *next;
	int ilog = log2size - EVL_HEAP_MIN_LOG2;

	/* Remove page from the per-bucket page list. */

	old = &heap->pagemap[pg];
	if (pg == old->next)
		heap->buckets[ilog] = -1U;
	else {
		if (pg == heap->buckets[ilog])
			heap->buckets[ilog] = old->next;
		prev = &heap->pagemap[old->prev];
		prev->next = old->next;
		next = &heap->pagemap[old->next];
		next->prev = old->prev;
	}
}

static void move_page_front(struct evl_heap *heap,
			int pg, int log2size)
{
	int ilog = log2size - EVL_HEAP_MIN_LOG2;

	/* Move page at front of the per-bucket page list. */

	if (heap->buckets[ilog] == pg)
		return;	 /* Already at front, no move. */

	remove_page(heap, pg, log2size);
	add_page_front(heap, pg, log2size);
}

static void move_page_back(struct evl_heap *heap,
			int pg, int log2size)
{
	struct evl_heap_pgentry *old, *last, *head, *next;
	int ilog;

	/* Move page at end of the per-bucket page list. */

	old = &heap->pagemap[pg];
	if (pg == old->next) /* Singleton, no move. */
		return;

	remove_page(heap, pg, log2size);

	ilog = log2size - EVL_HEAP_MIN_LOG2;
	head = &heap->pagemap[heap->buckets[ilog]];
	last = &heap->pagemap[head->prev];
	old->prev = head->prev;
	old->next = last->next;
	next = &heap->pagemap[old->next];
	next->prev = pg;
	last->next = pg;
}

static void *add_free_range(struct evl_heap *heap,
			size_t bsize, int log2size)
{
	int pg;

	pg = reserve_page_range(heap, ALIGN(bsize, EVL_HEAP_PAGE_SIZE));
	if (pg < 0)
		return NULL;

	/*
	 * Update the page entry.  If @log2size is non-zero
	 * (i.e. bsize < EVL_HEAP_PAGE_SIZE), bsize is (1 << log2Size)
	 * between 2^EVL_HEAP_MIN_LOG2 and 2^(EVL_HEAP_PAGE_SHIFT -
	 * 1).  Save the log2 power into entry.type, then update the
	 * per-page allocation bitmap to reserve the first block.
	 *
	 * Otherwise, we have a larger block which may span multiple
	 * pages: set entry.type to page_list, indicating the start of
	 * the page range, and entry.bsize to the overall block size.
	 */
	if (log2size) {
		heap->pagemap[pg].type = log2size;
		/*
		 * Mark the first object slot (#0) as busy, along with
		 * the leftmost bits we won't use for this log2 size.
		 */
		heap->pagemap[pg].map = ~gen_block_mask(log2size) | 1;
		/*
		 * Insert the new page at front of the per-bucket page
		 * list, enforcing the assumption that pages with free
		 * space live close to the head of this list.
		 */
		add_page_front(heap, pg, log2size);
	} else {
		heap->pagemap[pg].type = page_list;
		heap->pagemap[pg].bsize = (u32)bsize;
		mark_pages(heap, pg + 1,
			(bsize >> EVL_HEAP_PAGE_SHIFT) - 1, page_cont);
	}

	heap->used_size += bsize;

	return pagenr_to_addr(heap, pg);
}

static void evl_setup_heap_common(struct evl_heap *heap, void *membase,
				  size_t size, struct evl_heap_pgentry *pagemap,
				  bool embedded_pagemap)
{
	int n;

	/* Reset bucket page lists, all empty. */
	for (n = 0; n < EVL_HEAP_MAX_BUCKETS; n++)
		heap->buckets[n] = -1U;

	raw_spin_lock_init(&heap->lock);
	heap->pagemap = pagemap;
	heap->membase = membase;
	heap->usable_size = size;
	heap->used_size = 0;
	heap->embedded_pagemap = embedded_pagemap;

	/*
	 * The free page pool is maintained as a set of ranges of
	 * contiguous pages indexed by address and size in rbtrees.
	 * Initially, we have a single range in those trees covering
	 * the whole memory we have been given for the heap. Over
	 * time, that range will be split then possibly re-merged back
	 * as allocations and deallocations take place.
	 */
	heap->size_tree = RB_ROOT;
	heap->addr_tree = RB_ROOT;
	release_page_range(heap, membase, size);
}

int evl_init_heap(struct evl_heap *heap, void *membase, size_t size)
{
	struct evl_heap_pgentry *pagemap;
	int nrpages;

	inband_context_only();

	if (size > EVL_HEAP_MAX_HEAPSZ || !PAGE_ALIGNED(size))
		return -EINVAL;

	nrpages = size >> EVL_HEAP_PAGE_SHIFT;
	pagemap = kzalloc(sizeof(struct evl_heap_pgentry) * nrpages,
			  GFP_KERNEL);
	if (pagemap == NULL)
		return -ENOMEM;

	evl_setup_heap_common(heap, membase, size, pagemap, false);

	return 0;
}
EXPORT_SYMBOL_GPL(evl_init_heap);

int evl_init_heap_in_region(struct evl_heap *heap,
			    struct evl_mem_region *region)
{
	size_t total, pagemap_bytes, usable;
	struct evl_heap_pgentry *pagemap;
	unsigned long nr_evl_pages;

	if (!region || !region->active || !region->vaddr ||
	    !PAGE_ALIGNED(region->size))
		return -EINVAL;

	total = region->size;
	if (total > EVL_HEAP_MAX_HEAPSZ)
		return -EINVAL;

	nr_evl_pages = total >> EVL_HEAP_PAGE_SHIFT;
	pagemap_bytes = PAGE_ALIGN(nr_evl_pages * sizeof(struct evl_heap_pgentry));
	if (pagemap_bytes >= total)
		return -EINVAL;

	usable = total - pagemap_bytes;
	pagemap = region->vaddr;
	memset(pagemap, 0, pagemap_bytes);

	evl_setup_heap_common(heap, (u8 *)region->vaddr + pagemap_bytes,
			      usable, pagemap, true);

	return 0;
}
EXPORT_SYMBOL_GPL(evl_init_heap_in_region);

void evl_destroy_heap(struct evl_heap *heap)
{
	inband_context_only();

	if (!heap->embedded_pagemap)
		kfree(heap->pagemap);
	heap->pagemap = NULL;
	heap->membase = NULL;
	heap->usable_size = 0;
}
EXPORT_SYMBOL_GPL(evl_destroy_heap);

void *evl_alloc_chunk(struct evl_heap *heap, size_t size)
{
	int log2size, ilog, pg, b = -1;
	unsigned long flags;
	size_t bsize;
	void *block;

	if (size == 0)
		return NULL;

	if (size < EVL_HEAP_MIN_ALIGN) {
		bsize = size = EVL_HEAP_MIN_ALIGN;
		log2size = EVL_HEAP_MIN_LOG2;
	} else {
		log2size = ilog2(size);
		if (log2size < EVL_HEAP_PAGE_SHIFT) {
			if (size & (size - 1))
				log2size++;
			bsize = 1 << log2size;
		} else
			bsize = ALIGN(size, EVL_HEAP_PAGE_SIZE);
	}

	/*
	 * Allocate entire pages directly from the pool whenever the
	 * block is larger or equal to EVL_HEAP_PAGE_SIZE.  Otherwise,
	 * use bucketed memory.
	 *
	 * NOTE: Fully busy pages from bucketed memory are moved back
	 * at the end of the per-bucket page list, so that we may
	 * always assume that either the heading page has some room
	 * available, or no room is available from any page linked to
	 * this list, in which case we should immediately add a fresh
	 * page.
	 */
	raw_spin_lock_irqsave(&heap->lock, flags);

	if (bsize >= EVL_HEAP_PAGE_SIZE)
		/* Add a range of contiguous free pages. */
		block = add_free_range(heap, bsize, 0);
	else {
		ilog = log2size - EVL_HEAP_MIN_LOG2;
		EVL_WARN_ON(MEMORY, ilog < 0 || ilog >= EVL_HEAP_MAX_BUCKETS);
		pg = heap->buckets[ilog];
		/*
		 * Find a block in the heading page if any. If there
		 * is none, there won't be any down the list: add a
		 * new page right away.
		 */
		if (pg < 0 || heap->pagemap[pg].map == -1U)
			block = add_free_range(heap, bsize, log2size);
		else {
			b = ffs(~heap->pagemap[pg].map) - 1;
			/*
			 * Got one block from the heading per-bucket
			 * page, tag it as busy in the per-page
			 * allocation map.
			 */
			heap->pagemap[pg].map |= (1U << b);
			heap->used_size += bsize;
			block = heap->membase +
				(pg << EVL_HEAP_PAGE_SHIFT) +
				(b << log2size);
			if (heap->pagemap[pg].map == -1U)
				move_page_back(heap, pg, log2size);
		}
	}

	raw_spin_unlock_irqrestore(&heap->lock, flags);

	return block;
}
EXPORT_SYMBOL_GPL(evl_alloc_chunk);

void evl_free_chunk(struct evl_heap *heap, void *block)
{
	unsigned long pgoff, boff;
	int log2size, pg, n;
	unsigned long flags;
	size_t bsize;
	u32 oldmap;

	raw_spin_lock_irqsave(&heap->lock, flags);

	/* Compute the heading page number in the page map. */
	pgoff = block - heap->membase;
	pg = pgoff >> EVL_HEAP_PAGE_SHIFT;

	if (!page_is_valid(heap, pg))
		goto bad;

	switch (heap->pagemap[pg].type) {
	case page_list:
		bsize = heap->pagemap[pg].bsize;
		EVL_WARN_ON(MEMORY, (bsize & (EVL_HEAP_PAGE_SIZE - 1)) != 0);
		release_page_range(heap, pagenr_to_addr(heap, pg), bsize);
		break;

	default:
		log2size = heap->pagemap[pg].type;
		bsize = (1 << log2size);
		EVL_WARN_ON(MEMORY, bsize >= EVL_HEAP_PAGE_SIZE);
		boff = pgoff & ~EVL_HEAP_PAGE_MASK;
		if ((boff & (bsize - 1)) != 0) /* Not at block start? */
			goto bad;

		n = boff >> log2size; /* Block position in page. */
		oldmap = heap->pagemap[pg].map;
		heap->pagemap[pg].map &= ~(1U << n);

		/*
		 * If the page the block was sitting on is fully idle,
		 * return it to the pool. Otherwise, check whether
		 * that page is transitioning from fully busy to
		 * partially busy state, in which case it should move
		 * toward the front of the per-bucket page list.
		 */
		if (heap->pagemap[pg].map == ~gen_block_mask(log2size)) {
			remove_page(heap, pg, log2size);
			release_page_range(heap, pagenr_to_addr(heap, pg),
					EVL_HEAP_PAGE_SIZE);
		} else if (oldmap == -1U)
			move_page_front(heap, pg, log2size);
	}

	heap->used_size -= bsize;

	raw_spin_unlock_irqrestore(&heap->lock, flags);

	return;
bad:
	raw_spin_unlock_irqrestore(&heap->lock, flags);

	EVL_WARN(MEMORY, 1, "invalid block %p in heap %s",
		block, heap == &evl_shared_heap ?
		"shared" : "system");
}
EXPORT_SYMBOL_GPL(evl_free_chunk);

ssize_t evl_check_chunk(struct evl_heap *heap, void *block)
{
	unsigned long pg, pgoff, boff;
	ssize_t ret = -EINVAL;
	unsigned long flags;
	size_t bsize;

	raw_spin_lock_irqsave(&heap->lock, flags);

	/* Calculate the page number from the block address. */
	pgoff = block - heap->membase;
	pg = pgoff >> EVL_HEAP_PAGE_SHIFT;
	if (page_is_valid(heap, pg)) {
		if (heap->pagemap[pg].type == page_list)
			bsize = heap->pagemap[pg].bsize;
		else {
			bsize = (1 << heap->pagemap[pg].type);
			boff = pgoff & ~EVL_HEAP_PAGE_MASK;
			if ((boff & (bsize - 1)) != 0) /* Not at block start? */
				goto out;
		}
		ret = (ssize_t)bsize;
	}
out:
	raw_spin_unlock_irqrestore(&heap->lock, flags);

	return ret;
}
EXPORT_SYMBOL_GPL(evl_check_chunk);

static struct evl_mem_region evl_mem_regions[EVL_MAX_MEM_REGIONS];
static DEFINE_HARD_SPINLOCK(evl_mem_regions_lock);
static bool evl_boot_alloc_sealed;

static struct evl_mem_region *evl_mem_claim_slot(void)
{
	unsigned long flags;
	int i;

	raw_spin_lock_irqsave(&evl_mem_regions_lock, flags);
	for (i = 0; i < EVL_MAX_MEM_REGIONS; i++) {
		if (!evl_mem_regions[i].active) {
			memset(&evl_mem_regions[i], 0,
			       sizeof(evl_mem_regions[i]));
			evl_mem_regions[i].active = true;
			raw_spin_unlock_irqrestore(&evl_mem_regions_lock, flags);
			return &evl_mem_regions[i];
		}
	}
	raw_spin_unlock_irqrestore(&evl_mem_regions_lock, flags);

	return NULL;
}

static void evl_mem_release_slot(struct evl_mem_region *region)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&evl_mem_regions_lock, flags);
	memset(region, 0, sizeof(*region));
	raw_spin_unlock_irqrestore(&evl_mem_regions_lock, flags);
}

void evl_mem_seal_boot_alloc(void)
{
	WRITE_ONCE(evl_boot_alloc_sealed, true);
	smp_mb();
	printk(EVL_INFO "boot memory allocation sealed\n");
}
EXPORT_SYMBOL_GPL(evl_mem_seal_boot_alloc);

bool evl_mem_boot_alloc_is_sealed(void)
{
	return READ_ONCE(evl_boot_alloc_sealed);
}
EXPORT_SYMBOL_GPL(evl_mem_boot_alloc_is_sealed);

struct evl_mem_region *evl_mem_register_region(const char *name,
					       enum evl_mem_region_tag tag,
					       void *vaddr,
					       size_t size,
					       struct page **pages,
					       unsigned long nr_pages,
					       unsigned long flags)
{
	struct evl_mem_region *r;

	if (!vaddr || !size || !PAGE_ALIGNED(size))
		return ERR_PTR(-EINVAL);

	r = evl_mem_claim_slot();
	if (!r)
		return ERR_PTR(-ENOSPC);

	r->name = name;
	r->tag = tag;
	r->flags = flags;
	r->vaddr = vaddr;
	r->size = size;
	r->raw_vaddr = vaddr;
	r->raw_size = size;
	r->pages = pages;
	r->nr_pages = nr_pages;

	printk(EVL_INFO "registered memory region '%s' [%px..%px] (%zu KB, %s)\n",
	       name, vaddr, (u8 *)vaddr + size, size >> 10,
	       (flags & EVL_MEM_F_PRIVATE) ? "private" : "shared");

	return r;
}
EXPORT_SYMBOL_GPL(evl_mem_register_region);

void evl_mem_unregister_region(struct evl_mem_region *region)
{
	if (!region || !region->active)
		return;

	evl_mem_release_slot(region);
}
EXPORT_SYMBOL_GPL(evl_mem_unregister_region);

struct evl_mem_region *evl_mem_alloc_region(const char *name,
					    enum evl_mem_region_tag tag,
					    size_t size,
					    unsigned long flags)
{
	unsigned long data_pages, meta_pages = 0, total_pages, i;
	struct evl_mem_region *r;
	struct page **tmp_pages;
	void *raw_vaddr;

	if (READ_ONCE(evl_boot_alloc_sealed))
		return ERR_PTR(-EPERM);

	inband_context_only();

	if (!size)
		return ERR_PTR(-EINVAL);

	size = PAGE_ALIGN(size);
	data_pages = size >> PAGE_SHIFT;

	/*
	 * Reserve head metadata pages inside the same vmap so that the
	 * struct page * tracking array lives inside EVL's registered space
	 * rather than in Linux's kmalloc slab.
	 */
	for (;;) {
		unsigned long next_meta;

		total_pages = data_pages + meta_pages;
		next_meta = PAGE_ALIGN(total_pages * sizeof(struct page *)) >> PAGE_SHIFT;
		if (next_meta == meta_pages)
			break;
		meta_pages = next_meta;
	}

	r = evl_mem_claim_slot();
	if (!r)
		return ERR_PTR(-ENOSPC);

	tmp_pages = kvcalloc(total_pages, sizeof(struct page *), GFP_KERNEL);
	if (!tmp_pages) {
		evl_mem_release_slot(r);
		return ERR_PTR(-ENOMEM);
	}

	for (i = 0; i < total_pages; i++) {
		tmp_pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!tmp_pages[i])
			goto fail_pages;
	}

	raw_vaddr = vmap(tmp_pages, total_pages, VM_MAP, PAGE_KERNEL);
	if (!raw_vaddr)
		goto fail_pages;

	memcpy(raw_vaddr, tmp_pages, total_pages * sizeof(struct page *));
	kvfree(tmp_pages);

	r->name = name;
	r->tag = tag;
	r->flags = flags | EVL_MEM_F_VMAPPED;
	r->raw_vaddr = raw_vaddr;
	r->raw_size = total_pages << PAGE_SHIFT;
	r->vaddr = (u8 *)raw_vaddr + (meta_pages << PAGE_SHIFT);
	r->size = size;
	r->nr_pages = total_pages;
	r->meta_pages = meta_pages;
	r->pages = raw_vaddr;

	printk(EVL_INFO "allocated EVL memory region '%s' [%px..%px] (%zu KB data, %lu meta pages, %s)\n",
	       name, r->vaddr, (u8 *)r->vaddr + r->size, r->size >> 10,
	       meta_pages, (flags & EVL_MEM_F_PRIVATE) ? "private" : "shared");

	return r;

fail_pages:
	while (i-- > 0)
		__free_page(tmp_pages[i]);
	kvfree(tmp_pages);
	evl_mem_release_slot(r);
	return ERR_PTR(-ENOMEM);
}
EXPORT_SYMBOL_GPL(evl_mem_alloc_region);

struct evl_mem_region *evl_mem_alloc_guarded_slots(const char *name,
						   enum evl_mem_region_tag tag,
						   unsigned int nr_slots,
						   size_t slot_size,
						   unsigned long flags)
{
	unsigned long pages_per_slot, data_pages, meta_pages = 0, total_pages;
	struct page **meta_tmp = NULL;
	struct evl_mem_region *r;
	void *meta_vaddr = NULL;
	unsigned int s, mapped_slots = 0;
	unsigned long i, p;

	if (READ_ONCE(evl_boot_alloc_sealed))
		return ERR_PTR(-EPERM);

	inband_context_only();

	if (!nr_slots || !slot_size || !PAGE_ALIGNED(slot_size))
		return ERR_PTR(-EINVAL);

	pages_per_slot = slot_size >> PAGE_SHIFT;
	data_pages = (unsigned long)nr_slots * pages_per_slot;

	/*
	 * Metadata pages hold:
	 *   [0 .. total_pages - 1] struct page *
	 *   [0 .. nr_slots - 1]    void * (slot_vaddrs)
	 */
	for (;;) {
		size_t meta_bytes;
		unsigned long next_meta;

		total_pages = data_pages + meta_pages;
		meta_bytes = total_pages * sizeof(struct page *) +
			     (unsigned long)nr_slots * sizeof(void *);
		next_meta = PAGE_ALIGN(meta_bytes) >> PAGE_SHIFT;
		if (next_meta == meta_pages)
			break;
		meta_pages = next_meta;
	}

	r = evl_mem_claim_slot();
	if (!r)
		return ERR_PTR(-ENOSPC);

	meta_tmp = kvcalloc(meta_pages, sizeof(struct page *), GFP_KERNEL);
	if (!meta_tmp) {
		evl_mem_release_slot(r);
		return ERR_PTR(-ENOMEM);
	}

	for (i = 0; i < meta_pages; i++) {
		meta_tmp[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!meta_tmp[i])
			goto fail_meta_pages;
	}

	meta_vaddr = vmap(meta_tmp, meta_pages, VM_MAP, PAGE_KERNEL);
	if (!meta_vaddr)
		goto fail_meta_pages;

	r->pages = meta_vaddr;
	r->slot_vaddrs = (void **)((struct page **)meta_vaddr + total_pages);
	memcpy(r->pages, meta_tmp, meta_pages * sizeof(struct page *));
	kvfree(meta_tmp);
	meta_tmp = NULL;

	/*
	 * Each slot gets its own vmap() call so Linux's vmalloc allocator
	 * enforces an unmapped PAGE_SIZE guard page between adjacent slots.
	 */
	for (s = 0; s < nr_slots; s++) {
		unsigned long base_idx = meta_pages + (unsigned long)s * pages_per_slot;
		void *sv;

		for (p = 0; p < pages_per_slot; p++) {
			r->pages[base_idx + p] = alloc_page(GFP_KERNEL | __GFP_ZERO);
			if (!r->pages[base_idx + p]) {
				while (p-- > 0) {
					__free_page(r->pages[base_idx + p]);
					r->pages[base_idx + p] = NULL;
				}
				goto fail_slots;
			}
		}

		sv = vmap(&r->pages[base_idx], pages_per_slot, VM_MAP, PAGE_KERNEL);
		if (!sv) {
			for (p = 0; p < pages_per_slot; p++) {
				__free_page(r->pages[base_idx + p]);
				r->pages[base_idx + p] = NULL;
			}
			goto fail_slots;
		}
		r->slot_vaddrs[s] = sv;
		mapped_slots++;
	}

	r->name = name;
	r->tag = tag;
	r->flags = flags | EVL_MEM_F_GUARDED_SLOTS;
	r->raw_vaddr = meta_vaddr;
	r->raw_size = meta_pages << PAGE_SHIFT;
	r->vaddr = meta_vaddr;
	r->size = data_pages << PAGE_SHIFT;
	r->nr_pages = total_pages;
	r->meta_pages = meta_pages;
	r->nr_slots = nr_slots;
	r->slot_size = slot_size;

	printk(EVL_INFO "allocated EVL guarded slots '%s' (%u x %zu KB + 4KB guard/slot, %lu meta pages, %s)\n",
	       name, nr_slots, slot_size >> 10, meta_pages,
	       (flags & EVL_MEM_F_PRIVATE) ? "private" : "shared");

	return r;

fail_slots:
	for (s = 0; s < mapped_slots; s++) {
		unsigned long base_idx = meta_pages + (unsigned long)s * pages_per_slot;

		vunmap(r->slot_vaddrs[s]);
		for (p = 0; p < pages_per_slot; p++)
			__free_page(r->pages[base_idx + p]);
	}
	meta_tmp = kvcalloc(meta_pages, sizeof(struct page *), GFP_KERNEL);
	if (meta_tmp)
		memcpy(meta_tmp, r->pages, meta_pages * sizeof(struct page *));
	vunmap(meta_vaddr);
	if (meta_tmp) {
		for (i = 0; i < meta_pages; i++)
			__free_page(meta_tmp[i]);
		kvfree(meta_tmp);
	}
	evl_mem_release_slot(r);
	return ERR_PTR(-ENOMEM);

fail_meta_pages:
	while (i-- > 0)
		__free_page(meta_tmp[i]);
	kvfree(meta_tmp);
	evl_mem_release_slot(r);
	return ERR_PTR(-ENOMEM);
}
EXPORT_SYMBOL_GPL(evl_mem_alloc_guarded_slots);

void evl_mem_free_region(struct evl_mem_region *region)
{
	struct page **tmp_pages;
	unsigned long i;

	inband_context_only();

	if (!region || !region->active)
		return;

	if (region->flags & EVL_MEM_F_GUARDED_SLOTS) {
		unsigned long pages_per_slot = region->slot_size >> PAGE_SHIFT;
		unsigned int s;
		unsigned long p;

		for (s = 0; s < region->nr_slots; s++) {
			unsigned long base_idx = region->meta_pages +
				(unsigned long)s * pages_per_slot;

			if (region->slot_vaddrs[s])
				vunmap(region->slot_vaddrs[s]);
			for (p = 0; p < pages_per_slot; p++) {
				if (region->pages[base_idx + p])
					__free_page(region->pages[base_idx + p]);
			}
		}

		tmp_pages = kvcalloc(region->meta_pages,
				     sizeof(struct page *), GFP_KERNEL);
		if (tmp_pages)
			memcpy(tmp_pages, region->pages,
			       region->meta_pages * sizeof(struct page *));
		vunmap(region->raw_vaddr);
		if (tmp_pages) {
			for (i = 0; i < region->meta_pages; i++)
				__free_page(tmp_pages[i]);
			kvfree(tmp_pages);
		}
	} else if (region->flags & EVL_MEM_F_VMAPPED) {
		tmp_pages = kvcalloc(region->nr_pages,
				     sizeof(struct page *), GFP_KERNEL);
		if (tmp_pages)
			memcpy(tmp_pages, region->pages,
			       region->nr_pages * sizeof(struct page *));
		vunmap(region->raw_vaddr);
		if (tmp_pages) {
			for (i = 0; i < region->nr_pages; i++)
				__free_page(tmp_pages[i]);
			kvfree(tmp_pages);
		}
	}

	evl_mem_release_slot(region);
}
EXPORT_SYMBOL_GPL(evl_mem_free_region);

int evl_mem_for_each_region(int (*fn)(const struct evl_mem_region *r, void *ctx),
			    void *ctx)
{
	int i, ret = 0;

	for (i = 0; i < EVL_MAX_MEM_REGIONS; i++) {
		if (!evl_mem_regions[i].active)
			continue;
		ret = fn(&evl_mem_regions[i], ctx);
		if (ret)
			break;
	}

	return ret;
}
EXPORT_SYMBOL_GPL(evl_mem_for_each_region);

static struct evl_mem_region *evl_sysheap_region;
static struct evl_mem_region *evl_shm_region;

static int init_shared_heap(void)
{
	struct evl_mem_region *r;
	size_t size;
	void *mem;
	int ret;

	size = CONFIG_EVL_NR_THREADS *
		sizeof(struct __evl_thread_sstate) +
		CONFIG_EVL_NR_MONITORS *
		sizeof(struct __evl_monitor_sstate);
	size = PAGE_ALIGN(size);
	mem = vzalloc(size);
	if (mem == NULL)
		return -ENOMEM;

	ret = evl_init_heap(&evl_shared_heap, mem, size);
	if (ret) {
		vfree(mem);
		return ret;
	}

	r = evl_mem_register_region("evl-shm", EVL_MEM_SHARED_HEAP,
				    mem, size, NULL, size >> PAGE_SHIFT,
				    EVL_MEM_F_SHARED);
	if (IS_ERR(r)) {
		evl_destroy_heap(&evl_shared_heap);
		vfree(mem);
		return PTR_ERR(r);
	}

	evl_shm_region = r;
	evl_shm_size = size;

	return 0;
}

static void cleanup_shared_heap(void)
{
	void *membase = evl_get_heap_base(&evl_shared_heap);

	evl_mem_unregister_region(evl_shm_region);
	evl_shm_region = NULL;
	evl_destroy_heap(&evl_shared_heap);
	vfree(membase);
}

static int init_system_heap(void)
{
	size_t usable = sysheap_size_arg, pagemap_bytes, total_size;
	struct evl_mem_region *r;
	int ret;

	if (usable == 0)
		usable = CONFIG_EVL_COREMEM_SIZE * 1024;
	usable = PAGE_ALIGN(usable);

	/*
	 * Reserve enough room for the embedded pagemap at the front of the
	 * region so usable capacity matches the configured size.
	 */
	pagemap_bytes = PAGE_ALIGN((usable >> EVL_HEAP_PAGE_SHIFT) *
				   sizeof(struct evl_heap_pgentry));
	total_size = PAGE_ALIGN(usable + pagemap_bytes + PAGE_SIZE);

	r = evl_mem_alloc_region("evl-sysheap", EVL_MEM_SYSTEM_HEAP,
				 total_size, EVL_MEM_F_PRIVATE);
	if (IS_ERR(r))
		return PTR_ERR(r);

	ret = evl_init_heap_in_region(&evl_system_heap, r);
	if (ret) {
		evl_mem_free_region(r);
		return ret;
	}

	evl_sysheap_region = r;

	return 0;
}

static void cleanup_system_heap(void)
{
	evl_destroy_heap(&evl_system_heap);
	evl_mem_free_region(evl_sysheap_region);
	evl_sysheap_region = NULL;
}

int __init evl_init_memory(void)
{
	int ret;

	ret = EVL_INIT_CALL(1, init_system_heap());
	if (ret)
		return ret;

	ret = EVL_INIT_CALL(1, init_shared_heap());
	if (ret) {
		cleanup_system_heap();
		return ret;
	}

	return 0;
}

void evl_cleanup_memory(void)
{
	cleanup_shared_heap();
	cleanup_system_heap();
}
