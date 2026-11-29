# gpu31-stock-coherency — how the stock J7 stack avoided per-frame CPU cache maintenance, and what to change in panfrost7580

Date: 2026-11-29. Owner: StockCoherencyRE (read-only RE; no kernel/device edit).
Reads: `gpu31-coherency.md`, `gpu31-cachedir.md`, `mali-kbase-stock-reference.md`,
`gpu31-dmabuf.md`, `gpu.md`, `session5-60fps-state.md`, `live-state-2026-11-27.md`.

## 0. Verdict

The stock stack does **no per-frame CPU cache maintenance anywhere**, and it does not
get it by a cheaper sync call — it gets it by **never creating a CPU-cacheable alias of
a GPU/display buffer in the first place**:

1. `gralloc.exynos5.so` allocates from the **ION system heap (heap id 0) with
   `flags = 0`** for every HW-render / HW-texture / HW-composer / video buffer. With no
   `ION_FLAG_CACHED`, ION's `mmap` installs a **write-combine (`MT_NORMAL_NC`) user
   mapping** (`ion.c:1416-1417`), so userspace leaves no cache lines at all.
2. `ION_FLAG_CACHED|ION_FLAG_CACHED_NEEDS_SYNC` (=3) is set **only** when the caller asks
   for CPU reads (`(usage & GRALLOC_USAGE_SW_READ_MASK)` test). Then, and only then,
   `gralloc_lock`/`gralloc_unlock` call `ion_sync_fd` (ION_IOC_SYNC) — once per CPU
   access, at the buffer's CPU-access points, never per frame for GPU targets.
3. The framebuffer/scanout buffer is `ion_alloc(..., EXYNOS_ION_HEAP_SYSTEM_MASK, 0)`
   (noncached) in the display driver itself.
4. kbase (t72x/r7p0, the ROM's DDK) never dma_syncs data BOs per job. Its sync API
   (`KBASE_FUNC_MEM_SYNC` → `kbase_sync_now`) is **a no-op unless the region is
   `KBASE_REG_CPU_CACHED`** (`mali_kbase_mem.c:916`), i.e. unless userspace asked for
   cached CPU memory; `kbase_vmap` likewise syncs only cached regions.
   For imported gralloc buffers kbase maps/unmaps the dma-buf attachment **once per
   atom** (`mali_kbase_jd.c:207-295,319-360`) and re-inserts GPU PTEs — cost, but no
   cache ops: `ion_map_dma_buf` returns immediately for a noncached buffer
   (`ion.c:1185-1190`).

Our driver already has the same *mapping* choice (user mmap is
`pgprot_writecombine`, `gem.c:1551-1557`; `prime_vmap` is WC too), but still runs the
cached-buffer sync model on top of it: clean every submitted BO page at SUBMIT, and
clean+invalidate every job BO page in the completion IRQ. That is the 74 ms. **The stock
answer is: drop both legs for BOs that have no cacheable alias — which is all of them in
the normal KWin/Plasma path.**

## 1. ION: heaps, flags, and what the kernel does with them

### 1.1 Constants (this tree, and string-identical in the stock kernel image)

`drivers/staging/android/uapi/ion.h:59-73`:

| flag | value | kernel behaviour |
|---|---|---|
| `ION_FLAG_CACHED` | 1 | `buffer->flags` bit; user mmap is **cacheable**; allocation from the cached page pool (`ion_system_heap.c:255` `ION_FLAG_CACHED_POOL`, `ion_page_pool.c:230,259`) |
| `ION_FLAG_CACHED_NEEDS_SYNC` | 2 | with CACHED: user PTEs are installed **at mmap** (`heap->ops->map_user`), *not* fault-tracked; userspace must call ION_IOC_SYNC at CPU access points |
| `ION_FLAG_PRESERVE_KMAP` | 4 | deprecated/ignored |
| `ION_FLAG_NOZEROED` | 8 | skip zero-fill |
| `ION_FLAG_PROTECTED` | 16 | userspace mmap refused (`ion.c:1380`) |

Heap ids (`include/linux/exynos_ion.h:26-39`): `ION_HEAP_TYPE_EXYNOS_CONTIG =
ION_HEAP_TYPE_CUSTOM+1`, `ION_HEAP_TYPE_EXYNOS = CUSTOM+2`;
`EXYNOS_ION_HEAP_SYSTEM_ID 0`, `EXYNOS_ION_HEAP_EXYNOS_CONTIG_ID 4`,
`EXYNOS_ION_HEAP_EXYNOS_ID 5`, `EXYNOS_ION_HEAP_CHUNK_ID 6`.
Heap table: `exynos/exynos_ion.c:1295-1310` (`ion_noncontig_heap` id 0,
`exynos_noncontig_heap` id 5, `exynos_contig_heap` id 4).
ioctls: ALLOC nr 0, SHARE nr 4, IMPORT nr 5, **SYNC nr 7**, PRELOAD nr 8
(`uapi/ion.h:139-205`).

### 1.2 What each flag does at mmap / dma-buf time

`ion.c:1405-1421` (`ion_mmap`):

```c
if (ion_buffer_fault_user_mappings(buffer)) {     /* CACHED && !NEEDS_SYNC */
        vma->vm_flags |= VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP;
        vma->vm_ops = &ion_vma_ops;               /* fault-tracked */
        ...
}
if (!(buffer->flags & ION_FLAG_CACHED))
        vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);   /* WC */
```

`ion_vm_fault` (`ion.c:1309-1321`) marks the page CPU-dirty on every fault
(`ion_buffer_page_dirty`). `ion_buffer_sync_for_device` (`ion.c:1271-1306`) is called
from `ion_map_dma_buf` (`ion.c:1230-1241`, i.e. on every `dma_buf_map_attachment`):

```c
if (!ion_buffer_cached(buffer)) return;                  /* noncached: nothing */
if (!ion_buffer_fault_user_mappings(buffer)) return;     /* NEEDS_SYNC: userspace's job */
for each page: if (dirty) ion_pages_sync_for_device(page, PAGE_SIZE, dir);
zap_page_range(vma, ...);                                /* drop user PTEs */
```

`ION_IOC_SYNC` → `ion_sync_for_device` (`ion.c:1618-1650`) does the mirror-image test:

```c
if (!ion_buffer_cached(buffer) || ion_buffer_fault_user_mappings(buffer)) return 0;
... exynos_sync_single/sg_for_device(...)  /* whole buffer, clean */
```

So the two sync entry points are **complementary and both no-ops for noncached
buffers**. `exynos_ion_sync_dmabuf_for_device` (`exynos/exynos_ion.c:884-920`, used by
kbase and by DECON) has the same early-out at `:894-896`.

**Consequence for the SoC: on a `flags=0` allocation there is no code path in ION that
ever touches a cache line for that buffer.** The WC mapping means there are none.

## 2. Gralloc: which heap/flags for what, and who syncs

Binary: `/system/lib/hw/gralloc.exynos5.so`, 26,576 B, sha256 `9a822343…ca5635`
(extracted from `system.ext4`; `llvm-readelf` shows it imports only
`ion_open/ion_alloc_fd/ion_import/ion_free/ion_sync_fd`, `mmap`, `ioctl`, and defines
`gralloc_lock/unlock/register_buffer/…` itself).

Decoded (Thumb, `gralloc_thumb.dis`):

* `_select_heap(usage)` at `0x138c`: returns **0x1 (system heap)** for ordinary buffers,
  **0x10 (EXYNOS contig heap)** only for the protected / private-video usage bits.
* Allocation flags (`0x14d6-0x1626`):
  * `r9 = 0` — **the normal case**;
  * `r9 = 0x3` (`ION_FLAG_CACHED|CACHED_NEEDS_SYNC`) when `(usage & 0xf) == 3`
    (i.e. the caller declared CPU reads), `+0x20` more when `usage & 0x200`
    (HW_RENDER). 0x20 has no definition in the shipping uapi; it is set **only** on
    this CPU-read path and never on a pure-GPU/scanout buffer, so it does not affect
    the conclusion.
  * `r9 |= 0x8` (`NOZEROED`) for one private usage bit; protected/video paths add the
    contig-region mask + `ION_FLAG_PROTECTED` (0x10).
  * `ion_alloc_fd(fd, size, align=0, heap_mask, flags, &handle)` at `0x1626`.
* `gralloc_lock` at `0x2551` lazily calls the map helper (`0x2584 → 0x21b8`), which
  `mmap()`s the ion fd and, after each successful mmap, calls
  `ion_sync_fd(ionfd, hnd->fd)` (`0x2310/0x2346`, `0x2368/0x23a4`, `0x23ba/0x23d2`,
  `0x23f4/0x240c`). Mapping is cached in the handle for the buffer's life.
* `gralloc_unlock` at `0x25f8`: `if ((hnd->usage & 0xf) == 3) ion_sync_fd(...)` for
  each plane (`0x2608-0x2634`) — **exactly the predicate that allocated it CACHED**.

Cross-check with Samsung's open-source gralloc (`hardware/samsung_slsi/exynos5`,
`gralloc/gralloc.cpp`, master and the 2015 commit): `_select_heap()` =
`PROTECTED ? contig : system`, and

```c
if ((usage & GRALLOC_USAGE_SW_READ_MASK) == GRALLOC_USAGE_SW_READ_OFTEN)
        ion_flags = ION_FLAG_CACHED | ION_FLAG_CACHED_NEEDS_SYNC;
```

The ROM's build uses a slightly different (newer) predicate for the same decision; the
structure — *cached only when the CPU reads, never for GPU/composer targets* — is
identical.

**Framebuffer/scanout** is not allocated by gralloc at all: `gralloc_map`'s fb arm
`dup()`s `/dev/graphics/fb0`, and the kernel display driver allocated that memory with
`ion_alloc(client, size, 0, EXYNOS_ION_HEAP_SYSTEM_MASK, 0)` —
`drivers/video/exynos/decon_7580/decon_core.c:3091-3092` and
`decon_display/decon_fb.c:2812-2813`, i.e. **noncached**. DECON's
`exynos_ion_sync_dmabuf_for_device()` calls (`decon_core.c:1348`, `decon_fb.c:1580`) are
therefore no-ops.

## 3. kbase (ROM DDK = t72x/r7p0): no per-job data sync

`gpu.md` §1/§2 and `mali-kbase-stock-reference.md` established that the ROM's DDK is
`drivers/gpu/arm/t72x/r7p0` (23 source-path strings in the stock Image) and that the
in-tree source matches the binary for the job-start/IRQ paths. The coherency facts from
that source:

| site | what it does per job | cache maintenance |
|---|---|---|
| `kbase_jd_pre_external_resources` → `kbase_jd_umm_map` (`mali_kbase_jd.c:207-283`, called at `:507`) | `dma_buf_map_attachment(DMA_BIDIRECTIONAL)` + `kbase_mmu_insert_pages` for each external resource **of the atom** | only through the exporter's `map_dma_buf`; for ION noncached that is a no-op (`ion.c:1185`) |
| `kbase_jd_post_external_resources` (`:319-360`) | refcount--, `kbase_mmu_teardown_pages`, `dma_buf_unmap_attachment` when the last atom drops it | `ion_unmap_dma_buf` only unlinks the task entry (`ion.c:1243-1248`) |
| job completion / IRQ (`kbase_job_done`, `kbase_gpu_slot_update`) | throttle write, IRQ clear/state, JS bookkeeping | **none** |
| `kbase_sync_single` / `kbase_do_syncset` (`mali_kbase_mem.c:838-886,888-996`) | only on `KBASE_FUNC_MEM_SYNC` from userspace | gated by `if (!(reg->flags & KBASE_REG_CPU_CACHED)) goto out_unlock;` (`:916`) |
| `kbase_vmap`/`kbase_vunmap` (`mali_kbase_mem_linux.c:1672-1823`) | kernel CPU map of a GPU region | `sync_needed = map->is_cached`, i.e. only CPU-cached regions |
| CPU mmap (`mali_kbase_mem_linux.c:1160-1167`) | UK mmap of a GPU region | `pgprot_writecombine()` unless `KBASE_REG_CPU_CACHED` |
| 10969 workaround (`mali_kbase_10969_workaround.c`) | fault path only | two-page clean/invalidate, not per frame |
| soft-job value write (`mali_kbase_softjobs.c:109-116`) | one page | clean+invalidate of 4 bytes |
| page-pool zeroing (`mali_kbase_mem_pool.c:139`), carveout (`mali_kbase_mem_alloc_carveout.c:327,388`) | allocation/free | once per page |

libGLES_mali (`/vendor/lib/egl/libGLES_mali.so`, 23,368,296 B) contains **no ION
references at all** (`strings | grep -iE 'ion_sync|/dev/ion|ION_IOC'` → only
`cl_arm_import_memory_dma_buf`). It gets buffers as dma-buf fds (gralloc/EGL image) and
CPU-maps its *own* allocations through the kbase device, choosing cacheability per
region; the gralloc buffers it never maps are noncached by construction.

**So the only per-job cost in stock is MMU work (PTE insert/teardown + attachment
map/unmap), never a data-cache op.** Our driver keeps BO PTEs resident, so we are
already cheaper than stock there — and we should therefore not need any cache op at all
for the same buffers.

## 4. Who CPU-maps which buffer, and when (stock)

| actor | buffer | mapping | when |
|---|---|---|---|
| gralloc (on behalf of `GraphicBufferMapper::lock`, AOSP `libs/ui/GraphicBufferMapper.cpp:80-121`) | any gralloc buffer | `mmap(ionfd)` WC (noncached alloc) or cached (SW-read alloc) + `ion_sync_fd` | **first `lock()`**, kept for the buffer's life (`gralloc_lock` → map helper) |
| SurfaceFlinger, GLES composition | render target / layers | `eglCreateImageKHR(EGL_NATIVE_BUFFER_ANDROID, buffer)` — no CPU map (`SurfaceFlinger.cpp:3385`) | every frame (GPU only) |
| SurfaceFlinger, HWC composition | layers + fb | buffer handles/fds go to HWC; HWC links **no libion and imports no mmap**, only `open/ioctl` on `/dev/graphics/fb0` (hwcomposer.exynos5 dynsym) | every frame (device only) |
| HWC GSC/MPP path | protected/video intermediate | `libhwcutils.so` links libion + mmap, allocates "destination buffer" (contig/secure) | video/capture only |
| app software canvas (`Surface::lock`, `libs/gui/Surface.cpp:998-1012`) | producer buffer | `setUsage(SW_READ_OFTEN|SW_WRITE_OFTEN)` → **cached alloc**, then `lock()` | only software rendering |
| kernel | fb/scanout | DECON via IOMMU, `ion_alloc(...,flags=0)` | every frame (device only) |

The steady-state UI path therefore has **no CPU mapping of any GPU or display buffer**;
the only CPU-visible buffers are software-rendered ones, and those are the ones allocated
`ION_FLAG_CACHED|NEEDS_SYNC` and synced at lock/unlock.

## 5. Our driver: which sync points are actually required

Our SHMEM BO user mapping is WC by default (`gem.c:1551-1557`), `prime_vmap` is WC
(`pgprot_writecombine(PAGE_KERNEL)`, `gem.c:1837-1838`), CMA is dma-coherent, imported
BOs are the exporter's business. On arm64 WC == `MT_NORMAL_NC`
(`gpu31-cachedir.md` §2): **no CPU cache lines exist**. The only cached alias of a BO
page left in the system is the kernel linear map (`kmap`/`page_address`), which only our
own code uses.

| code path | alias | needs clean (submit) | needs invalidate (completion) |
|---|---|---|---|
| userspace, WC VMA (normal Mesa/KWin) | NC | **no** (WC stores + the `wmb()` before START at `job.c:754`) | **no** (reads hit DRAM) |
| userspace, `P7580_GEM_CACHABLE` VMA (opt-in) | cached | **yes** | **yes** |
| `p7580_gem_prime_vmap` consumer | WC `vmap` | no | no |
| `p7580_drv_shadow_write` (`submit.c:1479`, `kmap_atomic`+memcpy) | **cached linear map** | **yes** — currently the only mandatory one | – |
| `p7580_drv_gpu_read` (`submit.c:1417-1440`) | cached, read | – | yes (already calls `invalidate_for_cpu`) |
| `p7580_gem_debug_read_word` / PTEWALK dump | cached, read | – | yes (already explicit) |
| `p7580_gem_debug_page_ledger` | cached, read | – | **no** (debug only; must stay behind gating) |
| scanout/PRIME-exported BO | none (device) | no | no |
| imported dma-buf | exporter's | no (kbase parity) | no |

### 5.1 The gating that exists today is under-inclusive in one place and over-inclusive in another

Current code (`gem.c:296-345`, `p7580_sync_mode` 0=all / 1=gated / 2=off):

```c
static int p7580_bo_cpu_wrote(struct p7580_bo *bo) {
        return bo->vma_refs || bo->vmap_count || bo->cpu_dirty;
}
static int p7580_bo_cpu_reads_cached(struct p7580_bo *bo) {
        if (bo->vmap_count) return 1;
        return bo->vma_refs && (bo->cache_attr & P7580_GEM_CACHABLE);
}
```

* **Over-inclusive (no saving):** `p7580_bo_cpu_wrote` counts any live WC VMA. Mesa/KWin
  keep BOs mmap'd, so in gated mode almost every submitted BO is still cleaned at
  SUBMIT. WC writes create no cache lines, so this predicate buys nothing.
  Same for the read leg's `vmap_count`: our `prime_vmap` is WC, so a vmap reader sees
  DRAM directly — `vmap_count` is not a cacheable-alias indicator either.
* **Under-inclusive (correctness):** `p7580_drv_shadow_write()` writes the per-chain
  shadow descriptors through `kmap_atomic` (cached) and relies on
  `p7580_gem_submit_sync(shadow->obj)` (`submit.c:2083`) to publish them. The shadow BO
  has `vma_refs == vmap_count == cpu_dirty == 0`, so **mode 1 skips the only clean that
  makes chain-split jobs correct**. `cpu_dirty` must be set there (or the shadow written
  through a WC vmap).

### 5.2 Correct predicate

```
write leg (SUBMIT clean):
    bo->cpu_dirty                                  /* kernel cached-alias write */
 || (bo->vma_refs && (bo->cache_attr & P7580_GEM_CACHABLE))
read leg (completion invalidate):
    (bo->vma_refs && (bo->cache_attr & P7580_GEM_CACHABLE))
```
`cpu_dirty` should then be set only by cached-alias writers (shadow write; any future
`kmap` fill), not by every VMA open — for a WC VMA it can be skipped (a plain `wmb()`
before START already orders WC stores, and `writel()` in `p7580_js_write()` emits
`dsb st` per register write on arm64, same as stock `kbase_reg_write`).

With this predicate the normal KWin/Plasma frame syncs **zero pages**, matching stock.

## 6. Ranked changes (expected saving, correctness risk)

Frame data: 13 fps ≈ 77 ms/frame; `PANFROST_SUBMIT` ≈ 47 ms/call; IRQ-entry → fence
signal ≈ 74 ms (9 samples); dispatch → DONE IRQ ≈ 0.3 ms
(`session5-60fps-state.md`). Savings below are per frame and are not additive with the
77 ms (they overlap); they are measured endpoints to re-measure after each step.

| # | change | expected saving | risk |
|---|---|---|---|
| 1 | **Fix the gated predicate**: drop `vma_refs`/`vmap_count` from the write leg, require `CACHABLE` for both legs (§5.2). | completion leg 74 ms → ~0 that is not DONE-IRQ; SUBMIT clean ≈ half the same page set (est. 30-40 ms of the 47 ms/call) | **medium**: any hidden cached-alias reader/writer regresses. Audit list in §5; `mode 0` stays the fallback |
| 2 | **Publish the chain shadow through a WC vmap** (or set `cpu_dirty=1` in `p7580_drv_shadow_write`) — prerequisite for #1 | 0 (correctness) | none if done; without it: stale descriptors → MMU faults / wrong pixels in chain-split jobs only |
| 3 | **`p7580_drv_map_file_bos`: O(1) mapped flag** (`bo->in_bo_list` set under `bo_lock`, cleared in `p7580_gem_gpu_unmap`) and only walk the file's BOs when a BO was created/imported since the last submit | ~5-10 ms/submit of the 47 ms; removes the 256×bo_list O(n²) scan and 512 mutex ops | **low**; the flag is the same state the list encodes today |
| 4 | **Remove/ration the per-IRQ `pr_info`** (`irq-enter`) if still live on the serial console | can be several ms/frame of the 74 ms; already partly done per `session5-60fps-state.md` | none |
| 5 | Keep the `CACHABLE` path but make it cheap: copy ION's dirty-page model (`ion.c:1271-1320`) — clean only pages the CPU touched, on locate/first-mmap, instead of whole-BO | only matters if a client ever requests CACHABLE | low; medium effort |
| 6 | Batch the bind: one `dma_map_sg`-style pass over the page array at CREATE_BO instead of per-page `dma_map_page` at first `map_bo` (the per-page clean itself is one-time, not per frame) | one-time per BO | low |
| 7 | Consider dropping `dma_unmap_page`'s invalidate at free (stock never unmaps; not a per-frame cost) | 0 | low, no need |

Not recommended: allocating "uncached" BOs (we already map WC — the property is the
mapping, not the allocation); copying stock's per-atom dma-buf map/unmap + PTE teardown
(strictly worse than our resident mappings).

## 7. What stock does that we do not (copy list)

1. **Noncached by construction**: the only cacheable buffers in stock are those the CPU
   reads, and they are explicitly synced at lock/unlock. Copy the *rule*, not the code:
   a BO with no `CACHABLE` mapping must never pay a cache op, regardless of how many
   VMAs/vmaps it has.
2. **ION's `dma_buf_map_attachment` early-out** (`ion.c:1185`) — our BOs are not ION, but
   the equivalent rule for our SHMEM/DMA bind is "noncached ⇒ nothing".
3. **Dirty-page + zap-PTE model** (`ion.c:1271-1320`): clean only pages the CPU faulted
   in, and drop user PTEs when handing the buffer to the device. Reusable if we ever
   need a fast CACHABLE path.
4. **Explicit, user-driven sync for cached memory, never a blanket kernel sweep**: the
   stock UMD may allocate some regions `BASE_MEM_CACHED_CPU` (cached kbase mmap) and
   must then call `KBASE_FUNC_MEM_SYNC` for the exact range before submit
   (`kbase_do_syncset`, gated on `KBASE_REG_CPU_CACHED`). Stock's own internal buffers
   that userspace writes through a WC mapping need nothing. Our equivalent of the
   latter is Mesa's WC mmap; our chain shadow is a *kernel* cached write, so it is the
   one place that must be published (or made WC).
5. **The GPU's own flush bits**: `JS_CONFIG_NEXT = 0x00083700` includes
   START/END flush-clean/invalidate (bits 8..13) — already identical in our
   `p7580_js_config()` (`mali-kbase-stock-reference.md` §2). Nothing to add.

## 8. Evidence index

* Stock kernel image `kernel.bin` (3.10.61, `_text 0xffffffc000205000`): contains
  `drivers/staging/android/ion/ion_system_heap.c`,
  `drivers/staging/android/ion/exynos/exynos_ion.c`, the ion stat-log strings
  `buffer=%08lx, len=%zd, faultmap=%s`, `cached|faultmap`, `cached|needsync`, and the
  whole `drivers/gpu/arm/t72x/r7p0/…` set → the stock ION/kbase code is the same vendor
  fork read here (Nura `scratch-k94`, 3.10.108).
* `system.ext4` (from `AP_J700MUBU2BRC2…tar.md5`) via `debugfs`: `/lib/hw/gralloc.exynos5.so`,
  `/lib/hw/hwcomposer.exynos5.so`, `/lib/libion.so`, `/lib/libhwcutils.so`,
  `/vendor/lib/egl/libGLES_mali.so`.
* Disassembly: `gralloc_thumb.dis` (Thumb) offsets cited in §2; peer artefacts in
  `/home/asdf/tmp-stock/rom/files/`.
* AOSP android-6.0.1_r81: `libs/ui/GraphicBufferMapper.cpp:80-121`,
  `libs/gui/Surface.cpp:998-1012`, `services/surfaceflinger/SurfaceFlinger.cpp:3385`,
  `system/core/libion/ion.c:172-178` (`ion_sync_fd` → `ION_IOC_SYNC`).
* Samsung gralloc source: `android.googlesource.com/platform/hardware/samsung_slsi/exynos5`
  `gralloc/gralloc.cpp` (`_select_heap`, `ion_flags = CACHED|NEEDS_SYNC` only for
  `SW_READ_OFTEN`).

## 9. Verification plan (not run; read-only ticket)

1. Set `/sys/kernel/debug/p7580/sync_mode=1` on the current kernel, read `sync_stats`
   before/after: the counters should show ~0 pages synced for a KWin animation **only
   after** §6.1 lands (today `vma_refs` keeps it near the mode-0 page count).
2. After §6.1+6.2: `--cachedir-test` and `--pattern-test` must pass; chain-split
   workloads (`gpu31-chainsplit`, KWin with `PAN_CHAIN_*`) must show no new
   `TRANSLATION_FAULT` in dmesg; 30-run content probe unchanged.
3. Frame test: 720x720 animated client, expect IRQ→fence ≈ 0.3 ms and SUBMIT ≪ 47 ms;
   then the 74 ms + ~35 ms of `session5-60fps-state.md` are gone and the frame rate is
   GPU/UI bound (offscreen 35-74 fps, composited glmark 1-4 fps is GPU-bound, not this).
4. If a fault family appears after gating, bisect with `sync_mode=0` and check the §5
   audit list first (shadow publish, PTEWALK/debug readers).
