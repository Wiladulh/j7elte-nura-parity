/* SPDX-License-Identifier: GPL-2.0 */
/*
 * panfrost7580_gem.c - BO alloc/import/export/mmap for the T720 port.
 *
 * v5.2 reference: panfrost_gem.c (96 LOC): CREATE via drm_gem_shmem_create,
 * MMAP via drm_gem_mmap + drm_gem_shmem_mmap, WAIT via dma_resv_wait_timeout,
 * GET_PARAM/GET_BO_OFFSET trivially. Adapted to 3.10:
 *
 *  - drm_gem_shmem_* does not exist: SHMEM path mirrors drm_gem_object_init's
 *    own shmem_file_setup + shmem_read_mapping_page per page (mm/shmem.c).
 *    CREATE_BO allocates SHMEM (general BOs carry no contiguity
 *    requirement, so Mesa's 16 MiB tiler heap succeeds where CMA/swiotlb
 *    fails ENOMEM). The CMA path (drm_gem_object_init + dma_alloc_attrs
 *    WRITE_COMBINE, exynos/drm_gem_cma shape) is retained for WC scanout
 *    sharing only, never CREATE_BO. CMA uses
 *    plain WRITE_COMBINE only (arm64 dma-mapping honours exactly this
 *    attr; NO_KERNEL_MAPPING is ignored by the arm64 backend and
 *    FORCE_CONTIGUOUS is a display-side mistaken carry-over, so neither
 *    is set here).
 *  - CPU mmap is FAULT-DRIVEN for local SHMEM BOs (gpu31-mmaprefs).
 *    The driver's own .mmap resolves the fake offset in its own
 *    manager (gpu31-mmlock: the 3.10 core offset manager is unlocked
 *    and unsafe from the free_job workqueue), installs this driver's
 *    gem_vm_ops and the VM_IO|VM_PFNMAP|VM_DONTEXPAND|VM_DONTDUMP
 *    flags; the handler clears VM_PFNMAP, sets VM_MIXEDMAP and leaves
 *    the faults to
 *    p7580_gem_fault(), which inserts bo->pages[off] with
 *    vm_insert_page() -- the udl_gem_mmap/udl_gem_fault shape, the
 *    in-tree 3.10 precedent (no vm_ops swap, no second ops table; the
 *    earlier "post-hoc MIXEDMAP breaks the core contract" note was
 *    the dma_mmap_attrs pgoff -ENXIO of gpu31-mmap2, not the flags).
 *    vm_insert_page() takes one page reference per PTE
 *    (insert_page's get_page + page_add_file_rmap) and the mm drops
 *    it when the PTE goes away, so a page the CPU wrote cannot be
 *    recycled under a live mapping. The gpu31-shaderbo loss -- the
 *    whole FS ISA page zeroed by the page allocator while the BO and
 *    its mapping were live -- is exactly the missing reference of the
 *    old remap_pfn_range/VM_PFNMAP shape.
 *    On top of the per-PTE references the mapping itself holds one
 *    reference per page for as long as any VMA maps the BO
 *    (p7580_gem_vm_get/p7580_gem_map_pin on the 0->1 VMA, dropped by
 *    p7580_gem_vm_put/p7580_gem_map_unpin on the 1->0 close), so the
 *    pages stay put even for the part of the BO that no fault has
 *    touched yet. VM_DONTCOPY (as the vendor kbase mapping sets, same
 *    device) keeps fork from duplicating a VMA whose close would
 *    otherwise release a reference no vm_ops->open ever took -- 3.10
 *    dup_mmap does not call ->open. CMA keeps the immediate
 *    dma_mmap_attrs path (WC scanout, dma_alloc-owned memory) and
 *    imported BOs keep remap_pfn_range over the exporter's live
 *    attachment (their pages belong to the exporter; bo->sgt pins
 *    them). WC/cached prot selection is exynos update_vm_cache_attr
 *    shape.
 *  - WAIT_BO mirrors v5.2 panfrost_wait_bo: dma_resv_wait_timeout on the
 *    embedded 0002 resv (locked inside the shim; no outer lock needed).
 *    Timeout arrives in jiffies (caller converts ns via nsecs_to_jiffies).
 *  - PRIME export mirrors 3.10 drm_gem_map_dma_buf (drm_prime.c:67-82):
 *    get_sg_table + dma_map_sg; the dma_buf_ops are the stock
 *    drm_gem_prime_dmabuf_ops via drm_gem_prime_export. Import mirrors
 *    drm_gem_prime_import (attach + map + import_sg_table) but keeps
 *    ATTACHMENT-BACKED sharing (review F1 on the display patch:
 *    never import-by-copy). import_sg_table builds a SHMEM-backed BO
 *    whose sgt IS the live exporter attachment mapping (drm_prime.c:500
 *    passes exactly this pointer in); free tears it down with
 *    drm_prime_gem_destroy (unmap + detach + put). vmap holds one GEM
 *    object reference per live CPU mapping (review F2), released in
 *    vunmap; the NULL check there rejects foreign pointers.
 *  - The driver-private IOVA allocator is a per-device drm_mm owned by
 *    struct p7580_dev (header): create/fini init/takedown it, and alloc
 *    inserts each BO's embedded drm_mm_node (free removes the node, so
 *    the range is really returned). Ranges are PAGE_SHIFT units like
 *    every 3.10 drm_mm caller (drm_gem.c, ttm_bo.c).
 *
 * SHIM-CALLSITES are marked 0001/0002 (fence/resv). 0003/0004 (syncobj/
 * sched) belong to the jobs slice; this file only exposes the embedded
 * resv for SUBMIT to lock. <drm/drm.h> (not "drm.h") resolves through
 * -I include/uapi like the rest of the tree.
 */

#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/dma-attrs.h>
#include <linux/dma-buf.h>
#include <linux/highmem.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/scatterlist.h>
#include <linux/shmem_fs.h>
#include <linux/vmalloc.h>
#include <linux/sched.h>
#include <asm/cacheflush.h>	/* __dma_{map,unmap}_area for COHERENCY_NONE */


#include <drm/drmP.h>
#include <drm/drm.h>

#include <linux/dma-fence.h>		/* 0001 */
#include <linux/dma-resv.h>		/* 0002 */

#include "panfrost7580_gem.h"

struct p7580_bo *to_p7580_bo(struct drm_gem_object *obj)
{
	return container_of(obj, struct p7580_bo, base);
}

/* ------------------------------------------------------------------ */
/* COHERENCY_NONE data sync (the model: who maintains which alias).   */
/*                                                                     */
/* This SoC is COHERENCY_NONE (kbase forces system_coherency NONE; no  */
/* ACE; DT has no system-coherency property). The GPU reads/writes     */
/* DRAM directly through its own MMU; the CPU reaches the same         */
/* physical pages through two aliases the architecture does NOT keep   */
/* coherent for us:                                                    */
/*                                                                     */
/*  (a) kernel linear map (page_address / kmap): d-cacheable. Every    */
/*      CPU touch installs lines here.                                 */
/*  (b) userspace WC mmap (MT_NORMAL_NC, pgprot_writecombine): never   */
/*      cached, so no alias lines — but writes may sit in the store    */
/*      buffer/combining buffer until drained.                         */
/*  (c) the GPU port: reads/writes DRAM, bypassing the CPU caches.     */
/*                                                                     */
/* gpu31-cachedir: the DIRECTION argument of the sync call is what      */
/* selects the cache op, and exactly one of the two ops is legal at    */
/* each point in a BO's life. arm64 3.10 backend (dma-mapping.c +       */
/* cache.S, verified in-tree):                                         */
/*                                                                     */
/*   dma_sync_single_for_device(dir) -> __dma_map_area(dir)            */
/*       DMA_TO_DEVICE, DMA_BIDIRECTIONAL -> __dma_clean_range         */
/*                                            (writeback: DIRTY->DRAM) */
/*       DMA_FROM_DEVICE                 -> __dma_inv_range (DISCARD)  */
/*   dma_sync_single_for_cpu(dir)    -> __dma_unmap_area(dir)          */
/*       DMA_TO_DEVICE                   -> no op                      */
/*       DMA_FROM_DEVICE, BIDIRECTIONAL  -> __dma_inv_range (DISCARD)  */
/*   dma_unmap_page(dir)             -> __dma_unmap_area(dir)          */
/*                                                                     */
/* The rule that bites: an INVALIDATE THROWS DIRTY LINES AWAY. A       */
/* dirty line is the only copy of the bytes the CPU just wrote, so a   */
/* CPU-filled range must be CLEANED before anything invalidates it;    */
/* "invalidate for freshness" without a preceding clean silently       */
/* reverts the buffer to its older DRAM contents (the "shader BO      */
/* reads back as zeros" signature). Conversely a read that must see    */
/* device or WC-written bytes needs the invalidate, because the        */
/* kernel linear alias (a) may still hold stale CLEAN lines from an    */
/* earlier read of the same page. Hence the only safe compound op for  */
/* "read what the CPU/GPU just produced" is CLEAN-THEN-INVALIDATE.     */
/* Ordering table (implementation: the two helpers below):              */
/*                                                                     */
/*  1. CREATE + CPU FILL: userspace WC writes (b) go straight to DRAM  */
/*     (no cache lines); kernel-side fills (kmap/vmap) dirty (a).      */
/*  2. BIND (first map_bo, before the AS0 walk):                       */
/*     dma_map_page(..., DMA_BIDIRECTIONAL) = clean of (a); PTEs come  */
/*     from p7580_bo_dma_addr so the GPU and the CPU sync address the  */
/*     same bus range.                                                 */
/*  3. SUBMIT (CPU -> GPU): p7580_gem_clean_for_device() =             */
/*     sync_for_device(DMA_TO_DEVICE) = CLEAN ONLY. It must never      */
/*     discard; it runs after the CPU filled the descriptors/payloads  */
/*     and before the job is queued. Its trailing dsb also drains the  */
/*     submitting thread's WC store buffer (alias b), so "CPU wrote    */
/*     it" implies "DRAM has it before the doorbell".                  */
/*  4. SNAPSHOT / DUMP READ (kernel reads BO bytes for a trace):       */
/*     p7580_gem_invalidate_for_cpu() = clean THEN invalidate, so the  */
/*     kmap read misses stale (a) lines and sees DRAM, without losing  */
/*     a dirty line. Before gpu31-cachedir the snapshot called the     */
/*     bare invalidate -- wrong direction for a CPU-filled JD body.    */
/*  5. COMPLETION (GPU -> CPU): same clean-then-invalidate, run        */
/*     BEFORE the job fence signals (pre-signal helper in              */
/*     IRQ/timedout/recover context) plus a belt-and-braces repeat in  */
/*     free_job after it: no MMIO, no sleeps, no locks. The clean is   */
/*     what makes the following invalidate safe when a CPU write       */
/*     raced the job; the invalidate is what makes GPU-written bytes   */
/*     visible to the next CPU read.                                   */
/*  6. UNMAP / UNBIND: clean, then dma_unmap_page(BIDIRECTIONAL)       */
/*     (which invalidates), so a final CPU write is written back and   */
/*     no stale line outlives the mapping.                             */
/*                                                                     */
/* The GPU PTW tables follow the same discipline for their own writes  */
/* (p7580_sync_pt: sync after every table write).                     */
/*                                                                     */
/* Why not flush_dcache_page(): on arm64 it only clears PG_dcache_clean  */
/* (flush.c: flush_dcache_page is a flag clear for the icache-alias    */
/* case), i.e. a no-op for GPU-written data, and there is no HIGHMEM   */
/* on arm64 to make the old PageHighMem gate meaningful. The correct   */
/* primitive is the DMA sync (equivalently __dma_unmap_area, which is  */
/* exactly what the arm64 sync_single_for_cpu backend calls before the */
/* swiotlb sync: dma-mapping.c __swiotlb_sync_single_for_cpu ->        */
/* __dma_unmap_area(phys_to_virt(dma_to_phys(dev, dma)), size, dir) +  */
/* swiotlb_sync_single_for_cpu).                                       */
/*                                                                     */
/* Lifetime: pages are SHMEM-owned (shmem_read_mapping_page refs are   */
/* the pin; the private filp is never exposed so ftruncate cannot drop */
/* them). A BO additionally holds one bind-time DMA mapping covering   */
/* its pages while GPU-bound (built at bind, torn down at unbind,      */
/* DMA_BIDIRECTIONAL so the same mapping serves job upload and         */
/* writeback; SKIP_CPU_SYNC is never set). sync_for_device(TO_DEVICE)   */
/* = clean runs at SUBMIT (before the job is queued); the              */
/* clean-then-invalidate pair runs BEFORE the fence signals            */
/* (pre-signal helper in IRQ/timedout/recover context, plus a          */
/* belt-and-braces repeat in free_job: no MMIO, no sleeps, no locks -- */
/* same constraints as the old hook). dma_addr per page is             */
/* cached in the BO (identity on this tree is asserted, not assumed:   */
/* a non-identity dma_addr is carried verbatim, so sync still hits the */
/* right bus address; PTEs must come from p7580_bo_dma_addr, never     */
/* from page_to_phys directly).                                        */
/* ------------------------------------------------------------------ */
/* Shared page walk for the per-page DMA sync helpers below.       */
/* Guard: only bound SHMEM BOs have dma_addrs/sync_dev; CMA       */
/* (dma_alloc_attrs coherent) and imported BOs have neither and   */
/* therefore need no CPU-side maintenance.                        */
static int p7580_bo_sync_ready(struct p7580_bo *bo)
{
	return bo->backing == P7580_BO_SHMEM && bo->pages &&
	       bo->sync_dev && bo->dma_addrs;
}

/* One direction over every mapped page. NOTE the directions: they are */
/* NOT cosmetic. DMA_TO_DEVICE = clean (writeback, keeps dirty data),  */
/* DMA_FROM_DEVICE = invalidate (discards lines, refreshes from DRAM). */
static void p7580_bo_sync_pages(struct p7580_bo *bo, int toward_device)
{
	unsigned int i;

	for (i = 0; i < bo->nr_pages; i++) {
		if (!bo->pages[i])
			continue;
		if (toward_device)
			dma_sync_single_for_device(bo->sync_dev,
						   bo->dma_addrs[i], PAGE_SIZE,
						   DMA_TO_DEVICE);
		else
			dma_sync_single_for_cpu(bo->sync_dev,
						bo->dma_addrs[i], PAGE_SIZE,
						DMA_FROM_DEVICE);
	}
}

/* CLEAN (CPU -> device): write back CPU-dirty lines so the GPU reads */
/* the bytes the CPU just wrote. Never discards; safe on a range the  */
/* CPU owns. This is the SUBMIT-side and pre-invalidate op.          */
void p7580_gem_clean_for_device(struct drm_gem_object *obj)
{
	struct p7580_bo *bo = to_p7580_bo(obj);

	if (!obj || !p7580_bo_sync_ready(bo))
		return;
	p7580_bo_sync_pages(bo, 1);
}

/* CLEAN-THEN-INVALIDATE (device -> CPU): the only safe way to make a  */
/* CPU read observe DRAM. The clean must come first: an invalidate    */
/* discards dirty lines, i.e. the CPU's un-written-back bytes. Order  */
/* is asserted by the host model test (gem/cachedir_model.c) and by   */
/* the gpu31-cachedir ordering table in this file's header.           */
void p7580_gem_invalidate_for_cpu(struct drm_gem_object *obj)
{
	struct p7580_bo *bo = to_p7580_bo(obj);

	if (!obj || !p7580_bo_sync_ready(bo))
		return;
	p7580_bo_sync_pages(bo, 1);	/* write back dirty lines first */
	p7580_bo_sync_pages(bo, 0);	/* now drop lines: next read hits DRAM */
}

/* Pre-signal completion invalidate (gpu31-coherency-race): walk the
 * job's owned BO pointers and run p7580_gem_job_done_sync on each
 * (dma_sync_single_for_cpu per bound SHMEM page; CMA/imported and
 * never-bound BOs no-op inside). The caller holds one ref per
 * pointer (SUBMIT transfers the lookup refs onto job->bos), so the
 * objects cannot vanish mid-walk; this helper takes no refs and
 * drops none.
 *
 * Context contract: safe wherever dma_sync_single_for_cpu is safe.
 * That path is cache maintenance plus a cheap swiotlb identity
 * check: on this tree __swiotlb_sync_single_for_cpu is
 * __dma_unmap_area (dcache-line dc ops + dsb, no locks, no MMIO,
 * no sleeps, no allocations) followed by swiotlb_sync_single_for_cpu
 * (direct-DRAM fast path: identity mapping -> dma_mark_clean only;
 * the spinlocked bounce-copy leg runs only for real swiotlb bounce
 * buffers, which streaming dma_map_page never produces here).
 * dma-debug is compiled out on the j7elte defconfig
 * (# CONFIG_DMA_API_DEBUG is not set), so debug_dma_sync_* is a
 * global_disable-gated no-op. Safe under IRQ-off spinlock and inside
 * dma_fence callbacks.
 *
 * Why locked-region / fence-callback safe: the BO list (job->bos,
 * bo_count) is private to the retiring job, the per-BO dma_addrs /
 * sync_dev are stable while GPU-bound (set at bind, cleared only at
 * unbind/free, both ordered after fence retirement), and the walk
 * touches no scheduler/resv/syncobj state. A NULL entry is skipped;
 * NULL job/bos is a no-op. */
void p7580_gem_job_bos_pre_signal_sync(void **bos, unsigned int bo_count)
{
	unsigned int i;

	if (!bos || !bo_count)
		return;
	for (i = 0; i < bo_count; i++) {
		struct drm_gem_object *obj =
			(struct drm_gem_object *)bos[i];

		if (!obj)
			continue;
		p7580_gem_job_done_sync(obj);
	}
}

/* gpu31-perf: runtime gating of the two per-frame cache-maintenance
 * legs. The legacy model syncs every bound SHMEM page on every submit
 * (CPU->GPU clean) and every job completion (GPU->CPU clean+invalidate).
 * That is only needed when a CPU mapping can actually hold cache lines
 * or a WC store buffer may still be draining:
 *   - write leg: any live user VMA (WC writes), a dma-buf vmap, or a
 *     VMA created since the last submit (cpu_dirty, unmapped again);
 *   - read leg: a dma-buf vmap (cached alias) or a user VMA that opted
 *     into P7580_GEM_CACHABLE; a WC user VMA reads DRAM directly.
 * Bound device-only BOs (render targets, scanout) skip both. Debug
 * readers call the invalidate helper directly.
 * mode 3 = keep the legacy submit clean (safest coherence) but gate the
 * completion invalidate like mode 1. This is the proposed production
 * fast mode: mode 1's single wmb() submit barrier was followed by GPU
 * recoveries under the real shell. */
unsigned int p7580_sync_mode;		/* 0 all, 1 gated, 2 off, 3 clean-only */
unsigned long p7580_sync_pages_synced;
unsigned long p7580_sync_pages_skipped;
unsigned long p7580_sync_bo_synced;
unsigned long p7580_sync_bo_skipped;

static int p7580_bo_cpu_wrote(struct p7580_bo *bo)
{
	return bo->vma_refs || bo->vmap_count || bo->cpu_dirty;
}

static int p7580_bo_cpu_reads_cached(struct p7580_bo *bo)
{
	/* Only a cached user mapping needs the completion clean+invalidate.
	 * prime vmap and the default user mmap are WC (no cache lines). */
	return bo->vma_refs && (bo->cache_attr & P7580_GEM_CACHABLE);
}

void p7580_gem_job_done_sync(struct drm_gem_object *obj)
{
	struct p7580_bo *bo;

	if (!obj)
		return;
	bo = to_p7580_bo(obj);
	if (!p7580_bo_sync_ready(bo))
		return;		/* CMA/imported/never-bound: no maintenance */
	if (p7580_sync_mode == 2 ||
	    ((p7580_sync_mode == 1 || p7580_sync_mode == 3) &&
	     !p7580_bo_cpu_reads_cached(bo))) {
		p7580_sync_pages_skipped += bo->nr_pages;
		p7580_sync_bo_skipped++;
		return;
	}
	/* gpu31-cachedir: completion = clean-then-invalidate. The old
	 * bare dma_sync_single_for_cpu(BIDIRECTIONAL) invalidated
	 * without writing back CPU-dirty lines first; anything the CPU
	 * filled after the last submit clean was silently discarded
	 * here. The clean is a no-op when no line is dirty. */
	p7580_gem_invalidate_for_cpu(obj);
	p7580_sync_pages_synced += bo->nr_pages;
	p7580_sync_bo_synced++;
}
/* DEBUG-ONLY (gpu31-gpuwrite, strip before cutover): kernel-side word
 * readback. Guardrail: this kernel-side reader uses the cached linear
 * alias, so call p7580_gem_invalidate_for_cpu() unconditionally
 * (clean-then-invalidate per bound SHMEM page, gpu31-cachedir) instead
 * of the gated completion leg; then read one u32 via kmap_atomic
 * (single-arg on this !HIGHMEM arm64 tree). Without the invalidate the
 * cached alias could serve stale lines; without the clean a dirty CPU
 * line would be dropped. Never-bound CMA/imported no-op; unmapped pages
 * fail ENOENT. No MMIO, no sleeps, no locks. */
int p7580_gem_debug_read_word(struct drm_gem_object *obj, uint32_t offset,
			      uint32_t *out)
{
	struct p7580_bo *bo = to_p7580_bo(obj);
	unsigned int idx;
	struct page *pg;
	void *kv;
	uint32_t w;

	if (!obj || !out)
		return -EINVAL;
	if (offset + sizeof(w) > obj->size)
		return -EINVAL;
	p7580_gem_invalidate_for_cpu(obj);
	idx = offset >> PAGE_SHIFT;
	if (idx >= bo->nr_pages || !bo->pages || !bo->pages[idx])
		return -ENOENT;
	pg = bo->pages[idx];
	p7580_gem_debug_page_ledger(obj, "0xcf", idx);
	kv = kmap_atomic(pg);
	w = *(uint32_t *)((char *)kv + (offset & (PAGE_SIZE - 1)));
	kunmap_atomic(kv);
	*out = w;
	return 0;
}

/* DEBUG-ONLY (gpu31-mmaprefs closure probe, strip before cutover): the
 * page ledger the gpu31-shaderbo report §5.1 specifies. One line per
 * BO page: page_count (all references: page cache + BO + mapping pin +
 * PTE), page_mapcount (rmap entries = mapped PTEs), the mapping pin
 * state (vma_refs/map_pinned), the flags that identify WHO owns the
 * page (uptodate/lru/swapbacked/dirty), the page-cache identity
 * (page_mapping() + page_index(), so a page that was removed from its
 * inode and re-added -- or a different page entirely -- is visible by
 * comparing lines), and the first four words so the ISA content is
 * visible at the same instant.
 *
 * Called from the 0xCF read path (after the completion
 * clean-then-invalidate, so the words are DRAM truth) and from SUBMIT
 * per BO after p7580_gem_submit_sync, budgeted by the caller. No MMIO,
 * no sleeps: kmap_atomic only. How to read the decision fields:
 *   count == 1                only the page cache holds it (BO ref lost)
 *   count >= 3, up/lru         both mapping owners intact
 *   !up / !lru / swapb        page left the page cache (shmem removal)
 *   mapping=/pgidx= changed   the page was replaced and re-referenced
 *                             (same index, different inode -> the
 *                             allocator reused the struct page)
 *   words gone, same identity content overwritten in place. */
void p7580_gem_debug_page_ledger(struct drm_gem_object *obj, const char *tag,
				 unsigned int idx)
{
	struct p7580_bo *bo;
	struct page *pg;
	uint32_t w[4] = { 0, 0, 0, 0 };
	void *kv;
	unsigned int j;

	if (!obj || !tag)
		return;
	bo = to_p7580_bo(obj);
	if (!bo->pages || idx >= bo->nr_pages || !bo->pages[idx])
		return;
	/* gpu31-perf: this reader uses the cached linear alias, and the
	 * completion leg may be gated off; make its view DRAM truth. */
	p7580_gem_invalidate_for_cpu(obj);
	pg = bo->pages[idx];
	kv = kmap_atomic(pg);
	for (j = 0; j < 4; j++)
		w[j] = ((uint32_t *)kv)[j];
	kunmap_atomic(kv);
	pr_info("p7580_pin: %s obj=%lu iova=0x%llx idx=%u count=%d mapcount=%d vma=%u pin=%u %s%s%s%s mapping=%p pgidx=%lu w=%08x %08x %08x %08x\n",
		tag, (unsigned long)obj, (unsigned long long)bo->iova, idx,
		page_count(pg), page_mapcount(pg),
		bo->vma_refs, bo->map_pinned,
		PageUptodate(pg) ? "up " : "!up ",
		PageLRU(pg) ? "lru " : "!lru ",
		PageSwapBacked(pg) ? "swapb " : "",
		PageDirty(pg) ? "dirty" : "clean",
		page_mapping(pg), (unsigned long)page_index(pg),
		w[0], w[1], w[2], w[3]);
}

/* Bind: dma_map the SHMEM pages for GPU access (before the AS0        */
/* page-table walk). Idempotent: already-bound BOs return 0 without    */
/* remapping. On non-identity trees the returned dma_addr is the bus   */
/* address the GPU must use; callers MUST program PTEs from            */
/* p7580_bo_dma_addr, never from page_to_phys. Maps                   */
/* DMA_BIDIRECTIONAL (single mapping covers both directions; never     */
/* SKIP_CPU_SYNC). Partial-failure unwind unmaps what was mapped. */
int p7580_gem_dma_bind(struct drm_gem_object *obj, struct device *dev)
{
	struct p7580_bo *bo = to_p7580_bo(obj);
	unsigned int i;

	if (!dev || bo->backing != P7580_BO_SHMEM || !bo->pages)
		return 0;
	if (bo->dma_addrs)
		return 0;
	bo->dma_addrs = kcalloc(bo->nr_pages, sizeof(*bo->dma_addrs),
				GFP_KERNEL);
	if (!bo->dma_addrs)
		return -ENOMEM;
	for (i = 0; i < bo->nr_pages; i++) {
		dma_addr_t d = dma_map_page(dev, bo->pages[i], 0, PAGE_SIZE,
					    DMA_BIDIRECTIONAL);

		if (dma_mapping_error(dev, d)) {
			while (i--)
				dma_unmap_page(dev, bo->dma_addrs[i],
					       PAGE_SIZE, DMA_BIDIRECTIONAL);
			kfree(bo->dma_addrs);
			bo->dma_addrs = NULL;
			return -ENOMEM;
		}
		bo->dma_addrs[i] = d;
	}
	bo->sync_dev = dev;
	return 0;
}

/* SUBMIT-side drain (CPU -> GPU): CLEAN ONLY. Runs after the CPU    */
/* fills descriptors/payloads and before the job is queued (fence    */
/* not yet armed). Clean, never invalidate: the BO body is the CPU's */
/* output at this point, so discarding lines would hand the GPU the  */
/* previous contents. The trailing dsb of __dma_clean_range also     */
/* drains the submitting thread's WC store buffer (userspace writes  */
/* go through the MT_NORMAL_NC mmap), so DRAM holds the bytes before */
/* the doorbell rings. Unbound BOs are a no-op.                      */
void p7580_gem_submit_sync(struct drm_gem_object *obj)
{
	struct p7580_bo *bo;

	if (!obj)
		return;
	bo = to_p7580_bo(obj);
	if (!p7580_bo_sync_ready(bo))
		return;		/* CMA/imported/never-bound: no maintenance */
	if (p7580_sync_mode == 2) {
		p7580_sync_pages_skipped += bo->nr_pages;
		p7580_sync_bo_skipped++;
		return;
	}
	if (p7580_sync_mode == 1) {
		if (bo->cached_dirty) {
			/* Kernel wrote through the cached kmap alias
			 * (chain shadow): real clean required. */
			p7580_gem_clean_for_device(obj);
			bo->cached_dirty = 0;
			bo->cpu_dirty = 0;
			p7580_sync_pages_synced += bo->nr_pages;
			p7580_sync_bo_synced++;
			return;
		}
		if (p7580_bo_cpu_wrote(bo)) {
			/* WC user/vmap writes: no cache lines to clean,
			 * but order the posted writes before the doorbell. */
			wmb();
			bo->cpu_dirty = 0;
			p7580_sync_bo_synced++;
			return;
		}
		p7580_sync_pages_skipped += bo->nr_pages;
		p7580_sync_bo_skipped++;
		return;
	}
	p7580_gem_clean_for_device(obj);
	bo->cached_dirty = 0;
	bo->cpu_dirty = 0;
	p7580_sync_pages_synced += bo->nr_pages;
	p7580_sync_bo_synced++;
}

/* gpu31-iova (stale-TLB lifetime fix): free-time GPU unmap.
 * p7580_gem_free_object calls p7580_gem_gpu_unmap (driver snapshot,
 * submit.c: PM-held TLB invalidate + bo_list unlink) BEFORE iova_free
 * returns the range and before pages are released. The unlink drops no
 * reference: the entry is weak (gpu31-boleak).
 * p7580_gem_mmu_register_notify is a link-compat no-op (an earlier
 * draft registered a callback; the landed design links directly so
 * GEM never dereferences driver state). */
void p7580_gem_mmu_register_notify(void (*fn)(void *, struct drm_gem_object *,
					      unsigned long, unsigned int),
				   void *priv)
{
	(void)fn;
	(void)priv;
}

/* Unbind: tear down the bind-time DMA mapping (MMU-unmap/teardown     */
/* path, file-close, free). Safe on unbound BOs. gpu31-cachedir: clean */
/* first -- dma_unmap_page(DMA_BIDIRECTIONAL) invalidates (cache.S      */
/* __dma_unmap_area: dir != TO_DEVICE -> __dma_inv_range), which would   */
/* discard a final CPU write that never went through a submit clean.    */
/* Order: clean (writeback) -> unmap+invalidate (no stale line left).   */
void p7580_gem_dma_unbind(struct drm_gem_object *obj)
{
	struct p7580_bo *bo = to_p7580_bo(obj);
	unsigned int i;

	if (!bo->dma_addrs || !bo->sync_dev)
		return;
	p7580_gem_clean_for_device(obj);
	for (i = 0; i < bo->nr_pages; i++)
		dma_unmap_page(bo->sync_dev, bo->dma_addrs[i], PAGE_SIZE,
			       DMA_BIDIRECTIONAL);
	kfree(bo->dma_addrs);
	bo->dma_addrs = NULL;
	bo->sync_dev = NULL;
}

/* DMA address for one BO page (bind-time mapping when present,        */
/* page_to_phys fallback for the never-bound path). Callers program    */
/* GPU PTEs from this, never from page_to_phys directly. */
phys_addr_t p7580_bo_dma_addr(struct drm_gem_object *obj, unsigned int idx)
{
	struct p7580_bo *bo = to_p7580_bo(obj);

	if (idx >= bo->nr_pages)
		return 0;
	if (bo->dma_addrs && bo->sync_dev)
		return (phys_addr_t)bo->dma_addrs[idx];
	if (bo->pages && bo->pages[idx])
		return (phys_addr_t)page_to_phys(bo->pages[idx]);
	return 0;
}


/* Per-device IOVA allocator (struct p7580_dev, header). Units: the
 * drm_mm window is addressed in PAGES (init with the byte window
 * shifted by PAGE_SHIFT; node .start is therefore a PFN and the byte
 * GPU address is node.start << PAGE_SHIFT). Raw byte init would place
 * every BO near 0x2000000000, past the 4 GiB window -- MMAP_BO via
 * the GEM offset manager kept working, so open/CREATE/GET_BO all
 * passed while only the GPU alias was wrong (gpu31-mmap.md).
 * ------------------------------------------------------------------ */

/* Fake-mmap-offset window, in PAGE INDICES: the same 64-bit layout
 * drm_gem.c uses for its private DRM_FILE_PAGE_OFFSET_* (they are
 * defined inside drm_gem.c, not in a header, on 3.10). Page units
 * because drm_mm addresses the window in pages; the byte offset handed
 * to userspace is node.start << PAGE_SHIFT, exactly as before. */
#define P7580_OFFSET_START	((0xFFFFFFFUL >> PAGE_SHIFT) + 1)
#define P7580_OFFSET_SIZE	((0xFFFFFFFUL >> PAGE_SHIFT) * 16)

int p7580_dev_init(struct p7580_dev *gd, struct device *dev)
{
	int ret;

	if (!gd || !dev)
		return -EINVAL;
	gd->dev = dev;
	mutex_init(&gd->iova_lock);
	mutex_init(&gd->mmap_offset_lock);
	ret = drm_mm_init(&gd->iova_mm, P7580_IOVA_START >> PAGE_SHIFT,
			  P7580_IOVA_SIZE >> PAGE_SHIFT);
	if (ret) {
		gd->dev = NULL;
		return ret;
	}
	/* gpu31-mmlock: fake-mmap-offset window, same page-index range the
	 * core's drm_gem_init() would have used (so MMAP_BO keeps handing
	 * out the same kind of offset: page start << PAGE_SHIFT). */
	if (drm_ht_create(&gd->offset_hash, 12)) {
		drm_mm_takedown(&gd->iova_mm);
		gd->dev = NULL;
		return -ENOMEM;
	}
	ret = drm_mm_init(&gd->offset_mm, P7580_OFFSET_START,
			  P7580_OFFSET_SIZE);
	if (ret) {
		drm_ht_remove(&gd->offset_hash);
		drm_mm_takedown(&gd->iova_mm);
		gd->dev = NULL;
		return ret;
	}
	return 0;
}

void p7580_dev_fini(struct p7580_dev *gd)
{
	if (!gd)
		return;
	drm_mm_takedown(&gd->offset_mm);
	drm_ht_remove(&gd->offset_hash);
	drm_mm_takedown(&gd->iova_mm);
	gd->dev = NULL;
}

static int p7580_iova_alloc(struct p7580_dev *gd, struct p7580_bo *bo)
{
	unsigned long npages = bo->base.size >> PAGE_SHIFT;
	struct drm_mm_node *hole;

	mutex_lock(&gd->iova_lock);
	hole = drm_mm_search_free(&gd->iova_mm, npages, 0, false);
	if (!hole) {
		mutex_unlock(&gd->iova_lock);
		return -ENOSPC;
	}
	/* Canonical 3.10 insert: the node is preallocated in the BO
	 * (F-GEM2); drm_mm_insert_node links it and consumes the hole.
	 * Mirrors drm_gem_create_mmap_offset's search/insert pair. */
	memset(&bo->iova_node, 0, sizeof(bo->iova_node));
	if (drm_mm_insert_node(&gd->iova_mm, &bo->iova_node, npages, 0)) {
		mutex_unlock(&gd->iova_lock);
		return -ENOSPC;
	}
	bo->iova = bo->iova_node.start << PAGE_SHIFT;
	bo->iova_valid = 1;
	mutex_unlock(&gd->iova_lock);
	return 0;
}

static void p7580_iova_free(struct p7580_dev *gd, struct p7580_bo *bo)
{
	if (!bo->iova_valid)
		return;
	/* F-GEM2: remove the node so the range is really returned
	 * (drm_mm_remove_node re-links the hole; plain remove is the
	 * non-sleeping path, correct under the free hook's lock). */
	mutex_lock(&gd->iova_lock);
	drm_mm_remove_node(&bo->iova_node);
	mutex_unlock(&gd->iova_lock);
	bo->iova_valid = 0;
}

/* ------------------------------------------------------------------ */
/* Driver-owned fake-mmap-offset manager (gpu31-mmlock)               */
/*                                                                    */
/* The 3.10 core manager behind drm_gem_create_mmap_offset() /        */
/* drm_gem_free_mmap_offset() is a bare drm_mm plus a bare drm_ht:    */
/* neither has locking, and the create sequence is search_free()      */
/* followed by get_block(), so two concurrent creators can both take  */
/* the same hole and the second insert walks the first node's           */
/* LIST_POISON next pointer (the observed oops:                   */
/* drm_mm_insert_helper <- drm_gem_create_mmap_offset <- CREATE_BO).  */
/* Free runs from the sched free_job workqueue, i.e. genuinely        */
/* concurrent with CREATE_BO and with .mmap's lookup. Our own         */
/* manager gives every one of those operations one mutex:             */
/*   - search + insert is atomic (no other creator can take the hole);*/
/*   - the hash insert is atomic with the drm_mm insert, so a lookup   */
/*     can never find a half-built entry;                             */
/*   - free removes the hash entry and the node under the same lock;  */
/*   - .mmap looks the object up under the same lock and takes it with */
/*     kref_get_unless_zero, so a dying object (refcount already 0,   */
/*     free_object not yet done removing the offset) is never          */
/*     resurrected -- core drm_gem_mmap() used a plain reference and   */
/*     could hand back an object already being torn down.             */
/* ------------------------------------------------------------------ */
static int p7580_offset_alloc(struct p7580_dev *gd, struct p7580_bo *bo)
{
	unsigned long npages = bo->base.size >> PAGE_SHIFT;
	struct drm_mm_node *hole;
	int ret = 0;

	mutex_lock(&gd->mmap_offset_lock);
	hole = drm_mm_search_free(&gd->offset_mm, npages, 0, false);
	if (!hole) {
		ret = -ENOSPC;
		pr_info("p7580_offset_alloc: no hole npages=%lu rc=%d\n",
			npages, ret);
		goto out;
	}
	memset(&bo->offset_node, 0, sizeof(bo->offset_node));
	if (drm_mm_insert_node(&gd->offset_mm, &bo->offset_node, npages, 0)) {
		ret = -ENOMEM;
		pr_info("p7580_offset_alloc: insert failed npages=%lu rc=%d\n",
			npages, ret);
		goto out;
	}
	memset(&bo->offset_hash, 0, sizeof(bo->offset_hash));
	bo->offset_hash.key = bo->offset_node.start;
	if (drm_ht_insert_item(&gd->offset_hash, &bo->offset_hash)) {
		drm_mm_remove_node(&bo->offset_node);
		ret = -ENOMEM;
		pr_info("p7580_offset_alloc: hash insert failed npages=%lu rc=%d\n",
			npages, ret);
		goto out;
	}
	bo->offset_valid = 1;
	pr_info("p7580_offset_alloc: npages=%lu start=0x%lx rc=0\n",
		npages, bo->offset_node.start);
out:
	mutex_unlock(&gd->mmap_offset_lock);
	return ret;
}

static void p7580_offset_free(struct p7580_dev *gd, struct p7580_bo *bo)
{
	if (!gd || !bo->offset_valid)
		return;
	mutex_lock(&gd->mmap_offset_lock);
	drm_ht_remove_item(&gd->offset_hash, &bo->offset_hash);
	drm_mm_remove_node(&bo->offset_node);
	bo->offset_valid = 0;
	mutex_unlock(&gd->mmap_offset_lock);
}

/* Resolve a fake offset to a referenced object, or NULL. Callers hold
 * the returned reference until drm_gem_vm_close()/unreference. */
static struct drm_gem_object *p7580_offset_lookup(struct p7580_dev *gd,
						  unsigned long pgoff)
{
	struct drm_hash_item *item;
	struct p7580_bo *bo;
	struct drm_gem_object *obj = NULL;

	mutex_lock(&gd->mmap_offset_lock);
	if (!drm_ht_find_item(&gd->offset_hash, pgoff, &item)) {
		bo = drm_hash_entry(item, struct p7580_bo, offset_hash);
		/* kref_get_unless_zero, not drm_gem_object_reference():
		 * a zero refcount means free_object is already running
		 * (the hash entry is removed before the BO is freed, and
		 * both under this lock), so resurrecting it is illegal.
		 * The object memory is still valid here: free_object only
		 * kfree()s after p7580_offset_free() returned. */
		if (kref_get_unless_zero(&bo->base.refcount))
			obj = &bo->base;
	}
	mutex_unlock(&gd->mmap_offset_lock);
	return obj;
}

/* ------------------------------------------------------------------ */
/* CMA backing                                                        */
/* ------------------------------------------------------------------ */

static int p7580_cma_alloc(struct drm_device *dev, struct p7580_bo *bo,
			   size_t size)
{
	DEFINE_DMA_ATTRS(attrs);
	void *vaddr;
	dma_addr_t paddr;

	size = round_up(size, PAGE_SIZE);
	/* WRITE_COMBINE is the only attr the arm64 backend honours
	 * (arch/arm64/mm/dma-mapping.c -> MT_NORMAL_NC). NO_KERNEL_MAPPING
	 * would be silently ignored; FORCE_CONTIGUOUS belongs to a later
	 * DMA API. Plain WC matches the display CMA delta (0001). */
	dma_set_attr(DMA_ATTR_WRITE_COMBINE, &attrs);
	vaddr = dma_alloc_attrs(dev->dev, size, &paddr, GFP_KERNEL, &attrs);
	if (!vaddr)
		return -ENOMEM;
	bo->cma_vaddr = vaddr;
	bo->cma_paddr = paddr;
	return 0;
}

static void p7580_cma_free(struct drm_device *dev, struct p7580_bo *bo)
{
	DEFINE_DMA_ATTRS(attrs);

	if (!bo->cma_vaddr)
		return;
	dma_set_attr(DMA_ATTR_WRITE_COMBINE, &attrs);
	dma_free_attrs(dev->dev, bo->base.size, bo->cma_vaddr,
		       bo->cma_paddr, &attrs);
	bo->cma_vaddr = NULL;
}

/* ------------------------------------------------------------------ */
/* SHMEM backing (private page array, no shmem helper in 3.10)        */
/*                                                                     */
/* Pages come from shmem_read_mapping_page: each returned page holds   */
/* exactly one reference, and that reference IS the pin -- the free   */
/* hook drops it with one put_page per page, and the private filp is  */
/* never exposed to userspace so ftruncate cannot drop pages under    */
/* us. No get_page, no sg, no dma_map lives in this file: GPU mapping */
/* (phys -> IOVA) is the owning driver's map_bo step (p7580_drv_map_bo in */
/* the driver snapshot; contract in the create comment below), which reads */
/* p7580_bo_page_phys and programs the Mali LPAE tables, with dma_sync */
/* maintenance for COHERENCY_NONE. */
/* ------------------------------------------------------------------ */

static int p7580_shmem_alloc(struct drm_device *dev, struct p7580_bo *bo,
			     size_t size)
{
	unsigned int nr = size >> PAGE_SHIFT;
	struct file *filp;
	struct page **pages;
	unsigned int i;

	(void)dev;
	filp = shmem_file_setup("drm mm object", size, VM_NORESERVE);
	if (IS_ERR(filp))
		return PTR_ERR(filp);

	pages = kcalloc(nr, sizeof(*pages), GFP_KERNEL);
	if (!pages) {
		fput(filp);
		return -ENOMEM;
	}

	for (i = 0; i < nr; i++) {
		struct page *page = shmem_read_mapping_page(
				filp->f_mapping, i);
		if (IS_ERR(page)) {
			int err = PTR_ERR(page);
			while (i--)
				put_page(pages[i]);
			kfree(pages);
			fput(filp);
			return err;
		}
		/* gpu31-defectb: flush_dcache_page() is NOT a flush on this
		 * arm64 tree (arch/arm64/mm/flush.c only clears
		 * PG_dcache_clean), so the zeroes shmem_getpage_gfp() wrote
		 * with clear_highpage() (clear_page -> dc zva) are still DIRTY
		 * lines in the kernel's cached linear alias when userspace gets
		 * the page through the WC (MT_NORMAL_NC) VMA. The CPU's NC
		 * stores go straight to DRAM while that stale dirty zero line
		 * stays in the cache; when it is evicted it overwrites the
		 * NC-written data with zeros -- a whole-page, asynchronously
		 * timed loss (gpu31-defectb: the Ferrofluid ISA BO reading
		 * zero at submit with every reference and flag intact).
		 * Cleaning+invalidating the linear alias here writes the
		 * allocation zeroes to DRAM and drops the line, so from this
		 * point the page has a single coherent copy: the userspace
		 * mapping. Do it before the page can leave this function.
		 * (A cached CPU mapping would avoid the mixed-attribute
		 * hazard altogether; the WC attribute is kept because the
		 * driver's submit/completion clean-then-invalidate discipline
		 * is built around it.) */
		__flush_dcache_area(page_address(page), PAGE_SIZE);
		pages[i] = page;
	}

	bo->shmem_filp = filp;
	bo->pages = pages;
	bo->nr_pages = nr;
	return 0;
}

static void p7580_shmem_free(struct p7580_bo *bo)
{
	unsigned int i;

	if (!bo->pages && !bo->shmem_filp)
		return;
	/* NOTE: sgt/import teardown is NOT here: imported BOs store the
	 * live exporter mapping in bo->sgt and free handles it via
	 * drm_prime_gem_destroy. Local SHMEM BOs never set bo->sgt. */
	if (bo->pages) {
		for (i = 0; i < bo->nr_pages; i++)
			if (bo->pages[i])
				put_page(bo->pages[i]);
		kfree(bo->pages);
		bo->pages = NULL;
		bo->nr_pages = 0;
	}
	if (bo->shmem_filp) {
		fput(bo->shmem_filp);
		bo->shmem_filp = NULL;
	}
}

/* ------------------------------------------------------------------ */
/* Create / free                                                      */
/* ------------------------------------------------------------------ */

int p7580_gem_create(struct p7580_dev *gd, struct drm_device *dev,
		     size_t size, unsigned int backing,
		     unsigned int cache_attr, struct drm_gem_object **out)
{
	struct p7580_bo *bo;
	int ret;

	if (!gd || !dev || !size || !out)
		return -EINVAL;
	size = round_up(size, PAGE_SIZE);
	/* No driver-side size cap: SHMEM pages come from the page cache,
	 * so a 16 MiB tiler heap is 4096 ordinary pages, not one 16 MiB
	 * dma_alloc_attrs call (which fails ENOMEM on this board: the
	 * shipping defconfig reserves no CMA area, and 8+ MiB coherent
	 * allocations fall through to swiotlb). Only the IOVA window
	 * bounds the BO (P7580_IOVA_SIZE, ~4 GiB minus 32 MiB). CMA is
	 * kept only for explicit WC scanout (create_with_handle);
	 * CREATE_BO never selects it. */
	if (backing != P7580_BO_CMA && backing != P7580_BO_SHMEM)
		return -EINVAL;
	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return -ENOMEM;

	bo->backing = backing;
	bo->cache_attr = cache_attr;

	if (backing == P7580_BO_CMA) {
		ret = drm_gem_object_init(dev, &bo->base, size);
		if (ret)
			goto err_bo;
		ret = p7580_cma_alloc(dev, bo, size);
		if (ret)
			goto err_obj;
	} else {
		ret = drm_gem_private_object_init(dev, &bo->base, size);
		if (ret)
			goto err_bo;
		ret = p7580_shmem_alloc(dev, bo, size);
		if (ret)
			goto err_obj;
		/* F-GEM4: no extra get_page() here. shmem_read_mapping_page
		 * already returns each page with a reference held; that ref
		 * IS the lifetime pin (paired with the single put_page()
		 * per page in p7580_shmem_free). The private filp is never
		 * exposed to userspace so ftruncate cannot drop pages
		 * under us, and i915 (i915_gem.c:4322/4383) relies on the
		 * same single-ref ownership. The old second pin leaked one
		 * page per SHMEM page per BO after fput. */
	}
	dma_resv_init(&bo->resv);			/* 0002 */

	ret = p7580_offset_alloc(gd, bo);
	if (ret)
		goto err_resv;

	ret = p7580_iova_alloc(gd, bo);
	if (ret)
		goto err_offset;

	*out = &bo->base;
	return 0;

err_offset:
	p7580_offset_free(gd, bo);
err_resv:
	dma_resv_fini(&bo->resv);			/* 0002 */
err_obj:
	drm_gem_object_release(&bo->base);
	if (backing == P7580_BO_CMA)
		p7580_cma_free(dev, bo);
	else
		p7580_shmem_free(bo);
err_bo:
	kfree(bo);
	return ret;
}

/* ------------------------------------------------------------------ */
/* GPU page-table mapping hook (for DriverAssemble / jobs SUBMIT).    */
/*                                                                    */
/* GEM allocates an IOVA per BO at create/import but never programs   */
/* the Mali page tables itself. The owning driver maps BOs into the   */
/* per-context tables with this hook, then lets jobs SUBMIT pin each  */
/* referenced BO (dma_resv lock discipline per the 0002 plain-mutex)  */
/* before p7580_job_hw_submit reads the job descriptor. Unmap runs    */
/* before free; the context teardown walker is p7580_mmu_teardown()   */
/* (iommu/panfrost7580_mmu.h, F-MMU5), wired to file-close/remove.     */
/*                                                                    */
/* Contract (mirrors the review's `driver/` landing checklist;            */
/* gpu31-coherency adds bind/submit-sync/completion-sync):                */
/*  - bind: p7580_gem_dma_bind(obj, dev->dev) once before the first     */
/*    map (dma_map_page per page, BIDIRECTIONAL, never SKIP_CPU_SYNC).  */
/*  - map: for each page index 0..npages-1, p7580_mmu_map(mmu,          */
/*    bo->iova + idx*PAGE_SIZE, p7580_bo_dma_addr(obj, idx),            */
/*    P7580_PROT_RD|WR, memattr), where the addr is the bind-time bus   */
/*    address (cma_paddr + idx*PAGE_SIZE for CMA; the sg walk for        */
/*    imported; the dma_addrs cache — never page_to_phys — for SHMEM);  */
/*    then p7580_mmu_invalidate(regs, as_nr, iova>>12, npages, sync=0)  */
/*    (FLUSH_PT via the fixed F-MMU1 LOCK-region encoding) and          */
/*    p7580_mmu_program_as(regs, as_nr, pgd_dma, memattr_lo/hi)         */
/*    once per context (code/gpu31/iommu/panfrost7580_mmu.h, pf7580     */
/*    lock/encode helpers in code/gpu31/mmu/pf7580_as.h).               */
/*  - submit: p7580_gem_submit_sync(obj) per BO after the CPU fills     */
/*    descriptors/payloads, before queueing.                            */
/*  - completion: p7580_gem_job_bos_pre_signal_sync(bos, n) in the IRQ  */
/*    handler before dma_fence_signal (and on the timedout/recover      */
/*    paths before their signals), then p7580_gem_job_done_sync(obj)    */
/*    per BO in free_job as the belt-and-braces ref-drop leg.          */
/*  - unmap: p7580_mmu_unmap(mmu, bo->iova + idx*PAGE_SIZE) per page,   */
/*    then invalidate the same range; p7580_gem_dma_unbind(obj); the    */
/*    caller frees child tables with p7580_mmu_free_table after the    */
/*    parent entry is cleared.                                          */
/*  - locking: resv lock (0002) around pin/map, MMU-HW lock around    */
/*    program/invalidate (pf7580_as_* takes it), reset_lock ordering  */
/*    per job.c:28-34. Fault recovery signals done_fence (F-JOB4).    */
/* Caller-visible helpers:                                            */

/* Mapping-hook bodies: declared in the header, defined here (see the
 * header contract for the DriverAssemble map/unmap sequence). */
unsigned int p7580_bo_npages(struct drm_gem_object *obj)
{
	return to_p7580_bo(obj)->base.size >> PAGE_SHIFT;
}

phys_addr_t p7580_bo_page_phys(struct drm_gem_object *obj,
			       unsigned int idx, int *ok);

int p7580_gem_create_with_handle(struct p7580_dev *gd,
				 struct drm_file *file_priv,
				 struct drm_device *dev, size_t size,
				 unsigned int backing,
				 unsigned int cache_attr,
				 uint32_t *handle)
{
	struct drm_gem_object *obj;
	int ret;

	ret = p7580_gem_create(gd, dev, size, backing, cache_attr, &obj);
	if (ret)
		return ret;

	ret = drm_gem_handle_create(file_priv, obj, handle);
	if (ret) {
		drm_gem_object_unreference_unlocked(obj);
		return ret;
	}

	/* Handle holds the reference now. */
	drm_gem_object_unreference_unlocked(obj);
	return 0;
}

/*
 * Dumb buffers.
 *
 * Mesa's kms_swrast (and modetest, and any non-GL client) allocates its
 * scanout resources with CREATE_DUMB/MAP_DUMB on the DRM node it was handed.
 * KWin renders through /dev/dri/renderD128 (this driver), so without these
 * two hooks the software-rendering path fails at "Failed to create scanout
 * resource".  The storage is the same SHMEM BO every other allocation uses.
 */
int p7580_dumb_create(struct drm_file *file_priv, struct drm_device *dev,
		      struct drm_mode_create_dumb *args)
{
	struct p7580_dev *gd = dev->dev_private;
	u32 cpp, pitch;
	size_t size;
	int ret;

	if (!gd || !args->width || !args->height || !args->bpp)
		return -EINVAL;
	cpp = DIV_ROUND_UP(args->bpp, 8);
	if (args->width > (u32)(UINT_MAX / cpp))
		return -EINVAL;
	pitch = ALIGN(args->width * cpp, 64);
	if (args->height > (u32)(UINT_MAX / pitch))
		return -EINVAL;
	size = (size_t)pitch * args->height;

	args->pitch = pitch;
	args->size = size;
	ret = p7580_gem_create_with_handle(gd, file_priv, dev, size,
					   P7580_BO_SHMEM, P7580_GEM_WC,
					   &args->handle);
	pr_info("p7580_dumb_create: %ux%u bpp=%u pitch=%u size=%zu handle=%u rc=%d\n",
		args->width, args->height, args->bpp, pitch, size,
		args->handle, ret);
	return ret;
}

int p7580_dumb_map_offset(struct drm_file *file_priv, struct drm_device *dev,
			  uint32_t handle, uint64_t *offset)
{
	struct p7580_dev *gd = dev->dev_private;
	struct drm_gem_object *obj;
	struct p7580_bo *bo;
	int ret = 0;

	if (!gd)
		return -ENODEV;
	obj = drm_gem_object_lookup(dev, file_priv, handle);
	if (!obj)
		return -ENOENT;
	bo = to_p7580_bo(obj);
	if (!bo->offset_valid)
		ret = p7580_offset_alloc(gd, bo);
	if (!ret)
		*offset = (uint64_t)bo->offset_node.start << PAGE_SHIFT;
	drm_gem_object_unreference_unlocked(obj);
	return ret;
}

/* Forward: frees one live BO's GPU mapping before its IOVA is
 * recycled (p7580_gem_free_object below). Defined in the driver
 * snapshot (submit.c, PM-held TLB invalidate + bo_list unlink); the
 * linker resolves it inside panfrost7580. Keeps this TU decoupled
 * from drv/mmu structs (same opaque-void discipline as the
 * pre-signal-sync helper above). */
void p7580_gem_gpu_unmap(struct drm_gem_object *obj);
/* ------------------------------------------------------------------ */
/* gpu31-mmaprefs: mapping-owned page references                      */
/*                                                                     */
/* Two independent references keep a mapped page alive, and they must  */
/* not be confused:                                                    */
/*                                                                     */
/*  (a) PTE reference -- vm_insert_page() (insert_page in mm/memory.c) */
/*      get_page()s the page and page_add_file_rmap()s it;            */
/*      zap_pte_range() page_remove_rmap()s and put_page()s it when    */
/*      the PTE disappears. Owned and released by the mm: never touch  */
/*      it from here.                                                  */
/*  (b) mapping reference -- one get_page() per BO page for as long as */
/*      any VMA maps the BO, put_page()d when the last VMA closes      */
/*      (p7580_gem_map_pin/unpin below). It covers the pages no fault  */
/*      has reached yet and survives any single dropped BO reference.  */
/*                                                                     */
/* The BO's own reference (p7580_shmem_alloc's shmem_read_mapping_page)*/
/* is untouched by either.                                             */
/*                                                                     */
/* Counting: vma_refs is incremented once per VMA that will be closed  */
/* once -- the mmap handler (success path) and vm_ops->open (split/    */
/* mremap copies, __split_vma/copy_vma both call ->open) -- and        */
/* decremented by our vm_ops->close. drm_gem_vm_open/close use the     */
/* same take/close symmetry for the GEM reference, so the count        */
/* reaches zero exactly when the last VMA goes away. Both fields are   */
/* serialised by dev->struct_mutex (every DRM VMA hook takes it) and   */
/* the pin loops run inside that critical section, so a 0->1 take and  */
/* a 1->0 put can never interleave.                                    */
/* ------------------------------------------------------------------ */

/* Local SHMEM BOs only: the pages are ours (p7580_shmem_alloc). CMA
 * memory is dma_alloc_attrs-owned (never recycled while allocated) and
 * imported BOs are the exporter's pages (bo->sgt), so neither needs --
 * or may take -- a mapping pin here. */
static int p7580_bo_cpu_mapped(struct p7580_bo *bo)
{
	return bo->backing == P7580_BO_SHMEM && bo->pages && !bo->sgt;
}

static void p7580_gem_map_pin(struct p7580_bo *bo)
{
	unsigned int i;

	for (i = 0; i < bo->nr_pages; i++)
		if (bo->pages[i])
			get_page(bo->pages[i]);
	bo->map_pinned = 1;
}

static void p7580_gem_map_unpin(struct p7580_bo *bo)
{
	unsigned int i;

	if (!bo->map_pinned)
		return;
	bo->map_pinned = 0;
	for (i = 0; i < bo->nr_pages; i++)
		if (bo->pages[i])
			put_page(bo->pages[i]);
}

/* Called with dev->struct_mutex held. */
static void p7580_gem_vm_get(struct p7580_bo *bo)
{
	if (bo->vma_refs++ == 0)
		p7580_gem_map_pin(bo);
	/* gpu31-perf: the CPU may write through this WC VMA and unmap
	 * before the next SUBMIT; keep the submit clean until one runs. */
	bo->cpu_dirty = 1;
}

/* Called with dev->struct_mutex held. A close without a matching
 * mmap/open (fork-inherited VMA or a core bug) must NOT release a
 * reference another VMA still owns, hence the explicit zero guard;
 * VM_DONTCOPY on our VMAs keeps the 3.10 dup_mmap case out. */
static void p7580_gem_vm_put(struct p7580_bo *bo)
{
	if (!bo->vma_refs) {
		WARN_ON_ONCE(1);
		return;
	}
	if (--bo->vma_refs == 0)
		p7580_gem_map_unpin(bo);
}

/* VM hooks: the pin accounting wraps the core's GEM-reference
 * accounting. drm_gem_vm_open/close take dev->struct_mutex themselves,
 * so the BO-side critical section is closed before delegating: this
 * VMA still owns its GEM reference (open takes it inside the core
 * call; close drops it inside the core call) and therefore pins the
 * BO across the hand-over. */
static void p7580_gem_vm_open(struct vm_area_struct *vma)
{
	struct drm_gem_object *obj = vma->vm_private_data;
	struct p7580_bo *bo = to_p7580_bo(obj);
	struct drm_device *dev = obj->dev;

	if (p7580_bo_cpu_mapped(bo)) {
		mutex_lock(&dev->struct_mutex);
		p7580_gem_vm_get(bo);
		mutex_unlock(&dev->struct_mutex);
	}
	drm_gem_vm_open(vma);
}

static void p7580_gem_vm_close(struct vm_area_struct *vma)
{
	struct drm_gem_object *obj = vma->vm_private_data;
	struct p7580_bo *bo = to_p7580_bo(obj);
	struct drm_device *dev = obj->dev;

	if (p7580_bo_cpu_mapped(bo)) {
		mutex_lock(&dev->struct_mutex);
		p7580_gem_vm_put(bo);
		mutex_unlock(&dev->struct_mutex);
	}
	drm_gem_vm_close(vma);
}

void p7580_gem_free_object(struct drm_gem_object *obj)
{
	struct p7580_bo *bo = to_p7580_bo(obj);
	struct p7580_dev *gd;
	struct drm_device *dev = obj->dev;

	/* gpu31-iova: unmap GPU PTEs + flush TLB BEFORE the IOVA is
	 * reusable. p7580_gem_gpu_unmap walks the driver's bo_list
	 * entry: leaf-clear (CPU-side, PM-safe), PM-held TLB
	 * invalidate, bo_list unlink (weak entry, no ref drop -- this
	 * is the unlink that lets the object finish dying,
	 * gpu31-boleak), DMA unbind. After
	 * this the IOVA range is unmapped everywhere; iova_free
	 * below only then returns it to the allocator. Never-bound
	 * BOs (never on bo_list) no-op inside; their DMA mapping is
	 * still torn down here (existing leg below is then a no-op).
	 * Notifier-hook variant removed: direct link instead. */
	p7580_gem_gpu_unmap(obj);

	gd = dev->dev_private;
	if (gd)
		p7580_iova_free(gd, bo);

	if (bo->backing == P7580_BO_SHMEM && bo->dma_addrs && bo->sync_dev) {
		/* Tear down the bind-time DMA mapping before the pages go
		 * away. dev->dev is the platform device (never NULL on the
		 * bound path; guard anyway: free must never crash). */
		if (dev && dev->dev)
			p7580_gem_dma_unbind(obj);
		else {
			kfree(bo->dma_addrs);
			bo->dma_addrs = NULL;
			bo->sync_dev = NULL;
		}
	}
	if (obj->import_attach) {
		/* Imported: sgt is the live exporter mapping; the core
		 * helper unmaps + detaches + drops our dma_buf ref
		 * (drm_prime.c:467-479). */
		drm_prime_gem_destroy(obj, bo->sgt);
		bo->sgt = NULL;
	}
	/* Importer-held dma_buf refs die inside drm_prime_gem_destroy
	 * (dma_buf_put); bo->imported_dmabuf only exists to keep the
	 * pointer visible to debug paths. */
	bo->imported_dmabuf = NULL;
	if (WARN_ON(bo->vmap_count != 0))
		bo->vmap_count = 0;
	/* gpu31-mmaprefs: every VMA holds a GEM reference, so a live
	 * mapping makes this call impossible; a leaked mapping pin
	 * would otherwise strand page references. Drop what is left
	 * (WARN because reaching here means the accounting broke). */
	if (WARN_ON_ONCE(bo->vma_refs != 0))
		bo->vma_refs = 0;
	if (WARN_ON_ONCE(bo->map_pinned))
		p7580_gem_map_unpin(bo);

	if (bo->offset_valid) {
		/* gpu31-mmlock: return the driver-owned fake offset.
		 * Serialised with create/import and with .mmap's lookup
		 * on gd->mmap_offset_lock; removing the hash entry is
		 * also what makes a concurrent .mmap of this offset fail
		 * instead of resurrecting the dying object. */
		p7580_offset_free(gd, bo);
	}
	drm_gem_object_release(obj);

	dma_resv_fini(&bo->resv);			/* 0002 */

	if (bo->backing == P7580_BO_CMA)
		p7580_cma_free(dev, bo);
	else
		p7580_shmem_free(bo);
	kfree(bo);
}

/* ------------------------------------------------------------------ */
/* CPU mmap (fault-driven, mirrors exynos_drm_gem_fault/map_buf)      */
/* ------------------------------------------------------------------ */

/* exynos convert_to_vm_err_msg, verbatim incl. the -EINTR -> NOPAGE arm
 * (-EAGAIN comes from shmem_getpage while the page is under reclaim and
 * is equally transient, so it joins the retry arm). -EBUSY from
 * vm_insert_page means the PTE is already installed (raced fault), which
 * is also a retry/no-op rather than a bus error. */
static unsigned int p7580_fault_err(int ret)
{
	switch (ret) {
	case 0:
	case -ERESTARTSYS:
	case -EINTR:
	case -EAGAIN:
	case -EBUSY:
		return VM_FAULT_NOPAGE;
	case -ENOMEM:
		return VM_FAULT_OOM;
	default:
		return VM_FAULT_SIGBUS;
	}
}

/* Fault-time PTE install. Two shapes, picked by the VMA flags the
 * handler installed:
 *
 *  - local SHMEM (VM_MIXEDMAP, p7580_gem_mmap): vm_insert_page() of
 *    bo->pages[off]. insert_page (mm/memory.c) rejects a non-individual
 *    page (PageAnon), flushes the dcache line, get_page()s the page,
 *    page_add_file_rmap()s it and set_pte_at()s a NORMAL pte -- so the
 *    PTE owns a reference the mm releases at zap. -EBUSY means the PTE
 *    is already present (a raced fault on the same address): the retry
 *    arm above, no reference taken, no page leaked. The BO page array
 *    is immutable after create, so the install needs no lock, and
 *    sleeping is fine here: fault context holds mmap_sem for read,
 *    which vm_insert_page permits because VM_MIXEDMAP is already set
 *    (see its BUG_ONs).
 *
 *  - CMA / PRIME-imported (still VM_PFNMAP from .mmap's setup, mapped
 *    immediately by p7580_gem_mmap, so normally never faulted):
 *    vm_insert_pfn() of the CMA page or the attachment page, which is
 *    the only insert helper legal on a PFNMAP-only VMA (vm_insert_mixed
 *    BUG_ONs there). */
static int p7580_map_page(struct p7580_bo *bo, struct vm_area_struct *vma,
			  unsigned long f_vaddr, pgoff_t page_offset)
{
	struct scatterlist *sgl;
	unsigned long pfn;
	unsigned int i;

	if (page_offset >= (bo->base.size >> PAGE_SHIFT))
		return -EINVAL;

	if (p7580_bo_cpu_mapped(bo)) {
		struct page *page = bo->pages[page_offset];

		if (!page)
			return -ENOENT;
		return vm_insert_page(vma, f_vaddr, page);
	}

	if (bo->backing == P7580_BO_CMA) {
		pfn = __phys_to_pfn(bo->cma_paddr) + page_offset;
	} else if (bo->sgt) {
		/* Imported: walk the live attachment mapping exactly like
		 * exynos_drm_gem_map_buf (sg lengths, not page index). */
		sgl = bo->sgt->sgl;
		for_each_sg(bo->sgt->sgl, sgl, bo->sgt->nents, i) {
			if (page_offset < (sgl->length >> PAGE_SHIFT))
				break;
			page_offset -= (sgl->length >> PAGE_SHIFT);
		}
		if (!sgl)
			return -EINVAL;
		pfn = __phys_to_pfn(sg_phys(sgl)) + page_offset;
	} else {
		return -ENODEV;
	}
	return vm_insert_pfn(vma, f_vaddr, pfn);
}

int p7580_gem_fault(struct vm_area_struct *vma, struct vm_fault *vmf)
{
	struct drm_gem_object *obj = vma->vm_private_data;
	struct p7580_bo *bo = to_p7580_bo(obj);
	unsigned long f_vaddr;
	pgoff_t page_offset;
	int ret;

	page_offset = ((unsigned long)vmf->virtual_address -
		       vma->vm_start) >> PAGE_SHIFT;
	f_vaddr = (unsigned long)vmf->virtual_address;

	/* No outer lock: the state this path reads (bo->pages,
	 * bo->cma_paddr, bo->sgt) is immutable for the BO's lifetime,
	 * vm_insert_page/vm_insert_pfn take the pte lock themselves, and
	 * the VMA's GEM reference (drm_gem_vm_open) keeps the BO -- and
	 * for imported BOs the attachment -- alive across the call. Same
	 * shape as the udl fault handler; avoids taking struct_mutex in
	 * fault context at all. */
	ret = p7580_map_page(bo, vma, f_vaddr, page_offset);
	pr_info_ratelimited("p7580_gem_fault: page=0x%lx vaddr=0x%lx vflags=0x%lx backing=%u pages=%p sgt=%p rc=%d\n",
		(unsigned long)page_offset, f_vaddr, vma->vm_flags,
		bo->backing, bo->pages, bo->sgt, ret);
	return p7580_fault_err(ret);
}

/* gem_vm_ops for this driver (exynos shape: fault/open/close from the
 * core). Published to the core as driver->gem_vm_ops in main.c
 * (non-static: referenced from another TU). The open/close hooks are
 * the pin-accounting wrappers around drm_gem_vm_open/close (see the
 * gpu31-mmaprefs block above), not raw core helpers: a split (mremap,
 * partial unmap) calls ->open on the new VMA and ->close on each part,
 * and the mapping reference must follow that pairing. */
const struct vm_operations_struct p7580_gem_vm_ops = {
	.fault = p7580_gem_fault,
	.open = p7580_gem_vm_open,
	.close = p7580_gem_vm_close,
};

/* Driver .fops mmap (GEM path): resolve the fake offset in the
 * driver-owned table (gpu31-mmlock), then set the VMA up for the BO's
 * backing.
 *
 *  - CMA (WC scanout): dma_mmap_attrs() immediately, unchanged. The
 *    arm32 arm_dma_mmap backend treats vma->vm_pgoff as a page index
 *    into the buffer, so it is reset to 0 first -- the fake key >>
 *    PAGE_SHIFT is NOT a buffer index (gpu31-mmap2).
 *  - PRIME-imported BOs: remap_pfn_range() per attachment sg chunk,
 *    unchanged. The pages belong to the exporter and are pinned by
 *    bo->sgt / the live dma_buf attachment, so no local reference is
 *    taken.
 *  - local SHMEM BOs: NO immediate mapping. The flags installed above
 *    (VM_IO|VM_PFNMAP|VM_DONTEXPAND|VM_DONTDUMP) are turned into the
 *    fault-driven VM_MIXEDMAP shape: clear VM_PFNMAP, set
 *    VM_MIXEDMAP|VM_DONTCOPY, keep the vm_ops. This is verbatim the
 *    in-tree udl_gem_mmap() shape (drivers/gpu/drm/udl/udl_gem.c) and
 *    needs no second ops table. Each PTE is installed later by
 *    p7580_gem_fault() -> vm_insert_page(), which is what gives the
 *    mapping real page references; on top of that the mapping pins
 *    every page of the BO for its lifetime (p7580_gem_vm_get) and
 *    drops them on the last close (p7580_gem_vm_put). VM_DONTCOPY
 *    matches the vendor kbase user mapping on this device
 *    (mali_kbase_mem_linux.c) and keeps a fork from duplicating the
 *    VMA: dup_mmap does not call ->open, so the child's close would
 *    release a reference no take ever paired.
 *
 * WC default (covers both SHMEM CREATE_BO and CMA scanout), cached
 * opt-in (exynos update_vm_cache_attr shape). COHERENCY_NONE: WC is
 * MT_NORMAL_NC, so no CPU cache lines exist to flush on either path;
 * the GPU PTW side is synced by the driver's map_bo dma_sync
 * maintenance, not here. */
int p7580_gem_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct drm_file *priv = filp->private_data;
	struct drm_device *dev = priv->minor->dev;
	struct p7580_dev *gd = dev->dev_private;
	struct drm_gem_object *obj;
	struct p7580_bo *bo;
	struct scatterlist *sgl;
	unsigned long vm_size, pfn, off;
	unsigned int i;
	int ret;

	if (!gd || drm_device_is_unplugged(dev))
		return -ENODEV;

	/* gpu31-mmlock: resolve the fake offset in the driver's own table
	 * under mmap_offset_lock (core drm_gem_mmap() walked the unlocked
	 * core hash while free_job could be removing an entry from it).
	 * The lookup returns the object with a reference taken -- the VMA
	 * reference the core helper used to take -- unless the object is
	 * already dying (kref_get_unless_zero), in which case the offset
	 * is stale. An offset we never handed out is not ours: keep the
	 * core legacy-map fallback exactly as drm_gem_mmap() did. */
	vm_size = vma->vm_end - vma->vm_start;
	pr_info("p7580_gem_mmap: enter fop=%pS fop_mmap=%pS fop_ioctl=%pS pgoff=0x%lx vm=0x%lx vflags=0x%lx minor_type=%d minor_idx=%d drv=%s gem_vm_ops=%p\n",
		filp->f_op, filp->f_op ? filp->f_op->mmap : NULL,
		filp->f_op ? filp->f_op->unlocked_ioctl : NULL,
		vma->vm_pgoff, vm_size, vma->vm_flags,
		priv->minor->type, priv->minor->index,
		dev->driver->name ? dev->driver->name : "?",
		dev->driver->gem_vm_ops);

	obj = p7580_offset_lookup(gd, vma->vm_pgoff);
	if (!obj) {
		int drc;

		pr_info("p7580_gem_mmap: offset_lookup MISS pgoff=0x%lx\n",
			vma->vm_pgoff);
		drc = drm_mmap(filp, vma);
		pr_info("p7580_gem_mmap: drm_mmap fallback rc=%d pgoff=0x%lx\n",
			drc, vma->vm_pgoff);
		return drc;
	}

	if (vm_size > obj->size ||
	    !dev->driver->gem_vm_ops) {
		pr_info("p7580_gem_mmap: bad request vm=0x%lx obj_size=0x%zx gem_vm_ops=%p rc=-EINVAL\n",
			vm_size, obj->size, dev->driver->gem_vm_ops);
		drm_gem_object_unreference_unlocked(obj);
		return -EINVAL;
	}

	/* VMA shape drm_gem_mmap() installed: PFNMAP until the SHMEM arm
	 * below turns it into the fault-driven VM_MIXEDMAP form; the
	 * driver's gem_vm_ops; WC prot. The reference taken above becomes
	 * the mapping reference (vm_close drops it). */
	vma->vm_flags |= VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP;
	vma->vm_ops = dev->driver->gem_vm_ops;
	vma->vm_private_data = obj;
	vma->vm_page_prot = pgprot_writecombine(vm_get_page_prot(vma->vm_flags));
	mutex_lock(&dev->struct_mutex);
	drm_vm_open_locked(dev, vma);
	mutex_unlock(&dev->struct_mutex);

	/* The fake offset key served its purpose (BO lookup); from here
	 * on vma describes a byte range inside THIS BO, starting at 0. */
	vma->vm_pgoff = 0;

	bo = to_p7580_bo(obj);
	pr_info("p7580_gem_mmap: hit obj_size=0x%zx offset_valid=%u node_start=0x%llx backing=%u sgt=%p pages=%p nr_pages=%u cache_attr=0x%x\n",
		obj->size, bo->offset_valid,
		(unsigned long long)bo->offset_node.start, bo->backing,
		bo->sgt, bo->pages, bo->nr_pages, bo->cache_attr);

	/* WC default (covers both SHMEM CREATE_BO and CMA scanout), cached
	 * opt-in (exynos update_vm_cache_attr shape). COHERENCY_NONE: WC is
	 * MT_NORMAL_NC, so no CPU cache lines exist to flush on either
	 * path; the GPU PTW side is synced by the driver's map_bo
	 * dma_sync maintenance, not here. */
	if (bo->cache_attr & P7580_GEM_CACHABLE)
		vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);
	else if ((bo->cache_attr & P7580_GEM_WC) ||
		 !(bo->cache_attr & P7580_GEM_CACHABLE))
		vma->vm_page_prot =
			pgprot_writecombine(vm_get_page_prot(vma->vm_flags));

	if (bo->backing == P7580_BO_CMA && !bo->sgt) {
		DEFINE_DMA_ATTRS(attrs);
		dma_set_attr(DMA_ATTR_WRITE_COMBINE, &attrs);
		ret = dma_mmap_attrs(obj->dev->dev, vma, bo->cma_vaddr,
				     bo->cma_paddr, obj->size, &attrs);
		pr_info("p7580_gem_mmap: cma dma_mmap_attrs rc=%d size=0x%zx paddr=%pa\n",
			ret, obj->size, &bo->cma_paddr);
		if (ret)
			goto err_close;
		return 0;
	}

	if (bo->sgt) {
		off = 0;
		for_each_sg(bo->sgt->sgl, sgl, bo->sgt->nents, i) {
			unsigned long chunk = (unsigned long)sgl->length;
			if (chunk > vm_size - off)
				chunk = vm_size - off;
			pfn = __phys_to_pfn(sg_phys(sgl));
			ret = remap_pfn_range(vma, vma->vm_start + off, pfn,
					chunk, vma->vm_page_prot);
			pr_info("p7580_gem_mmap: sgt chunk=%u off=0x%lx pfn=0x%lx rc=%d\n",
				i, off, pfn, ret);
			if (ret)
				goto err_close;
			off += sgl->length;
			if (off >= vm_size)
				break;
		}
		return 0;
	}

	if (!bo->pages) {
		ret = -ENODEV;
		pr_info("p7580_gem_mmap: no pages/sgt backing=%u rc=-ENODEV\n",
			bo->backing);
		goto err_close;
	}

	/* Local SHMEM: fault-driven VM_MIXEDMAP (see the comment above).
	 * Take the mapping reference for the whole BO -- the pages no
	 * fault touches yet are covered too -- then let the faults
	 * install PTEs. Serialised by struct_mutex against a concurrent
	 * last close of another mapping of the same BO. */
	vma->vm_flags &= ~VM_PFNMAP;
	vma->vm_flags |= VM_MIXEDMAP | VM_DONTCOPY;
	pr_info("p7580_gem_mmap: mixedmap vflags=0x%lx vma_refs(before)=%u npages=%u rc=0\n",
		vma->vm_flags, bo->vma_refs, bo->nr_pages);
	mutex_lock(&obj->dev->struct_mutex);
	p7580_gem_vm_get(bo);
	mutex_unlock(&obj->dev->struct_mutex);
	return 0;

err_close:
	/* The VMA reference taken by the lookup (and registered with
	 * drm_vm_open_locked above) is dropped by the core close helper,
	 * exactly as the old drm_gem_mmap() error path did. */
	pr_info("p7580_gem_mmap: FAIL branch rc=%d pgoff=0x%lx vm=0x%lx\n",
		ret, vma->vm_pgoff, vm_size);
	drm_gem_vm_close(vma);
	return ret;
}

/* ------------------------------------------------------------------ */
/* WAIT_BO (mirrors v5.2 panfrost_wait_bo on the 0002 resv shim)      */
/* ------------------------------------------------------------------ */

/* Driver wait helper behind the WAIT_BO ioctl. timeout is jiffies;
 * the 0002 shim locks resv->lock internally and handles the excl +
 * shared fence set (shared only when wait_all). */
long p7580_gem_wait(struct drm_device *dev, struct drm_file *file_priv,
		    uint32_t handle, long timeout_jiffies, int wait_all)
{
	struct drm_gem_object *obj;
	struct p7580_bo *bo;
	long ret;

	obj = drm_gem_object_lookup(dev, file_priv, handle);
	if (!obj)
		return -ENOENT;
	bo = to_p7580_bo(obj);
	ret = dma_resv_wait_timeout(&bo->resv, wait_all, true,
				    timeout_jiffies);
	drm_gem_object_unreference_unlocked(obj);
	return ret;
}

/* ------------------------------------------------------------------ */
/* PRIME (real attachment-backed sharing; never import-by-copy)       */
/* ------------------------------------------------------------------ */

/* GPU page-table mapping hook bodies (declared above create so the
 * contract comment lives next to the create path; DriverAssemble
 * includes this header for the prototypes). */

phys_addr_t p7580_bo_page_phys(struct drm_gem_object *obj,
			       unsigned int idx, int *ok)
{
	struct p7580_bo *bo = to_p7580_bo(obj);
	unsigned int npages = bo->base.size >> PAGE_SHIFT;
	struct scatterlist *sgl;
	unsigned int off = idx;
	unsigned int i;

	if (idx >= npages) {
		if (ok)
			*ok = 0;
		return 0;
	}
	if (bo->backing == P7580_BO_CMA) {
		if (ok)
			*ok = 1;
		return (phys_addr_t)bo->cma_paddr + ((phys_addr_t)idx <<
						     PAGE_SHIFT);
	}
	if (bo->sgt && !bo->pages) {
		for_each_sg(bo->sgt->sgl, sgl, bo->sgt->nents, i) {
			if (off < (sgl->length >> PAGE_SHIFT)) {
				if (ok)
					*ok = 1;
				return (phys_addr_t)sg_phys(sgl) +
				       ((phys_addr_t)off << PAGE_SHIFT);
			}
			off -= (sgl->length >> PAGE_SHIFT);
		}
		if (ok)
			*ok = 0;
		return 0;
	}
	if (bo->pages && bo->pages[idx]) {
		/* gpu31-coherency: prefer the bind-time bus address (PTEs
		 * must carry the dma_map result, not page_to_phys, so a
		 * non-identity tree still programs the right address).
		 * Never-bound BOs fall back to page_to_phys (identity). */
		if (ok)
			*ok = 1;
		return p7580_bo_dma_addr(obj, idx);
	}
	if (ok)
		*ok = 0;
	return 0;
}

/* Driver .gem_prime_get_sg_table: fresh table per call (the core's
 * map path frees it after dma_map_sg; caching it here would
 * double-free). CMA is a single entry; SHMEM/imported walk the page
 * array via the helper (which uses sg_alloc_table_from_pages). */
struct sg_table *p7580_gem_prime_get_sg_table(struct drm_gem_object *obj)
{
	struct p7580_bo *bo = to_p7580_bo(obj);
	struct sg_table *sgt;

	if (bo->backing == P7580_BO_CMA) {
		sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
		if (!sgt)
			return ERR_PTR(-ENOMEM);
		if (sg_alloc_table(sgt, 1, GFP_KERNEL)) {
			kfree(sgt);
			return ERR_PTR(-ENOMEM);
		}
		sg_set_buf(sgt->sgl, bo->cma_vaddr, obj->size);
		return sgt;
	}

	if (bo->sgt && obj->import_attach)
		/* Re-export of an imported BO: hand out the live
		 * attachment mapping (exynos dmabuf.c shape: the exporter's
		 * map_dma_buf owns the table). */
		return bo->sgt;

	if (!bo->pages)
		return ERR_PTR(-ENODEV);
	/* drm_prime_pages_to_sg builds the table with
	 * sg_alloc_table_from_pages (present, scatterlist.h:237). */
	return drm_prime_pages_to_sg(bo->pages, bo->nr_pages);
}

/* Driver .gem_prime_import_sg_table: wrap the exporter's live mapping.
 * The core (drm_prime.c:500) passes exactly the pointer its
 * dma_buf_map_attachment returned, and our free path hands that same
 * pointer to drm_prime_gem_destroy -- so store it, do NOT copy it.
 * No page allocation happens here (review F1). */
struct drm_gem_object *p7580_gem_prime_import_sg_table(
		struct drm_device *dev, size_t size, struct sg_table *sgt)
{
	struct p7580_dev *gd;
	struct p7580_bo *bo;
	int ret;

	size = round_up(size, PAGE_SIZE);
	if (!dev || !sgt || !size)
		return ERR_PTR(-EINVAL);
	/* Importing can only happen on a bound device: the IOVA and
	 * fake-offset allocators both live in dev_private. Fail closed
	 * instead of guessing (a NULL here used to be silently skipped
	 * on the IOVA leg and would crash the offset leg). */
	gd = dev->dev_private;
	if (!gd)
		return ERR_PTR(-ENODEV);

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return ERR_PTR(-ENOMEM);

	ret = drm_gem_private_object_init(dev, &bo->base, size);
	if (ret) {
		kfree(bo);
		return ERR_PTR(ret);
	}

	bo->backing = P7580_BO_SHMEM;
	bo->cache_attr = P7580_GEM_WC;
	bo->sgt = sgt;

	dma_resv_init(&bo->resv);			/* 0002 */

	ret = p7580_offset_alloc(gd, bo);
	if (ret) {
		dma_resv_fini(&bo->resv);
		drm_gem_object_release(&bo->base);
		kfree(bo);
		return ERR_PTR(ret);
	}

	/* F-GEM2: same per-device IOVA allocator as create (never the
	 * GEM mmap-offset manager). Imported BOs carry the exporter's
	 * attachment mapping in bo->sgt; the node owns the new range
	 * and free removes it. */
	{
		unsigned long npages = size >> PAGE_SHIFT;
		struct drm_mm_node *hole;
		int alloc_ret = -ENOSPC;

		mutex_lock(&gd->iova_lock);
		hole = drm_mm_search_free(&gd->iova_mm, npages, 0, false);
		if (hole) {
			memset(&bo->iova_node, 0, sizeof(bo->iova_node));
			if (!drm_mm_insert_node(&gd->iova_mm, &bo->iova_node,
						npages, 0)) {
				bo->iova = bo->iova_node.start << PAGE_SHIFT;
				bo->iova_valid = 1;
				alloc_ret = 0;
			}
		}
		mutex_unlock(&gd->iova_lock);
		if (alloc_ret) {
			p7580_offset_free(gd, bo);
			dma_resv_fini(&bo->resv);
			drm_gem_object_release(&bo->base);
			kfree(bo);
			return ERR_PTR(alloc_ret);
		}
	}

	return &bo->base;
}

/* Driver .gem_prime_vmap: one GEM reference per live CPU mapping
 * (review F2). The vaddrs slots record them so vunmap can tell a
 * foreign pointer from ours. CMA returns the coherent kernel address
 * (still pinned by the ref); SHMEM/imported vmaps the page array. */
void *p7580_gem_prime_vmap(struct drm_gem_object *obj)
{
	struct p7580_bo *bo = to_p7580_bo(obj);
	void *vaddr = NULL;
	unsigned int i;

	if (bo->vmap_count >= P7580_VMAP_MAX)
		return NULL;
	for (i = 0; i < P7580_VMAP_MAX; i++)
		if (!bo->vaddrs[i])
			break;
	if (i >= P7580_VMAP_MAX)
		return NULL;

	drm_gem_object_reference(obj);
	if (bo->backing == P7580_BO_CMA) {
		vaddr = bo->cma_vaddr;
	} else if (bo->pages) {
		vaddr = vmap(bo->pages, bo->nr_pages, VM_MAP,
			     pgprot_writecombine(PAGE_KERNEL));
	} else if (bo->sgt) {
		/* Imported local re-export path: no local page array;
		 * map the attachment pages transiently. */
		struct page **pages;
		unsigned int np = obj->size >> PAGE_SHIFT;
		struct scatterlist *sgl;
		unsigned int pg = 0, j;

		pages = kmalloc_array(np, sizeof(*pages), GFP_KERNEL);
		if (pages) {
			for_each_sg(bo->sgt->sgl, sgl, bo->sgt->nents, j) {
				struct page *p = sg_page(sgl);
				unsigned int n = sgl->length >> PAGE_SHIFT;

				while (n-- && pg < np)
					pages[pg++] = p++;
			}
			if (pg == np)
				vaddr = vmap(pages, np, VM_MAP,
					     pgprot_writecombine(PAGE_KERNEL));
			kfree(pages);
		}
	}
	if (!vaddr) {
		drm_gem_object_unreference(obj);
		return NULL;
	}
	bo->vaddrs[i] = vaddr;
	bo->vmap_count++;
	return vaddr;
}

/* Driver .gem_prime_vunmap: drop the pin taken in vmap. Unknown
 * pointers are rejected (caller bug) instead of unmapping blindly. */
void p7580_gem_prime_vunmap(struct drm_gem_object *obj, void *vaddr)
{
	struct p7580_bo *bo = to_p7580_bo(obj);
	unsigned int i;

	if (!vaddr)
		return;
	for (i = 0; i < P7580_VMAP_MAX; i++) {
		if (bo->vaddrs[i] == vaddr)
			break;
	}
	if (i >= P7580_VMAP_MAX) {
		WARN_ON(1);
		return;
	}
	if (bo->backing != P7580_BO_CMA || bo->pages || bo->sgt)
		if (!(bo->backing == P7580_BO_CMA && !bo->pages &&
		      !bo->sgt))
			vunmap(vaddr);
	bo->vaddrs[i] = NULL;
	bo->vmap_count--;
	drm_gem_object_unreference(obj);
}

/* Driver .gem_prime_export: stock core helper (dma_buf ops +
 * get_sg_table -> dma_map_sg). */
struct dma_buf *p7580_gem_prime_export(struct drm_device *dev,
				       struct drm_gem_object *obj, int flags)
{
	return drm_gem_prime_export(dev, obj, flags);
}

/* Driver .gem_prime_import: entry point the core calls for
 * PRIME_FD_TO_HANDLE. Self-imports (dma_buf->priv is a GEM object from
 * this dev, i.e. our own export) bump the GEM ref instead of wrapping
 * a new object (core drm_gem_prime_import fast path, drm_prime.c:
 * 273-288). The core helper is static in drm_prime.c, so the check
 * below is by construction: only GEM exports of THIS driver carry a
 * (dev, gem_prime_import) pair that routes back here. Cross-device
 * GEM dma_bufs land in the attach path like any foreign exporter. */
struct drm_gem_object *p7580_gem_prime_import(struct drm_device *dev,
					     struct dma_buf *dma_buf)
{
	struct drm_gem_object *obj;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	int ret;

	if (!dev->driver->gem_prime_import_sg_table)
		return ERR_PTR(-EINVAL);

	if (!dma_buf || !dma_buf->ops)
		return ERR_PTR(-EINVAL);

	if (dma_buf->priv) {
		obj = dma_buf->priv;
		if (obj->dev == dev &&
		    dev->driver->gem_prime_import == p7580_gem_prime_import) {
			drm_gem_object_reference(obj);
			return obj;
		}
	}

	attach = dma_buf_attach(dma_buf, dev->dev);
	if (IS_ERR(attach))
		return ERR_PTR(PTR_ERR(attach));

	/* Attachment-backed import: the core's fd lookup already holds
	 * the dma_buf (dma_buf_get in PRIME_FD_TO_HANDLE before this
	 * runs). Take the explicit import ref so detach/put in free
	 * cannot race the exporter's release (cf. drm_gem_prime_import's
	 * get_dma_buf). */
	get_dma_buf(dma_buf);

	sgt = dma_buf_map_attachment(attach, DMA_BIDIRECTIONAL);
	if (IS_ERR_OR_NULL(sgt)) {
		ret = PTR_ERR(sgt);
		goto fail_detach;
	}

	obj = dev->driver->gem_prime_import_sg_table(dev, dma_buf->size, sgt);
	if (IS_ERR(obj)) {
		ret = PTR_ERR(obj);
		goto fail_unmap;
	}

	to_p7580_bo(obj)->sgt = sgt;
	to_p7580_bo(obj)->imported_dmabuf = dma_buf;
	obj->import_attach = attach;
	return obj;

fail_unmap:
	dma_buf_unmap_attachment(attach, sgt, DMA_BIDIRECTIONAL);
fail_detach:
	dma_buf_detach(dma_buf, attach);
	dma_buf_put(dma_buf);
	return ERR_PTR(ret);
}
