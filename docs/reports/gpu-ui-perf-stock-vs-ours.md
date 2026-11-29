# Stock GPU/display techniques for 60 fps UI vs our Panfrost/KWin stack

Date: 2026-11-28. Read-only RE of the stock Android 6 firmware
(`SAMFW.COM_SM-J700M_PCW_J700MUBU2BRC2_fac.zip`, kernel 3.10.61) plus our
3.10.108 tree and the Mesa/KWin sources we actually ship. No kernel, device or
ROM change was made. This report extends, and does not repeat,
`gpu31-stock-coherency.md` (ION/gralloc cache model), `mali-kbase-stock-reference.md`
(job start/IRQ), `gpu.md` (DDK revision), `session5-60fps-state.md` (current
per-frame numbers) and `decon-kms-plane.md` (our plane model).

## 0. Verdict in five lines

1. **Formats:** stock UI buffers are **linear, non-cached, uncompressed**.
   AFBC exists in `gralloc.exynos5.so` but is gated on `ddk.set.afbc`, whose
   compiled default is `"0"` and which is set nowhere in the ROM. The Mali-T720
   is arch 4 and cannot encode AFBC anyway, so `PAN_MESA_DEBUG=noafbc` costs us
   nothing.
2. **Composition:** stock HWC hands up to **two client layers + the FB target**
   to DECON's three windows; a layer is GPU-composited only when it fails an
   overlay test (format/scale/rotation/bandwidth/window exhaustion) or when
   SurfaceFlinger marks it `HWC_SKIP_LAYER`. Static screens skip composition
   entirely (`skipStaticLayers`). Our KWin disables both direct scanout and
   overlays; that is the largest structural gap.
3. **kbase:** stock does **no per-frame data cache maintenance**; it gets that
   by allocating UI buffers non-cached (ION `flags=0`). Our gated sync mode has
   already recovered most of that (11.9 → 69.7 fps in `session5`); the remaining
   kernel-side costs are the per-submit O(all BOs) walk and wait/queue
   behaviour, not cache ops.
4. **DVFS:** stock runs `interactive` over 8 OPPs (160–800 MHz), 100 ms
   sampling, instant 420 MHz "highspeed" at load > 95. Ours is
   `simple_ondemand` on the same OPP ladder; it must be verified live because
   the GPU is not saturated (median job 0.28 ms, ~14.5 % duty) and a low pinned
   clock inflates the job tail.
5. **EGL:** with a client that asks for `EGL_PLATFORM_WAYLAND`, only two things
   produce `llvmpipe`: `LIBGL_ALWAYS_SOFTWARE=1` (or another `ForceSoftware`
   setting), or **Mesa's silent software retry** after Wayland DRM
   initialization fails (`eglapi.c:704-719`). `MESA_LOADER_DRIVER_OVERRIDE`
   cannot fix the latter because the failure happens before a driver is loaded.
   Diagnose the client environment then the Wayland dmabuf-feedback device
   before changing anything else.

---

## 1. Gralloc / buffer formats (Q1)

### 1.1 What the stock allocator does

Binary: `/system/lib/hw/gralloc.exynos5.so` (26,576 B, sha256 `9a822343…`,
ELF32/Thumb). Decoded previously in `gpu31-stock-coherency.md` §2; the parts
relevant to formats are reproduced here with offsets.

* Heap: `_select_heap(usage)` at **0x138c** returns the ION **system heap (0)**
  for normal buffers, the EXYNOS contig heap only for protected/private-video
  usage.
* Flags: the normal path passes `flags = 0` to `ion_alloc_fd`
  (`0x14d6-0x1626`). `ION_FLAG_CACHED|ION_FLAG_CACHED_NEEDS_SYNC` (3) is used
  only when `(usage & 0xf) == 3` (the SW-read predicate). With `flags=0`, ION
  installs a write-combine (`MT_NORMAL_NC`) user mapping
  (`ion.c:1405-1421`); there are no CPU cache lines to maintain anywhere in the
  steady-state UI path (`gpu31-stock-coherency.md` §1/§5).
* Scanout: DECON's framebuffer is `ion_alloc(…, EXYNOS_ION_HEAP_SYSTEM_MASK, 0)`
  in the display driver (`decon_core.c:3091-3092`), i.e. non-cached, not
  gralloc.
* **No tiling and no DRM format modifiers exist in this stack** (Android 6
  gralloc0 HAL; HWC consumes `private_handle_t` pitch/vstride, not modifiers).

### 1.2 AFBC: compiled in, shipped off

`check_for_compression(w, h, format, usage)` — **gralloc.exynos5.so 0x12b8 …
0x1332**, Thumb:

```
property_get("ddk.set.afbc", buf, "0")      ; 0x12dc, default string @0x449d
if (atoi(buf) == 0) return 0;               ; 0x12f8
if (format < 1 || format > 5) {             ; RGBA/RGBX/RGB/RGB565/BGRA
    if (format != 0x32315659) return 0;     ; or HAL_PIXEL_FORMAT_YV12
}
if ((w & 0xf) != 0) return 0;               ; width multiple of 16
if (w <= 0x90 || h <= 0x90) return 0;       ; > 144 x 144
if ((usage & 0xf) == 3) return 0;           ; SW-read buffers stay uncompressed
if (usage & 0x10000) return 0;              ; HW_VIDEO_ENCODER excluded
return (usage & 0x1b00) != 0;               ; TEXTURE|RENDER|COMPOSER|FB
```

* The property name is at **file offset 0x4490** (`ddk.set.afbc`), the default
  **`"0"` at 0x449d** — so with no `setprop`, compression is **disabled**.
* Nothing in the ROM sets it: `system.ext4` init scripts/ramdisk contain no
  `ddk.set.afbc`, and `build.prop` only carries `debug.hwc.otf=1` and
  `debug.hwc.winupdate=1`.
* When enabled, the allocator adds the AFBC header/body to the size
  (`0x15ac-0x15d4`) and the handle carries a compression bit. HWC reads it via
  `isCompressed(layer)` — **libhwcutils.so 0x422a**: validate the
  `private_handle_t` (magic `12`/`0x3141592`, fds+ints `0x25`), then return
  `handle->field_0x94 & 1`. `libdisplay.so` stores that bit in its per-layer
  info (`0x7dca-0x7dce`) and the overlay/window config path uses it.
* **T720 cannot produce AFBC.** Mesa's `pan_query_afbc()` requires
  `pan_arch(gpu_id) >= 5` (`src/panfrost/lib/pan_props.c:93-98`); `0x720` maps
  to arch 4 (`src/panfrost/model/pan_model.h:110-126`). Our kernel exposes
  `AFBC_FEATURES` at 0x4C (`panfrost7580_main.c:473,514`) but that does not
  change the arch gate. `PAN_MESA_DEBUG=noafbc` (`pan_screen.c:1053-1054`) only
  clears an already-false flag and removes modifiers that were never offered.

**Answer to “what are we leaving on the table with noafbc”: nothing on this
GPU.** The stock answer is the same: linear UI buffers. The win stock gets is
not a format, it is that its UI buffers are *device-only* (no CPU alias) and
that composition is done by the display controller.

### 1.3 Which layers get what

SurfaceFlinger marks every layer `HWC_FRAMEBUFFER` and the last one
`HWC_FRAMEBUFFER_TARGET` (`aosp/HWComposer.txt:582-599`), calls `prepare()`,
forces any `HWC_SKIP_LAYER` back to `HWC_FRAMEBUFFER` and counts overlay vs FB
layers (`:688-723`). HWC then marks the layers it can display itself as
`HWC_OVERLAY`; everything else is composed by GLES into the FB target. On this
board the DECON exposes **3 windows** (`max_win = <3>`, `exynos7580.dtsi:1145`;
our `decon-kms-plane.md` §1), so at most **two client layers** can be overlays
plus the FB target (cursor/protected/video consume the same pool).

---

## 2. hwcomposer.exynos5 composition strategy (Q2)

### 2.1 The binary split

`hwcomposer.exynos5.so` is only the HAL shim (30,336 B): `exynos5_prepare`
(0x3471) / `exynos5_set` (0x26a5) dispatch to the `ExynosDisplay` objects; the
composition policy and DECON window programming live in
`/system/lib/libdisplay.so` (79,464 B) — the same split documented in
`gpu-rereport`/`gpu-libhybris`. Exported policy symbols (with sizes from
`.dynsym`) are:

| symbol | addr | role |
|---|---|---|
| `ExynosDisplay::determineSupportedOverlays` | 0x7d59 | decides OVERLAY vs FRAMEBUFFER per layer |
| `ExynosDisplay::isOverlaySupported` | 0x90fd | per-layer capability test |
| `ExynosDisplay::determineBandwidthSupport` | 0x8291 / primary 0xc7e9 | bandwidth retry loop |
| `ExynosDisplay::skipStaticLayers` | 0xaf39 | static-screen fast path |
| `ExynosDisplay::handleWindowUpdate` | 0xa555 | partial window update |
| `ExynosDisplay::preAssignFbTarget` | 0x634d | FB target → a window |
| `ExynosDisplay::configureOverlay` | 0x7049 | `decon_win_config` fill |
| `ExynosDisplay::set` | 0x602d | per-frame entry |
| `ExynosPrimaryDisplay::assignWindows` | 0xd443 | YUV/VPP window special cases |

Evidence that this is the flow:

* `determineSupportedOverlays` iterates `contents->numHwLayers`
  (`0x7db2-0x7db8`), special-cases `HWC_BACKGROUND`/`HWC_FRAMEBUFFER_TARGET`
  (`0x7dd2-0x7e44`), calls `isCompressed()` per layer (`0x7dca`), and writes the
  resulting composition type into the layer-info (`0x7e40/0x7e56`).
* Log strings in `.rodata` make the decision visible:
  `"[%s] layer %u: overlay supported"` (0xfee5),
  `"…overlay is not supported, dynamic_recomp_mode(%d), CompModeSwitch(%d)"`
  (0xff07), `"determineBandwidthSupport:: retry(%d), mAllowedOverlays(%d),
  windows_left(%d), win_idx(%d)"` (0x10050),
  `"[SKIP_STATIC_LAYER_COMP] layer.handle: 0x%p, acquireFenceFd: %d"`
  (0xfc65), `"WIN_CONFIG is skipped, but mLastRetireFenceFd is not valid"`
  (0xf8af).
* `hwcomposer.exynos5.so` exports `debug.hwc.force_gpu`; it is read in
  `exynos5_open` via `property_get("debug.hwc.force_gpu", buf, "0")`
  (**0x2de8-0x2dfa**, name @0x5c16, default `"0"` @0x5c2a), stored at
  `hwc_device+0xac`, and `ExynosDisplay::set` copies it to `this+0xdc`
  (`0x61c6-0x61dc`), which `determineSupportedOverlays` consults (`0x7e04`).
  So stock, too, has a “force GPU composition” debug knob; it defaults off.

### 2.2 When GPU composition is triggered

From `isOverlaySupported`/`determineYuvOverlay`/`determineBandwidthSupport`
string set and control flow:

1. **Format not displayable** by the candidate window/IDMA
   (`halFormatToV4L2Format`, `formatRequiresMPP`, `isFormatSupportedByMPP` in
   libhwcutils), or YUV layer not assignable to the VPP (`determineYuvOverlay`:
   `"displayFrame width/height … smaller than vpp minWidth/minHeight"`).
2. **Geometry:** rotation/transform (`isRotated`/`isTransformed`), scaling
   (`isScaled`), fractional source crop (`isSrcCropFloat`), IDMA minimum size
   (`getIDMAMinSize`).
3. **Window exhaustion:** no free DECON window (`mAllowedOverlays`,
   `windows_left`).
4. **Bandwidth:** `determineBandwidthSupport` computes required vs available
   bandwidth and retries with fewer overlays (the log above; primary override
   at 0xc7e9).
5. **Protected/secure or uncompressible** layers (`isCompressed` on the
   compressed path).
6. **SurfaceFlinger says skip** (`HWC_SKIP_LAYER` → FB), per AOSP
   `HWComposer.txt:704-707`.
7. **Static screen:** `skipStaticLayers` can skip the whole DECON update when
   geometry is unchanged and every layer handle/fence matches the last
   committed set (`0xaf50-0xb002`, log 0xfc65). That is the Android equivalent
   of “do nothing when nothing changed”.
8. **Product/debug knob:** `debug.hwc.force_gpu` (above).

Notably, **normal UI never needs GPU composition in stock** as long as the
number of non-FB layers ≤ 2 and the layers are affine, unscaled, non-YUV
surfaces — which is exactly a launcher/status-bar/one-app screen. That is the
60 fps trick on this class of hardware.

### 2.3 What our KWin does instead

Current session (`code/experience/panel-ui/cs48.sh:29-30`):

```
KWIN_USE_OVERLAYS=0
KWIN_DRM_NO_DIRECT_SCANOUT=1
```

Both are per-frame costs stock does not pay:

* `KWIN_DRM_NO_DIRECT_SCANOUT=1` disables KWin's direct-scanout path
  (`kwin-6.8.3/src/backends/drm/drm_egl_layer.cpp:87,90-150`). A fullscreen
  client therefore costs a full 720×1280 GLES composite every frame before
  DECON sees it.
* `KWIN_USE_OVERLAYS=0` overrides `Compositor::m_allowOverlaysEnv`
  (`compositor.cpp:69,910`). Even without it, **KWin 6.8.3's release build
  only recommends overlays on i915/Intel XE** (`drm_output.cpp:361-372`;
  `PROJECT_VERSION_PATCH < 80`), so overlays are effectively off either way.
* KWin expresses stacking order through each plane's `zpos` property
  (`compositor.cpp:555-650`). Our KMS planes expose **no `zpos` and no
  `alpha`** property (M0 backport; `decon-kms-plane.md` §1/§4), so two overlay
  planes both default to zpos 1 and KWin's intended order is not communicated to
  the kernel (DECON orders by window index). That is a real correctness risk for
  overlays, separate from the performance question.

The KMS itself is capable: plane 0 `PRIMARY` + planes 1/2 `OVERLAY`, formats
ARGB8888/XRGB8888/RGB565 (+NV12/NV21 on plane 2), no scaling, window 0 must be
`BLENDING_NONE`, ARGB overlays are `PREMULT` (`decon-kms-plane.md` §2/§3).
Direct scanout of a fullscreen opaque client is actually the *safer* half of the
stock model: it uses plane 0 with `BLENDING_NONE`, where our measured
ARGB→BGRX remap applies (`exynos_drm7580_plane.c:277-284`) and the panel colour
is known-good.

---

## 3. kbase: DVFS, IRQ, submission (Q3)

### 3.1 DVFS

Stock `gpu_exynos7580.c:46-55` (the ROM builds the same `t72x/r7p0` platform
code; `gpu.md` §1) ships an 8-entry table:

| MHz | µV | min_thr | max_thr | down_stay | MIF kHz |
|---|---|---|---|---|---|
| 800 | 1100000 | 99 | 100 | 1 | 825000 |
| 734 | 1100000 | 98 | 99 | 1 | 825000 |
| 668 | 1100000 | 78 | 85 | 1 | 825000 |
| 534 | 1000000 | 78 | 85 | 1 | 728000 |
| 440 | 1000000 | 78 | 85 | 1 | 667000 |
| 350 | 1000000 | 78 | 85 | 1 | 559000 |
| 266 | 900000 | 78 | 85 | 1 | 416000 |
| 160 | 900000 | 10 | 20 | 1 | 416000 |

Attributes (`gpu_exynos7580.c:64-92`): max 800, min 266, **start 266**,
governor **Interactive**, highspeed clock **420 MHz**, highspeed load **95**,
highspeed delay **0** (instant step to 420 when util > 95), thermal ladder
800→734→668→534→440→350→266→160.

Governor (`gpu_dvfs_governor.c:85-155`): on each sample, if util > current
level's `max_threshold` step up one level (or jump to 420 when util > 95 and
delay count reached, which is 0), else step down only after
`down_staycount` consecutive samples below `min_threshold`. Sampling is kbase's
100 ms metrics timer (`mali_kbase_config_defaults.h:165`,
`mali_kbase_pm_metrics.c:95-110`) delivered to the platform handler
(`gpu_dvfs_handler.c:36-75`), which also votes MIF QoS.

Ours: `pf7580_devfreq.h:108-129` uses the same OPP ladder and boot 350 MHz,
`simple_ondemand`, `polling_ms=100`, up-threshold 90 / downdifferential 5
(governor defaults), plus the thermal max clamp. Probe is optional and
non-fatal (`panfrost7580_main.c:813`). Verify it is actually registered:
`/sys/class/devfreq/11400000.mali/` (`cur_freq`, `governor`,
`available_frequencies`, `min_freq`, `max_freq`). The GPU is idle most of the
time (median job 0.28 ms, duty ~14.5 %), so the governor will sit at the floor;
the p95 11.6 ms job tail is the thing to watch — a floor-clocked GPU can turn a
0.3 ms job into 1.5 ms, and any resume/clock ramp adds directly to frame time.

### 3.2 IRQ and submission

* `JOB_IRQ_THROTTLE` (0x1014) is written on every `kbase_job_done`
  (`mali_kbase_jm_hw.c:260-268`) with `irq_throttle_cycles` derived from
  `DEFAULT_IRQ_THROTTLE_TIME_US = 20` (`mali_kbase_config_defaults.h:39`,
  `mali_kbase_js.c:796-803`). It delays *delivery*, not STATUS; 20 µs at
  800 MHz is 16,000 cycles. Our driver never writes it. For lowest latency we
  would want 0; for CPU economy, 20 µs is what stock chose.
* Stock submits one atom per `eglSwapBuffers` (libGLES_mali → `kbase_ioctl`
  JOB_SUBMIT); the kernel job-start sequence is byte-identical to ours
  (`mali-kbase-stock-reference.md` §2/§3). Job chaining is not available on
  t72x, so there is no “batching” trick to copy.
* **Queue depth is not a lever here.** Both drivers program one atom per JM slot
  per submit (`JS_HEAD_NEXT`/`AFFINITY_NEXT`/`CONFIG_NEXT`/`COMMAND_NEXT=START`,
  `mali-kbase-stock-reference.md` §2). kbase arms the *next* atom from the
  job-done IRQ path rather than blocking the submitting thread; our slot path
  refuses a slot whose `COMMAND_NEXT` is non-zero and keeps one in-flight job
  per slot, with `drm_sched` and `df->serial_prev` doing the serialization in
  software. With one job per frame at a 0.28 ms median, adding depth would buy
  nothing; the frame is CPU-bound before the GPU. If pipelines are later
  overlapped, keep the “submit never waits for DONE” property instead of
  widening the queue.
* Per completion stock only does throttle write, `JOB_IRQ_CLEAR`, and reads
  `JOB_IRQ_JS_STATE`; there is no cache maintenance. Our mode-1 gating matches
  this for the normal path (`panfrost7580_gem.c:318-350,490-539`; gated mode is
  set by `cs48.sh:12`). The chain-shadow publish is a kernel cached write and is
  correctly cleaned via `cached_dirty` (`gem.c:510-521`).
* Remaining kernel-side per-submit cost: `p7580_drv_map_file_bos()`
  (`panfrost7580_submit.c:1801-1826,1907`) still takes the file's
  `object_idr` lock, references **every** BO the file owns (up to 256) and
  walks them on every submit, even though `map_bo` is skipped for already
  mapped BOs. That is O(all file BOs) per frame, and the file owns the whole
  Mesa BO cache.
* `WAIT_BO` implements the v5.2 **absolute** timeout contract
  (`panfrost7580_ioctl.c:316-355`); a 0/past stamp becomes a non-blocking poll
  and returns `-ETIMEDOUT` for a busy BO (`gem.c:1656-1671`). The ~10 ms waits
  seen in `session5` are therefore real waits issued by Mesa (BO-cache reuse),
  not a kernel timeout bug; they disappear when the previous frame's fence
  completes quickly.

### 3.3 Our measured state (from `session5`)

| metric | mode 0 | mode 1 |
|---|---|---|
| trivial client | 11.9 fps | **69.7 fps** |
| KWin CPU | 53.6 % | 70.5 % |
| pages synced / 15 s | +19.4 M | +83.2 M skipped |
| errors/timeouts | 0 | 0 |

Live UI with a 720×1280 qmlscene: 86.3 jobIRQs/s, KWin 109.9 % CPU,
plasmashell 0.1 %, 0 GPU errors; GPU duty 14.5 %, median job 0.28 ms, p95
11.63 ms. Conclusion stands: **the frame is KWin-CPU-bound, not GPU-bound**;
the remaining big wins are compositor structure (direct scanout/overlays) and
moving Qt clients off llvmpipe.

---

## 4. EGL device selection: Android vs Mesa Wayland (Q4)

### 4.1 Stock

Android has no Wayland EGL: `libGLES_mali.so` is loaded by Android's EGL
loader for the single `/dev/mali0` device and surfaces are gralloc
`ANativeWindow`s. There is no multi-device selection problem, and
`egl.cfg` is `0 0 mali` (`gpu-re.md` §1).

### 4.2 Our stack: two DRM devices, one render node

* `card0` = our DECON KMS (`exynos`), **no 3D and no render node**.
* `renderD128` = `panfrost` (our `p7580` driver, `panfrost7580_main.c:313`),
  no KMS.
* KWin renders through **GBM on renderD128** (explicit), so it works.
* Clients use `EGL_PLATFORM_WAYLAND_KHR`. Mesa's Wayland platform gets the DRM
  device **only** from the compositor:
  * v4/v5: `zwp_linux_dmabuf_feedback_v1.main_device`;
  * v6: first tranche whose `tranche_flags` has `sampling`
    (`platform_wayland.c:2674-2716`);
  * otherwise legacy `wl_drm` (`:2709-2735`).
  It then opens the **render node** for that `dev_t`
  (`dri2_wl_init_display_dev` → `loader_get_render_node`,
  `src/loader/loader.c:321-338`). If all of that fails,
  `dri2_initialize_wayland_drm()` returns false.
* KWin 6.8.3 advertises dmabuf v6
  (`linuxdmabufv1clientbuffer.cpp:31`), puts the **render device first** in
  its tranches (`eglbackend.cpp:150-165,194-196`), and omits `main_device`
  at v6 (correct per protocol). So on paper a client should resolve
  renderD128.

### 4.3 Why clients still say llvmpipe

`eglInitialize()` has a **silent software retry**:

```c
/* eglapi.c:704-719 */
if (!Driver.Initialize(disp)) {        /* Wayland DRM init failed */
    if (!ForceSoftware) {
        if (!Zink && !GALLIUM_DRIVER) { Zink = EGL_TRUE; retry; }
        if (!success) { ForceSoftware = EGL_TRUE; retry; }  /* -> llvmpipe */
    }
}
```

So `llvmpipe` means one of:

1. **`LIBGL_ALWAYS_SOFTWARE=1` in the client environment** — `ForceSoftware`
   is set before any device work (`eglapi.c:690-692`). The llvmpipe-era package
   `j7elte-gpu-soft` installs `/etc/profile.d/j7elte-softgl.sh` with exactly
   that (`code/gpu31/package/build-install.sh:17`,
   `gpu31-wsi-hw.md` §4), and `cs48.sh` never unsets it. Check the process
   environment first.
2. **Wayland DRM init failed**: no `sampling` tranche, or the `dev_t` KWin
   sent does not resolve to a render node, or KWin advertised no tranches
   (e.g. its EGL backend init did not run/`m_tranches` empty). Then Mesa tries
   Zink (no Vulkan) and lands on swrast. `MESA_LOADER_DRIVER_OVERRIDE=panfrost`
   cannot help: the failure is before `loader_get_driver_for_fd`.
3. Historical only: Mesa 20.3.5 has no dmabuf feedback and requires `wl_drm`
   (`/tmp/mesa203ref/.../platform_wayland.c:2106-2112`); KWin 6.8 does not
   advertise `wl_drm`, so that stack can only fall back to llvmpipe. Not the
   current system Mesa.

### 4.4 Exact diagnosis (read-only, one session)

```sh
# 0) client environment (the single most likely cause)
tr '\0' '\n' < /proc/$(pidof plasmashell)/environ | \
  grep -E 'LIBGL|GALLIUM|MESA|EGL_PLATFORM|PAN_MESA';   # want no LIBGL_ALWAYS_SOFTWARE

# 1) renderer, per platform (with WAYLAND_DISPLAY/XDG_RUNTIME_DIR set)
eglinfo -B -p wayland | grep -E 'renderer|device';      # currently: llvmpipe
eglinfo -B -p gbm     | grep -E 'renderer|device';      # expect: Mali T720

# 2) what KWin actually advertises: feedback device bytes vs the render node
stat -c '%t:%T %n' /dev/dri/renderD128 /dev/dri/card0
WAYLAND_DEBUG=1 eglinfo -B -p wayland 2>&1 | \
  grep -E 'zwp_linux_dmabuf_v1|dmabuf_feedback|tranche_(target_device|flags)|main_device'
# dev_t for renderD128 (major 226, minor 128) = 0x0000e280 ->
# array bytes 80 e2 00 00 00 00 00 00. card0 is (226,0) -> 0x0000e200.

# 3) Mesa's own reason
EGL_LOG_LEVEL=debug LIBGL_DEBUG=verbose WAYLAND_DISPLAY=wayland-0 \
  eglinfo -B -p wayland 2>&1 | head -40
# look for "Found 'LIBGL_ALWAYS_SOFTWARE' set", "wayland-egl: could not open",
# "failed to get device name", or the Zink->swrast retry.

# 4) KWin side
grep -E 'OpenGL renderer|render device|dmabuf|Could not initialize egl' \
  /data/clean-kwin.log
```

Interpretation: if (2) shows the panfrost `dev_t` and (0) is clean but (1)
still says llvmpipe, the failure is after device selection and the debug log
will name it; if (2) shows `e2 00` (card0) or no tranche at all, KWin's
feedback is the bug and clients provably cannot reach panfrost.

---

## 5. Ranked changes for our stack

Impact estimates are qualitative unless a measured number is quoted; the frame
is currently KWin-CPU-bound, so CPU savings dominate. “Risk” is the chance of
visual breakage/regression, not implementation effort.

| # | Change | Exact knob / patch | Expected effect | Risk | Verify |
|---|---|---|---|---|---|
| 1 | **Put Qt clients back on Panfrost** | First remove `LIBGL_ALWAYS_SOFTWARE` from the session env (unset in `cs48.sh`; retire/neutralise `j7elte-gpu-soft` profile), then fix KWin dmabuf feedback per §4.4 if needed. | Removes 1–3 llvmpipe worker threads per client; QML scene building moves to the GPU. This is the only change that attacks the “all Qt Quick clients” CPU load. | Medium: Panfrost client GL path untested for Qt Quick; visual/correctness bugs. Keep a `QT_QUICK_BACKEND=software` fallback per app. | `eglinfo -p wayland` says Mali; `qmlscene6` animation with KWin CPU measured via `pidstat -p $(pidof kwin_wayland)`; screenshot A/B. |
| 2 | **Enable direct scanout** | Remove `KWIN_DRM_NO_DIRECT_SCANOUT=1` from `cs48.sh`; keep `KWIN_DRM_USE_MODIFIERS=0`. | When a single fullscreen surface covers the output, KWin skips its full-screen GL pass and hands the client buffer to plane 0. Removes one 720×1280 composite/frame (CPU command submission + GPU fill) in exactly the app/game case where 60 fps matters. | Medium-high: KMS dmabuf import/`fb_create` is the known “missing proof” rows 16-17 (`kwin-bringup-plan.md`) and KWin will black-screen on commit failure. Gate on `modetest`/`kmscube` import first, keep env rollback. | Fullscreen qmlscene; `dmesg` DECON commit errors; KWin CPU/fps with/without; plane-0 `FB_ID` changes with no new composite. |
| 3 | **Enable overlays safely** | (a) Add a `zpos` property to `exynos_drm7580_plane.c` (value = plane index, immutable range or range 0..2) because KWin assigns stacking via zpos (`compositor.cpp:555-650`) and we expose none; (b) then `KWIN_USE_OVERLAYS=1`. | Up to 2 client layers bypass GPU composition (stock parity), less GPU fill and fewer GL draws for windowed UI; primary still handles wallpaper/exposed regions. | High until (a): without zpos, two overlays both report zpos 1 and stack by DECON window index, which can invert window order. ARGB `PREMULT` overlay colour mapping has not been measured (the measured ARGB→BGRX fix is gated on `BLENDING_NONE`, `plane.c:272-284`). | `KWIN_USE_OVERLAYS=1` with two overlapping windows; photo/colour test; KWin atomic TEST_ONLY failures in log; `modetest -p` shows zpos. |
| 4 | **Stop paying O(all BOs) per submit** | `p7580_drv_map_file_bos`: add `bo->mapped` (set in `p7580_drv_map_bo`, clear in `p7580_gem_gpu_unmap`) and only walk `object_idr` when a BO was created/imported since the last submit (per-file dirty flag). | Removes the 256× ref/unref + list walk per frame (~5–10 ms/submit was the estimate in `gpu31-stock-coherency.md` §6 #3); direct KWin submit-thread CPU. | Low: same state the list already encodes; keep the slow path for the dirty case. | `PANFROST_SUBMIT` strace timing before/after; fps. |
| 5 | **Verify/fix GPU clock floor** | Read `/sys/class/devfreq/11400000.mali/{cur_freq,governor,available_frequencies}`. If present, test `echo 420000000 > …/min_freq` during UI (and optionally `performance` for a measurement run). If absent, `pf7580_dvfs_init` failed at probe. | Cuts the low-clock job-time inflation and any ramp latency; stock boosts to 420 MHz instantly at high load. GPU tail (p95 11.6 ms) is the target. | Low; higher idle power. | job-duration histogram (`session5` trace) and fps with min 160 vs 420 MHz. |
| 6 | **Allow triple buffering** | Remove `KWIN_DRM_DISABLE_TRIPLE_BUFFERING=1` if RAM allows (stock SF uses 3 buffers). | Avoids KWin waiting for a buffer at vsync when a frame misses; smoother pacing under the 11 ms tail. | Medium: +1 scanout buffer (~3.7 MB at 720×1280×4) on a 1.37 GiB device with plasmashell ~370 MB; OOM risk. | `free -m`, KWin frame-time histogram, no OOM in dmesg. |
| 7 | **WAIT_BO/BO-cache stall test** | `PAN_MESA_DEBUG=nocache` (A/B) and check whether the ~10 ms waits disappear; if so, tune BO-cache reuse (e.g. `panfrost_bo_cache_fetch` `dontwait`) rather than the kernel. | If cache reuse is the 3×10 ms/frame stall, this recovers most of a frame; if not, no change. | Low (nocache costs allocation churn; measurement only). | strace `PANFROST_WAIT_BO` count/duration with/without. |
| 8 | **IRQ throttle parity** | Optional: write `JOB_IRQ_THROTTLE=0` in `p7580_job_dev_rearm()` for latency, or stock's 20 µs for CPU. | Small; only matters if multiple jobs complete close together. | None. | IRQ rate/fps. |
| 9 | **Do not chase AFBC/tiling** | Keep `PAN_MESA_DEBUG=noafbc` or drop it; either is fine. | 0 on T720 (arch 4). | None. | `eglinfo` shows same modifiers. |

Ordering rationale: #1 and #2 remove whole-frame CPU/GPU work; #3 is the
remaining stock-parity composition win but needs a KMS property first; #4–#8
are per-frame overhead trims. #9 is explicitly a non-goal.

### 5.1 What stock does that we should **not** copy

* Per-atom dma-buf map/unmap + PTE teardown (our resident BO mappings are
  cheaper; `gpu31-stock-coherency.md` §6).
* Per-frame cache maintenance (none in stock; our gated mode already matches).
* `HWC_SKIP_LAYER`-driven whole-screen skip: KWin's damage tracking/buffer age
  already idles the render loop on static content, and a video-mode DECON keeps
  scanning the same buffer without CPU help.

### 5.2 Exact test commands (device, read-only unless noted)

All device commands go through the existing lock, e.g.
`flock /tmp/gpsdev.lock -c 'SSH_ASKPASS=/tmp/ap.sh SSH_ASKPASS_REQUIRE=force ssh user@172.16.42.1 "…"'`.
The session env is exported by `cs48.sh`; source it or copy the variables.

```sh
# --- lever 1: client renderer ---------------------------------------------
tr '\0' '\n' < /proc/$(pidof plasmashell)/environ | grep -E 'LIBGL|GALLIUM|MESA|EGL_PLATFORM|PAN_'
eglinfo -B -p wayland | grep -E 'renderer|device'
WAYLAND_DEBUG=1 eglinfo -B -p wayland 2>&1 | grep -E 'dmabuf|tranche|main_device'
EGL_LOG_LEVEL=debug LIBGL_DEBUG=verbose eglinfo -B -p wayland 2>&1 | head -40
stat -c '%t:%T %n' /dev/dri/renderD128 /dev/dri/card0

# --- lever 2/3: direct scanout + overlays ----------------------------------
modetest -p | sed -n '/plane/,/^$/p'          # zpos/alpha absent today; 3 planes
grep -E 'OpenGL renderer|dmabuf|plane|direct' /data/clean-kwin.log
# A/B: with KWIN_DRM_NO_DIRECT_SCANOUT unset and only one fullscreen qmlscene:
pidstat -p $(pidof kwin_wayland) 1 10
# then KWIN_USE_OVERLAYS=1 with two overlapping qmlscene windows; photo/colour
# test (the ARGB PREMULT overlay path is unmeasured on this panel)

# --- lever 4/7: submit + wait cost -----------------------------------------
strace -f -T -e trace=ioctl -p $(pidof kwin_wayland) 2>&1 | \
  grep -E 'PANFROST_(SUBMIT|WAIT_BO)' | head -40
cat /sys/kernel/debug/p7580/sync_stats; cat /sys/kernel/debug/p7580/sync_mode
# PAN_MESA_DEBUG=nocache A/B for BO-cache reuse stalls

# --- lever 5: DVFS ----------------------------------------------------------
ls /sys/class/devfreq/; cat /sys/class/devfreq/*/cur_freq \
  /sys/class/devfreq/*/governor /sys/class/devfreq/*/available_frequencies
echo 420000000 > /sys/class/devfreq/*/min_freq      # test only; restore after

# --- lever 6: triple buffering ---------------------------------------------
free -m; grep -i 'oom\|out of memory' /data/clean-kwin.log /data/clean-pshell.log
```

Metric for every A/B: `pidstat -p $(pidof kwin_wayland) 1 10`, the job-duration
histogram from the sync-gating trace, and frame rate of the same client
(`/tmp/measure.sh anim 20`). Do one lever at a time; keep
`/sys/kernel/debug/p7580/sync_mode` at 1 and `debugfs` stats as the kernel-side
control.

---

## 6. Evidence index

**Stock binaries (offsets are file offsets; Thumb unless stated)**

* `gralloc.exynos5.so`: `check_for_compression` 0x12b8–0x1332; `ddk.set.afbc`
  @0x4490, default `"0"` @0x449d; `YV12` literal @0x1338; thresholds at
  0x1300-0x131e; `gralloc_select_format` 0x1348; AFBC size math 0x15a8-0x15d4.
* `libdisplay.so`: symbols and addresses in §2.1; `force_gpu` copy 0x61c6;
  `debug.hwc.winupdate` property read 0xa594-0xa5ba.
* `libhwcutils.so`: `isCompressed` 0x422a (handle validate at 0x3c88).
* `hwcomposer.exynos5.so`: `debug.hwc.force_gpu` property_get 0x2de8-0x2dfa.
* `build.prop`: `debug.hwc.otf=1`, `debug.hwc.winupdate=1`; no `ddk.set.afbc`.

**Stock kernel / source (read-only tree)**

* `gpu_exynos7580.c:46-92` (OPP table + interactive attributes),
  `gpu_dvfs_governor.c:85-155`, `gpu_dvfs_handler.c:36-75`,
  `mali_kbase_config_defaults.h:39,165`, `mali_kbase_pm_metrics.c:95-110`,
  `mali_kbase_jm_hw.c:260-268`, `mali_kbase_js.c:796-803`.
* `exynos7580.dtsi:1145` `max_win = <3>` (via `decon-kms-plane.md` §1).
* AOSP `aosp/HWComposer.txt:582-599,688-723` (FB target/overlay counting,
  `HWC_SKIP_LAYER`).

**Our kernel (`scratch-k94`)**

* `panfrost7580_gem.c:318-350` (gated predicates/completion),
  `:490-539` (submit leg, `cached_dirty` clean + WC `wmb`);
  `panfrost7580_job.c:842` (irq-enter), `:959,1255` (pre-signal sync);
  `panfrost7580_submit.c:1801-1826,1907,1933` (per-submit file walk/sync);
  `panfrost7580_ioctl.c:316-355` (WAIT_BO absolute timeout),
  `panfrost7580_gem.c:1656-1671`;
  `pf7580_devfreq.h:106-129` (OPP + governor), `panfrost7580_main.c:813`;
  `panfrost7580_main.c:313` (DRM name `panfrost`), `:473,514` (AFBC_FEATURES);
  `exynos7580/exynos_drm7580_plane.c:71-106,277-284` (plane formats + measured
  ARGB→BGRX remap).

**KWin 6.8.3 (upstream tag; line numbers from that tree)**

* `src/compositor.cpp:69,910` (`KWIN_USE_OVERLAYS`), `:555-650` (zpos
  assignment).
* `src/backends/drm/drm_output.cpp:112-118` (async/non-primary),
  `:361-372` (overlay recommendation Intel-only), `:779-835` (shadow buffer),
  `:903-906`.
* `src/backends/drm/drm_egl_layer.cpp:87,90-150` (`KWIN_DRM_NO_DIRECT_SCANOUT`
  + direct-scanout checks).
* `src/backends/drm/drm_egl_backend.cpp:54` (`initWayland`),
  `src/opengl/eglbackend.cpp:97-196` (tranches, render device first).
* `src/wayland/linuxdmabufv1clientbuffer.cpp:31` (v6), feedback send/main
  device rules; `src/core/gpumanager.cpp:79-99,214-251` (udmabuf software
  device, `KWIN_RENDER_NODES`).

**Mesa (local 27.0-devel tree `/home/asdf/mesa-g31`, matches the shipped
feedback-era code; 20.3.5 referenced from `/tmp/mesa203ref`)**

* `src/egl/main/eglapi.c:690-719` (ForceSoftware + Zink→swrast retry).
* `src/egl/drivers/dri2/platform_wayland.c:2674-2716,2732-2850,3382-3388`
  (feedback→device, `wl_drm` fallback, platform entry).
* `src/loader/loader.c:321-338` (`dev_t`→render node).
* `src/panfrost/lib/pan_props.c:93-98`, `src/panfrost/model/pan_model.h:110-126`,
  `src/gallium/drivers/panfrost/pan_screen.c:1053-1054` (AFBC gate/`noafbc`).

**Our userspace/session**

* `code/experience/panel-ui/cs48.sh:12-37` (sync mode, overlay/direct-scanout
  env, `PAN_MESA_DEBUG=noafbc`, missing `GALLIUM_DRIVER`).
* `code/gpu31/kms/session/nura-plasma-session:20-38` (modifiers/triple-buffer,
  direct scanout left enabled, `GALLIUM_DRIVER=panfrost`).
* `code/gpu31/package/build-install.sh:17` (`LIBGL_ALWAYS_SOFTWARE=1`
  profile), `code/gpu31/mesa/wsi-knobs.sh:10-12`.
* `decon-kms-plane.md` §1-4 (3 planes, no zpos/alpha, no scaling, formats).
