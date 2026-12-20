/*
 * Copyright (c) 2025-2026 The FreeBSD Foundation
 *
 * This software was developed by Björn Zeeb under sponsorship from
 * the FreeBSD Foundation.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/counter.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/sysctl.h>

#include <linux/types.h>
#include <linux/dma-mapping.h>
#include <linux/list.h>
#include <net/page_pool/helpers.h>

#ifdef PAGE_IS_LKPI_PAGE
/* Keep the public page_pool and page layouts unchanged. */
struct lkpi_page_pool {
	struct page_pool	pp;
	struct mtx		lock;
	struct list_head	active;	/* RX ring or skb owns the page */
	struct list_head	idle;	/* mapped, exclusively pool-owned */
	unsigned int		count;
	unsigned int		limit;
	bool			dying;
};

SYSCTL_DECL(_compat_linuxkpi);
SYSCTL_NODE(_compat_linuxkpi, OID_AUTO, page_pool, CTLFLAG_RD | CTLFLAG_MPSAFE,
    0, "LinuxKPI RX page pools");
static bool pp_enabled = true;
/* Bypass both cache operations when disabled; drain idle pages on destroy. */
SYSCTL_BOOL(_compat_linuxkpi_page_pool, OID_AUTO, enabled, CTLFLAG_RWTUN,
    &pp_enabled, 0, "Recycle whole DMA32 RX pages");
static COUNTER_U64_DEFINE_EARLY(pp_hits);
static COUNTER_U64_DEFINE_EARLY(pp_misses);
static COUNTER_U64_DEFINE_EARLY(pp_maps);
static COUNTER_U64_DEFINE_EARLY(pp_unmaps);
SYSCTL_COUNTER_U64(_compat_linuxkpi_page_pool, OID_AUTO, hits, CTLFLAG_RD,
    &pp_hits, "Reused RX pages");
SYSCTL_COUNTER_U64(_compat_linuxkpi_page_pool, OID_AUTO, misses, CTLFLAG_RD,
    &pp_misses, "Eligible RX allocations without a cached page");
SYSCTL_COUNTER_U64(_compat_linuxkpi_page_pool, OID_AUTO, maps, CTLFLAG_RD,
    &pp_maps, "Successful page DMA mappings");
SYSCTL_COUNTER_U64(_compat_linuxkpi_page_pool, OID_AUTO, unmaps, CTLFLAG_RD,
    &pp_unmaps, "Page DMA mappings released");

static void
lkpi_pool_unmap(struct page_pool *pp, struct page *p)
{
	if ((pp->params.flags & PP_FLAG_DMA_MAP) == 0 || p->dma_addr == 0)
		return;
	dma_unmap_page_attrs(pp->params.dev, p->dma_addr, PAGE_SIZE,
	    pp->params.dma_dir, DMA_ATTR_SKIP_CPU_SYNC);
	p->dma_addr = 0;
	counter_u64_add(pp_unmaps, 1);
}

static void
lkpi_pool_free(struct lkpi_page_pool *pool)
{
	mtx_destroy(&pool->lock);
	kfree(pool);
}
#endif

struct page_pool *
linuxkpi_page_pool_create(const struct page_pool_params *ppparams)
{
#ifdef PAGE_IS_LKPI_PAGE
	struct lkpi_page_pool *pool;
#endif
	struct page_pool *pp;
	int error;

#ifdef PAGE_IS_LKPI_PAGE
	pool = kzalloc_node(sizeof(*pool), GFP_KERNEL, ppparams->nid);
	if (pool == NULL)
		return (ERR_PTR(-ENOMEM));
	pp = &pool->pp;
#else
	WARN_ONCE(1, "\n!!! LinuxKPI page pool not supported yet!!!\n\n");
	pp = kzalloc_node(sizeof(*pp), GFP_KERNEL, ppparams->nid);
	if (pp == NULL)
		return (ERR_PTR(-ENOMEM));
#endif

	pp->params = *ppparams;

	if ((pp->params.flags & PP_FLAG_DMA_MAP) != 0) {
		if (pp->params.dma_dir != DMA_FROM_DEVICE &&
		    pp->params.dma_dir != DMA_BIDIRECTIONAL) {
			pr_warn_once("%s: invalid dma_dir %#04x\n",
			    __func__, pp->params.dma_dir);
			error = -EINVAL;
			goto free_pp;
		}
	}

	if ((pp->params.flags & PP_FLAG_DMA_SYNC_DEV) != 0) {
		if ((pp->params.flags & PP_FLAG_DMA_MAP) == 0) {
			pr_warn_once("%s: DMA_SYNC_DEV but no DMA_MAP\n",
			    __func__);
			error = -EINVAL;
			goto free_pp;
		}

		if (pp->params.max_len == 0) {
			pr_warn_once("%s: max_len unset\n", __func__);
			error = -EINVAL;
			goto free_pp;
		}
	}

#ifdef PAGE_IS_LKPI_PAGE
	mtx_init(&pool->lock, "lkpi rx pool", NULL, MTX_DEF);
	INIT_LIST_HEAD(&pool->active);
	INIT_LIST_HEAD(&pool->idle);
	/* Only the whole-page, device-to-host DMA contract used by mt76. */
	if (ppparams->order == 0 && ppparams->offset == 0 &&
	    ppparams->max_len == PAGE_SIZE &&
	    ppparams->dma_dir == DMA_FROM_DEVICE &&
	    ppparams->flags == (PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV))
		pool->limit = MIN(ppparams->pool_size, 256U);
#endif
	return (pp);

free_pp:
	kfree(pp);
	return (ERR_PTR(error));
}

void
linuxkpi_page_pool_destroy(struct page_pool *pp)
{
#ifdef PAGE_IS_LKPI_PAGE
	struct lkpi_page_pool *pool;
	struct page *p;
	LINUX_LIST_HEAD(drain);
	bool last;

	if (pp == NULL)
		return;
	pool = container_of(pp, struct lkpi_page_pool, pp);
	/*
	 * The driver has stopped DMA and its allocation side (NAPI).  Retire
	 * all mappings now, while the device is valid.  A late skb return
	 * must not touch the device; the last active page owns final cleanup.
	 */
	mtx_lock(&pool->lock);
	pool->dying = true;
	list_for_each_entry(p, &pool->active, lru)
		lkpi_pool_unmap(pp, p);
	list_for_each_entry(p, &pool->idle, lru) {
		lkpi_pool_unmap(pp, p);
		p->pp = NULL;
	}
	list_splice_init(&pool->idle, &drain);
	last = list_empty(&pool->active);
	mtx_unlock(&pool->lock);
	if (last)
		lkpi_pool_free(pool);
	while (!list_empty(&drain)) {
		p = list_first_entry(&drain, struct page, lru);
		list_del_init(&p->lru);
		put_page(p);
	}
#else
	kfree(pp);
#endif
}

/* ---------------------------------------------------------------------------- */

struct page *
linuxkpi_page_pool_alloc_frag(struct page_pool *pp, uint32_t *offset,
    size_t size, gfp_t gfp)
{
#ifdef PAGE_IS_LKPI_PAGE
	struct lkpi_page_pool *pool;
	struct page *p;
	dma_addr_t dma;

	if (size > PAGE_SIZE) {
		pr_warn_once("%s: size %zu > PAGE_SIZE\n", __func__, size);
		return (NULL);
	}

	pool = container_of(pp, struct lkpi_page_pool, pp);
	/* Do not satisfy zeroing, locality or other special requests here. */
	if (pool->limit != 0 && READ_ONCE(pp_enabled) &&
	    gfp == (GFP_ATOMIC | __GFP_NOWARN | GFP_DMA32)) {
		mtx_lock(&pool->lock);
		p = list_first_entry_or_null(&pool->idle, struct page, lru);
		if (p != NULL) {
			list_move(&p->lru, &pool->active);
			pool->count--;
		}
		mtx_unlock(&pool->lock);
		if (p != NULL) {
			counter_u64_add(pp_hits, 1);
			goto sync;
		}
		counter_u64_add(pp_misses, 1);
	}
	p = alloc_page(gfp);
	if (p == NULL)
		return (NULL);

	if ((pp->params.flags & PP_FLAG_DMA_MAP) != 0) {
		dma = dma_map_page_attrs(pp->params.dev, p, 0, PAGE_SIZE,
		    pp->params.dma_dir, DMA_ATTR_SKIP_CPU_SYNC);
		if (dma_mapping_error(pp->params.dev, dma)) {
			put_page(p);
			return (NULL);
		}

		p->dma_addr = dma;
		counter_u64_add(pp_maps, 1);
	}
	p->pp = pp;
	mtx_lock(&pool->lock);
	list_add(&p->lru, &pool->active);
	mtx_unlock(&pool->lock);

sync:
	if (offset != NULL)
		*offset = 0;
	if ((pp->params.flags & PP_FLAG_DMA_SYNC_DEV) != 0)
		dma_sync_single_for_device(pp->params.dev, p->dma_addr, PAGE_SIZE,
		    pp->params.dma_dir);

	return (p);
#else
	return (NULL);
#endif /* PAGE_IS_LKPI_PAGE */
}

struct page *
linuxkpi_page_pool_dev_alloc_frag(struct page_pool *pp, uint32_t *offset,
    size_t size)
{
	gfp_t gfp;

	gfp = (GFP_ATOMIC | __GFP_NOWARN);
	return (page_pool_alloc_frag(pp, offset, size, gfp));
}

#ifdef PAGE_IS_LKPI_PAGE
/*
 * Only explicit returns can recycle.  A plain final put_page() must also
 * unlink the page before its LinuxKPI shadow is cleared.  Neither path
 * may dereference the pool after dropping its last active page.
 */
static bool
lkpi_pool_return(struct page *page, bool recycle)
{
	struct lkpi_page_pool *pool;
	struct page_pool *pp;
	bool last;

	pp = page->pp;
	pool = container_of(pp, struct lkpi_page_pool, pp);
	mtx_lock(&pool->lock);
	/* Keep only direct, low-address mappings in the idle list. */
	if (recycle && READ_ONCE(pp_enabled) && !pool->dying &&
	    pool->count < pool->limit &&
	    page_to_phys(page) <= BUS_SPACE_MAXADDR_32BIT &&
	    page->dma_addr == page_to_phys(page)) {
		list_move(&page->lru, &pool->idle);
		pool->count++;
		mtx_unlock(&pool->lock);
		return (true);
	}
	list_del_init(&page->lru);
	lkpi_pool_unmap(pp, page);
	page->pp = NULL;
	last = pool->dying && list_empty(&pool->active);
	mtx_unlock(&pool->lock);
	if (last)
		lkpi_pool_free(pool);
	return (false);
}

void
linuxkpi_page_pool_detach(struct page *page)
{
	(void)lkpi_pool_return(page, false);
}
#endif

void
linuxkpi_page_pool_put_full_page(struct page_pool *pp __unused, struct page *page,
    bool allow_direct __unused)
{
#ifdef PAGE_IS_LKPI_PAGE
	/*
	 * Older mt76 modules passed vm_page as pp. Trust the page owner.
	 * Shared pages keep their owner until the final wire is dropped.
	 */
	if (page->pp != NULL &&
	    atomic_load_int(&page->vm_page->ref_count) == 1 &&
	    lkpi_pool_return(page, true))
		return;
#endif
	put_page(page);
}

dma_addr_t
linuxkpi_page_pool_get_dma_addr(const struct page *page)
{

	KASSERT(page != NULL, ("%s: page %p\n", __func__, page));

#ifdef PAGE_IS_LKPI_PAGE
	return (page->dma_addr);
#else
	return (0);
#endif
}
