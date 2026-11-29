# Qt/Wayland clients fall back to llvmpipe — root cause and fix

Date: 2026-11-29. Device: Galaxy J7 (j7elte), kernel 3.10.108, Mesa 26.3.0, Qt 6.12,
KWin 6.8.3 on Wayland. Observed: KWin renders with Mali-T720 MC2 (Panfrost), but every
Qt Quick client (plasmashell, qmlscene) reports `OpenGL RENDERER: llvmpipe` and spawns
`llvmpipe-*` threads; plasmashell frame swap was 244–1128 ms.

## Root cause (evidence-backed)

1. KWin's `zwp_linux_dmabuf_v1` v6 feedback has **no `main_device` event** and lists
   `target_device=226:0` (`/dev/dri/card0`, KMS/exynos, primary node only) first, then
   `226:128` (`renderD128`, Panfrost, render node). Captured with a feedback dumper
   (`/tmp/fbdump`): 3 tranches at 226:0, then 3 at 226:128, all `flags=0x2` (SAMPLING).
2. KWin picks the KMS-fallback RenderDevice for the dmabuf tranche because
   `GpuManager::findCompatibleRenderDevice()` tests `sameDevice` before “prefer render
   nodes over KMS nodes”; the fallback RenderDevice is `RenderDevice::open("/dev/dri/card0")`
   with `deviceId 226:0` (GBM exynos+kmsro renders Panfrost internally).
3. Mesa 26.3 `src/egl/drivers/dri2/platform_wayland.c:2654-2663`: with no `main_device`,
   it takes the **first** sampling tranche and calls `dri2_wl_init_display_dev()`.
   `loader_get_render_node()` needs `nodes[DRM_NODE_RENDER]`; 226:0 has none, so it returns
   NULL, `fd_render_gpu` stays `-1`, and Mesa never tries the next tranche.
4. `dri2_initialize_wayland_drm()` then fails (no fd; KWin has no `wl_drm`), and
   `eglapi.c:eglInitialize()` retries zink and finally sets `ForceSoftware=TRUE` →
   `dri2_initialize_wayland_swrast()` → `swrast` → llvmpipe over `wl_shm`.
5. `strace -f -e openat,ioctl eglinfo -p wayland`: only `/dev/dri` directory scans, never
   an `open()` of card0/renderD128 — confirming no fd, not a driver/ioctl rejection.
6. Same boot: `eglinfo -p wayland` = llvmpipe, `eglinfo -B` Device #0 = Mali-T720 MC2
   (Panfrost); Surfaceless/GBM work. No env fixes it: `WAYLAND_DRM_DEVICE` does not exist
   in Mesa; `MESA_LOADER_DRIVER_OVERRIDE`/`DRI_PRIME` need the fd that is never opened;
   `EGL_PLATFORM=device`+`EGL_DEVICE_ID=0` gives a non-Wayland display.

## Fix (ranked)

1. **Mesa libEGL patch (recommended)** — `sha` in this dir:
   `0001-egl-wayland-skip-sampling-tranche-without-render-node.patch`.
   In `dri2_initialize_wayland_drm_extensions()`, replace the unconditional `break` with
   `if (dri2_dpy->fd_render_gpu != -1) break;`, so tranches without a render node are
   skipped. `platform_wayland.c` is compiled into `libEGL.so` only; no ABI change.
2. **Zero-build LD_PRELOAD shim** — `devsel-shim.c` substitutes a render-capable device
   for 226:0 at the libdrm boundary, emulating the patch. Intended for Qt clients only
   (not `kwin_wayland`).
3. **KWin-side tranche order** — move “prefer render nodes over KMS nodes” above the
   `sameDevice` test in `GpuManager::findCompatibleRenderDevice()`, or skip tranches whose
   RenderDevice has no DRM render node. Requires rebuilding KWin.

## Deployment notes

- `platform_wayland.c` is in libEGL only; build target:
  `ninja -C build src/egl/libEGL.so.1.0.0`; install over `/usr/lib/libEGL.so.1.0.0`
  (same SONAME), keeping a `.orig` copy.
- Native musl build on the phone is required; host has no arm64 musl cross toolchain.
  Rootfs was ~98% full, so free space first (old `/usr` copy on p20 is shadowed by the
  `/data/usr` bind; logs live on `/data`).
- **Landmine**: `/etc/profile.d/j7elte-softgl.sh` exports `LIBGL_ALWAYS_SOFTWARE=1` for
  login shells. Disable/remove it so login-shell Qt clients are not forced to swrast
  before any device selection. plasmashell from `cs48.sh` is not a login shell, so it
  hit the tranche bug instead.

## Verification

Run on the phone with the compositor alive (`/tmp/finaltest.sh`):

```
A) eglinfo -p wayland                         -> llvmpipe (baseline)
B) LD_PRELOAD=devsel.so eglinfo -p wayland    -> Mali-T720 MC2 (Panfrost)
C) qmlscene 4 s, clean env                    -> RENDERER llvmpipe, no /dev/dri fd
D) qmlscene 4 s + devsel.so                   -> RENDERER Mali-T720 MC2 (Panfrost),
                                                 /dev/dri/renderD128 open, 0 llvmpipe threads
```

D is the end-to-end proof: it exercises client dmabuf export → KWin import/present, the
state after the Mesa patch.

## Consequence for 60 fps

This is a Mesa/KWin integration bug, not UI weight. Any Wayland/EGL client (Plasma,
Phosh, Lomiri, …) goes through the same Mesa Wayland platform and would hit the same
silent software fallback. Fixing it removes the llvmpipe CPU load so the GPU can be fed;
only if the GPU-rendered UI still misses 60 fps should a lighter UI be considered.
