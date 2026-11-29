# Session 5 state — getting Plasma/panfrost7580 to 60 fps

Updated: 2026-11-29 ~00:40 UTC. Survives compaction.

## Goal
Raise the on-screen frame rate of KWin/Plasma on j7elte from ~13 fps to 60 fps by fixing the
panfrost7580 driver's per-frame CPU cost. Do NOT switch UI; UI weight is not the bottleneck.

## Measurements (live device, kernel #46 / int129, Mesa 26.3.0, KWin GL2)
- 720x720 animated Wayland client: 12.5 fps; 120x120 client: 13.3 fps (size-independent).
- KWin CPU 55% of one core (~42-44 ms/frame); 88% of syscall time in DRM ioctl.
- `PANFROST_SUBMIT` ~47 ms/call (strace, 14 calls / 0.666 s).
- `PANFROST_WAIT_BO` ~10 ms timeout polls, ~3/frame.
- IRQ entry -> fence signal ~74 ms (9 consecutive samples); GPU dispatch -> DONE IRQ ~0.3 ms.
- Kernel threads during animation: kworker/u16:0 111%, kworker/0:2 103%, mmcqd/0 27%.
- Offscreen GPU 720x1280: simple scenes 35-74 fps; heavy 1-23 fps. Composited glmark2: 1-4 fps.
- Conclusion: GPU ~idle; per-frame cost is driver cache maintenance + submit mapping, not UI/GPU.

## Driver hot spots (source: /run/media/asdf/db69437b-ed35-414a-8bd1-bade16b06830/j7k/gpu31/scratch-k94)
- `panfrost7580_submit.c` `p7580_drv_map_file_bos()`: maps every BO the DRM file owns on EVERY submit (up to 256).
- `panfrost7580_submit.c` submit: `p7580_gem_submit_sync(obj)` cleans every bound SHMEM page of every submitted BO on EVERY submit.
- `panfrost7580_job.c` IRQ DONE: `p7580_gem_job_bos_pre_signal_sync()` = clean+invalidate every bound page of every job BO in IRQ context before fence. This is the 74 ms.
- `panfrost7580_job.c` IRQ entry: unconditional `pr_info("p7580_job: irq-enter ...")` every job.
- `panfrost7580_gem.c`: user mmap is WC (`pgprot_writecombine`), so user mappings are non-cacheable.
  Kernel linear alias (kmap) is d-cacheable; pre-signal invalidate was added for the
  "wait returns => data visible" race (docs/reports/gpu31-coherency-race.md) for cached-alias readers.
  BO fields available: `vma_refs` (user VMAs), `vmap_count` (prime vmap pins), `backing`, `cache_attr`.
- `WAIT_BO` returns -ETIMEDOUT on 0-jiffy polls by design; observed ~10 ms waits need re-check after completion is fast.

## Hypothesis
Only BOs that the CPU can touch through a cacheable alias need the submit clean / completion
invalidate. Device-only BOs (render targets, scanout) can skip both. Likely also skip submit
clean for BOs with no live CPU mapping. Expected saving: most of the 74 ms + 47 ms.

## Plan
1. Add debug counters + a runtime mode knob (debugfs) so we can A/B safety/perf without rebuild:
   - `p7580/sync_mode`: 0 = sync all (current), 1 = gate on CPU-accessible BO, 2 = no sync (debug only).
   - `p7580/sync_stats`: per-class pages synced (SHMEM/CMA/imported, vma_refs, vmap_count).
2. Gate `p7580_gem_submit_sync` and `p7580_gem_job_done_sync` on CPU-accessible BO.
3. Rate-limit/remove per-job `irq-enter` pr_info; keep trace budget.
4. Build kernel Image (`CONFIG_DRM_PANFROST7580=y`, so boot image flash required), deploy to p10,
   reboot, rerun anim benchmark; check GPU faults, panel flashing, visual correctness.
5. If still short of 60: reduce `p7580_drv_map_file_bos` walk, fix WAIT_BO, consider uncached
   scanout allocation / Mesa BO cache behavior. Use stock/Android RE results as reference.
6. Target: trivial client + Plasma UI at 60 fps; verify with anim client, glmark, interaction.

## Flash/build notes
- Kernel tree .config: CONFIG_DRM_PANFROST7580=y; build/Image 18,309,384 B (2026-11-28 00:36).
- Display module int129 is a loadable .ko; panfrost7580 is built-in -> kernel flash for driver changes.
- Device: ssh user@172.16.42.1 (password nura; askpass /tmp/ap.sh); root via `rootshell`.
- UI current: cs48.sh session (KWin + supervised plasmashell), module int129, logs at /data/clean-*.log.
- Phone memory tight (1.37 GB): plasmashell 369 MB, KWin 144 MB; logs had grown to 64 MB and caused OOM/black screen.
  Truncated logs + drop_caches restored UI. Disable QT_LOGGING_RULES=*=true in cs48 and rotate logs.

## Safety / rollback
- Boot backup exists: /data/backup-boot-p10.img (docs). Keep current Image copied to /data before flash.
- Do not touch int129 display module unless needed.
- No UI switch, no data wipe. Ask before risky flash if user is actively using the phone.

## Subagents (read-only RE, running)
- StockCoherencyRE: stock ION/gralloc/kbase coherency vs our sync points.
- AndroidBufferRE: AOSP/Samsung buffer lifecycle; which BOs are CPU-mapped vs device-only.
- Prior: VibrationProbe (docs/reports/vibration.md), BurnInProbe (docs/reports/burn-in-oled.md) done.


## Progress 2026-11-29 00:45 UTC
- Kernel patch implemented in scratch-k94 (not yet flashed):
  - `panfrost7580_gem.h`: `cpu_dirty` field; externs `p7580_sync_mode`, page/BO counters.
  - `panfrost7580_gem.c`: `p7580_sync_mode` 0=all/1=gated/2=off; `cpu_dirty=1` on user VMA open;
    submit clean gated on vma_refs|vmap_count|cpu_dirty; completion invalidate gated on
    vmap_count or CACHABLE user mapping; debug readback forces invalidate; stats counters.
  - `panfrost7580_job.c`: irq-enter print now charged to trace budget; debugfs `sync_mode` (0600)
    and `sync_stats` (0400) added.
- Build: `make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- KCFLAGS="-Wno-error" -j$(nproc) Image`
  (gcc 16 emits false-positive -Werror diagnostics in arch/arm64; -Wno-error needed).
- Boot base verified: live p10 == /tmp/boot-int133.img == md5 0e3a67275ff735ca9574acec801320e9;
  kernel bytes md5 bdd02e59eac7feab8e7dd4b6b327fd39 == current build/Image.
- Backups on device: /data/backup-boot-int133.img (current), /data/backup-boot-p10.img (older).
- Flash plan: repack.py /tmp/boot-int133.img <new Image> /tmp/boot-int135.img; scp to /data;
  dd to /dev/mmcblk0p10 bs=512 conv=fsync; readback md5; reboot; verify uname + int129 autostart.
- After boot: set /sys/kernel/debug/p7580/sync_mode=1, rerun anim benchmark, read sync_stats;
  compare 13 fps baseline, check GPU faults/dmesg/visuals. Mode 0 is the default fallback.

## Flash 2026-11-29 00:44 UTC
- New Image built: md5 2d1bc7ea6bd0c5a8adcf641725ffb05a, 18,309,384 B.
- Packed /tmp/boot-int135.img: md5 23774aa7b8d450d2965e6da2ee45b95d (base boot-int133 + new kernel).
- Uploaded /data/boot-int135.img (md5 matches), dd to /dev/mmcblk0p10 ok (8.9 MB/s), readback md5 matches.
- Rebooted at 19:44:26 UTC. Rollback: /data/backup-boot-int133.img (md5 0e3a67275ff735ca9574acec801320e9) or TWRP.
- After boot: verify uname/#47, int129 loads, KWin/plasmashell up; then:
  echo 1 > /sys/kernel/debug/p7580/sync_mode
  cat /sys/kernel/debug/p7580/sync_stats
  run /tmp/measure.sh anim 20 with /tmp/run_client.sh /tmp/anim_small.qml
  check dmesg for p7580_job ERR/TIMEOUT, panel flashing, visual correctness.

## BOOT HANG after int135 (2026-11-29 ~19:45-19:57 UTC)
- Flash verified (readback md5 23774aa7...), rebooted 19:44:26.
- After 10+ min: USB net up, 172.16.42.1 answers ping (0.25 ms), but port 22 refused;
  no adb; screen black. Likely stuck in initramfs (usb0 up, rootfs/sshd never started).
- No remote shell. Recovery requires physical power-cycle, then TWRP if it repeats.
- Rollback image on device: /data/backup-boot-int133.img (md5 0e3a67275ff735ca9574acec801320e9).
  Host copies: /tmp/boot-int133.img, /tmp/boot-p10-live.img.
- New kernel release string is still 3.10.108 (#47) and vermagic matches, so module mismatch is unlikely.
- Pending safety fix from RE: chain-shadow BO (p7580_drv_shadow_write, submit.c:1479) must set
  cpu_dirty=1 before gated submit clean; prime vmap/user mmap are WC, not cached-alias indicators.

## Recovery instructions (2026-11-29 19:55 UTC)
- Phone: kernel initramfs up (ping 172.16.42.1, IPv6 neighbor), but ALL 65535 TCP ports closed;
  no sshd/adb; screen black. Needs physical power-cycle.
- If a power-cycle does not boot: enter TWRP (VolUp+Home+Power), then run
  /home/asdf/Downloads/recover_int133.sh (adb push + dd /dev/block/mmcblk0p10 + verify md5 + reboot).
  Expected boot md5 after restore: 0e3a67275ff735ca9574acec801320e9.
- Do not wipe /data; rollback image is already on the device at /data/backup-boot-int133.img.

## Launcher finding (agent, host analysis)
- Homescreen containment exists: plugin org.kde.plasma.mobile.homescreen.folio (containment 1),
  taskpanel (2), panel (3) in /data/plasma-run/config/plasma-org.kde.plasma.mobileshell-appletsrc.
- Folio defaults are empty: FolioSettings favorites()/pages() -> "{}" (foliosettings.cpp:36-58,
  group [Containments][1][Folio]); pmOS LnF writes capitalised Favourites/Pages (wrong for 6.8.3).
- Fix: write lowercase favorites/pages in [Containments][1][Folio], restart plasmashell once;
  verify with swipe-up + OpenCamo snapshot. Check /usr/share/applications and XDG_MENU_PREFIX=plasma-.
- `mobileshell names: 0` is a false alarm (service is org.kde.plasmashell, path /Mobile).

## int135 booted (2026-11-29 ~20:0x host)
- Phone came up on kernel #47/int135 after the long/initial hang; KWin+plasmashell running, int129 loaded.
- sync knobs present: mode 0, sync_stats counts ~297M pages / 107k BOs since boot.
- New-kernel baseline, anim_small 15 s: 15.1 fps, kwin 56.1% CPU, 226 jobs.
- Delta over 15 s: ~21.8M pages synced / ~9.4k BOs => ~96,500 pages (378 MB) cache-maintained per frame.
  This is the 74 ms completion leg; confirms per-BO page walk dominates.
- IRQ print gating alone moved 13.3 -> 15.1 fps.
- Next: flash corrected build (cached_dirty shadow fix + WC barrier gating) as int136; then A/B mode 0 vs 1.

## int136 flashed, boot hangs again (2026-11-29 20:59-21:25 UTC)
- /data/boot-int136.img + p10 readback md5 8a06a5247e3416c748494af2a7b8d17a; kernel 7c1447f5.
- Reboot 20:59:22. After 26 min: USB net up, ping OK, all TCP closed, screen black (same initramfs
  stage as int135). int135 eventually reached userspace after ~20+ min / user interaction.
- Cannot tell fsck from hang without console. Power-cycle is the next physical step; if it repeats,
  restore /data/backup-boot-int133.img and stop flashing until the boot/rootfs issue is diagnosed.
- Rootfs was 97% full (47 MB free) before this; once up, check EXT4 messages, free space, and remove
  stale artifacts before any further kernel flash.

## Boot-hang diagnosis (TWRP, 2026-11-29 ~21:35 UTC)
- TWRP: root p20 ext4 clean (e2fsck -fn: pmOS_root 499242/538624 blocks, 0.4% non-contig); /data p23 mounts.
- Rootfs is merged-usr: /bin -> usr/bin, /sbin/init -> /bin/busybox; root /usr is the old 1.5G copy,
  /data/usr is 7.6G and is bind-mounted over /sysroot/usr by init_2nd.sh.
- init_2nd.sh binds p23 only if /dev/mmcblk0p23 exists at that moment; if the node is late, the bind is
  silently skipped. Root fs is 98% full (32.6 MB free).
- Known-good int133 restored via TWRP (md5 0e3a6727...) and booted in <1 min -> rootfs/initramfs path OK.
- int136 (new gating kernel) hung pre-userspace; all TCP closed. Rebuilt int137 = same int136 kernel +
  instrumented ramdisk (init_2nd.sh waits up to 20 s for p23, logs each stage to /data/boot-trace.log,
  logs p23 mount/usr bind/pre-switch paths; boot image packed by /home/asdf/Downloads/pack_boot.py).
- Flashed int137 (md5 5ba0edb1e6396e97e666105dc61f6138), reboot 21:43:38. If it hangs, read
  /data/boot-trace.log from TWRP; if it boots, the p23 race was the cause.

## Trace validation and int136 trace boot (2026-11-29 22:30 UTC)
- Traced ramdisk with int133 kernel (int138a) booted in ~45 s; /data/boot-trace.log recorded:
  udev done (p23 present), usb net up, splash, dynparts, hooks, check_keys, hooks-extra,
  before wait_root -> root=/dev/mmcblk0p20 -> root mounted -> p23 mounted -> usr bind ok ->
  pre-switch: init=/sbin/init sbin=/usr/bin/busybox busybox=1. Trace mechanism works.
- Same traced ramdisk + int136 kernel (int138b) does NOT answer ping and shows no sshd
  (USB 18d1:d001 enumerated, device number stable). Different failure point than int136+original
  ramdisk (which had ping). Needs TWRP to read /data/boot-trace.log; if absent, hang is before udev.
- int133 baseline restores reliably; keep it as fallback.

## Gating breakthrough (2026-11-29 22:45 UTC, kernel #48 int138b)
- Traced initramfs reached pre-switch normally; boot now completes (earlier hang was transient/interrupted).
- A/B, anim_small 15 s:
  mode 0: 11.9 fps, kwin 53.6% CPU, sync_stats pages_synced +19.4M
  mode 1: 69.7 fps, kwin 70.5% CPU, pages_skipped +83.2M, 0 ERR/TIMEOUT, KWin+plasmashell alive.
- KWin ScreenShot2 (DBus CaptureScreen DSI-1) works: 720x1280 RGBX8888, 3,686,400 B.
  mode1 screenshot is pixel-identical to mode0 (mean diff 0, bbox None) -> gating does not break readback.
- Notifications are visible on screen (camera photo).
- Next: full-screen 720x1280 animation, glmark, real UI; then bake mode1 default and long soak.

## Touch failure (2026-11-29 ~22:5x UTC, kernel #48)
- Phone was dropped; display works, touch does not.
- TouchProbe: mms_ts bound at i2c 9-0048, /dev/input/event2 (sec_touchscreen) exists,
  IRQ 9 "mms_ts" enabled, fw version reads over I2C; IRQ 9 count frozen at 110 and
  event2 delivered 0 bytes during a 20 s drag -> no events below the input layer.
- Second test: raw Melfas sensor matrix read while user keeps finger pressed; result pending.
- Kernel-vs-drop unresolved: touch was not exercised on #48 before the drop.
- Screenshot path validated in both sync modes (pixel-identical); notifications visible.

## Touch verdict: hardware (2026-11-29)
- Melfas controller I2C-alive: fw/product read OK, 14x24 sensor matrix reads back (2251 B).
- Six raw matrix reads across a confirmed 30 s finger press: sums 906906/906967/906881/906853/906908/906846
  (spread 0.013%), min/max flat -> sensor matrix does not react to touch.
- IRQ 9 mms_ts frozen at 110 (one tick at stop), /dev/input/event2 zero bytes during drag.
- Conclusion: digitizer/sensor path damaged (drop), not kernel/input driver. Display works because the
  panel half of the OGS assembly is intact.
- Next physical action: inspect/reseat the touchscreen FPC connector, check flex for crease/crack;
  if reseat does not restore it, replace the digitizer/display assembly.
- Session script cs48.sh updated: sets sync_mode=1 before KWin, drops QT_LOGGING_RULES=*=true,
  truncates per-session logs (md5 59fa880b17555a3d0915c5cf5725ff91, deployed).

## Repo posting (2026-11-29 ~23:00 UTC)
- Commit 44c77bc pushed to ejrydhfs/j7elte-nura-parity main: 0142 sync-gating patch
  (325 lines, applies after 0141), canonical gem/jobs sources, cs48 perf defaults,
  vibration/burn-in/modem/stock-coherency/session reports. Remote main verified.
- Fork alosslessdev/j7elte-nura-parity was created only as a push fallback; its branch
  gpu31-sync-gating-0142 was deleted. Repo shell remains because the alosslessdev token
  lacks delete_repo scope; needs web delete or a delete_repo-scoped token.
- A PR from the fork is impossible now: main already contains 44c77bc, so GitHub reports
  "No commits between main and the branch". Direct merge is already done.

## Touch correction (2026-11-29 ~23:00 UTC)
- KWin log is decisive: `kwin_libinput: event2 - sec_touchscreen: device is a touch device`,
  then `Could not touch down, there's no window under QPointF(...)` and orphan-move messages.
- So mms_ts delivers ABS_MT/BTN events; KWin discards them because no window is found under
  the touch point. The earlier frozen raw matrix / zero event captures followed TouchProbe's
  side-effecting sysfs reads (device_disable/irq_disable are show handlers that disable the
  controller/IRQ).
- Real issue: window/containment mapping of the Plasma Mobile shell (empty Folio homescreen,
  no fullscreen shell surface), not digitizer/driver.

## Touch resolved (2026-11-29 ~23:05 UTC)
- User confirms touching and DRAGGING A WINDOW works. Touch is functional.
- Driver proof: event2 delivered ABS_MT release (96 B) and IRQ 9 advanced 111->115 after re-enable.
- Earlier negatives: (a) TouchProbe read side-effecting sysfs attrs (device_disable/irq_disable
  actually disable the controller/IRQ), (b) KWin discarded touches with "no window under" while
  plasmashell surfaces were missing/crash-looping (/data/plasma.exit has 8 aborts/kills).
- Root cause was UI surface/containment state, not hardware. No digitizer/connector work needed.
- Remaining UI task: seed Folio favorites/pages so the homescreen/app launcher has content.

## GPU load + stutter attribution (2026-11-29 ~23:15 UTC, mode 1)
- Trace window (paired by seq, 44 jobs, wall 0.405 s, 108.6 jobs/s):
  dispatch->fence avg 1.34 ms, median 0.28 ms, p95 11.63 ms, max 11.65 ms;
  GPU duty ~14.5%; 4/44 jobs >8 ms. IRQ->fence handler now 0.02 ms (was 74 ms).
- Live UI sample 20 s with qmlscene 720x1280 animation: 86.3 jobIRQ/s, KWin 109.9% CPU,
  plasmashell 0.1% CPU, 0 p7580 ERR/TIMEOUT.
- Read: GPU is not saturated on average (median job 0.28 ms), but a tail of ~11.6 ms jobs sits
  at the 16.7 ms frame budget. Stutter is primarily KWin CPU/compositor-bound (>1 core), not GPU.
- Next levers: stop re-mapping every file BO per submit (p7580_drv_map_file_bos), reduce Mesa BO
  churn, consider direct scanout/overlays; fix plasmashell crash-loop/memory pressure.
- Touch: fully working (user dragged a window); root cause was plasmashell surfaces missing plus
  TouchProbe's side-effecting sysfs reads. No hardware work needed.
- Modem: EL3 SMC 0x82000700 sub-0 returns FEED magic so flag stays 0; sub3/4 return 8. Bypass paths:
  fix sub-0 request geometry or write CP_CTRL 0x10460030 directly (needs PMU probe/module).

## UI CPU root cause: Qt clients on llvmpipe (2026-11-29 ~23:25 UTC)
- KWin EGL = Mali-T720 MC2 (Panfrost), but EVERY Qt Quick client is software:
  plasmashell 17900 and qmlscene both show QRhi OpenGL VENDOR Mesa / RENDERER llvmpipe
  (LLVM 23.1.5, 128 bits), maps only libgallium, and spawn 4-8 llvmpipe-* threads.
- plasmashell frame swap measured 244-1128 ms; this is the UI stutter/CPU ceiling.
- eglinfo -B: EGL device #0 = Mali-T720 (Panfrost), device #1 = llvmpipe.
  Mesa Wayland platform picks llvmpipe even with MESA_LOADER_DRIVER_OVERRIDE=panfrost,
  DRI_PRIME=1 (+override). Strings show DRI_PRIME/GALLIUM_DRIVER/MESA_LOADER_DRIVER_OVERRIDE,
  "DRI2: Device isn't of _EGL_DEVICE_DRM type", "vdrm_device_connect failed".
- Launcher agent: plasmashell deadlock was Qt QProcess waitForDeadChild on a KIO tags:// worker
  teardown (kernel 3.10 forkfd pipe path). Mitigation: disable kf6/kio/tags.so and KRunner
  places/recentdocuments; Folio containment is id 4 (not 1); favourites seeded, pages=[[]].
- New agents: StockGPUPerfRE (stock AFBC/HWC/kbase/DVFS techniques) and QtGPURenderRE
  (why Wayland EGL picks llvmpipe; env/config/Mesa patch).
- KWin CPU lever still pending: p7580_drv_map_file_bos maps all file BOs per submit.

## KWin exit root cause: submit -E2BIG (2026-11-29 ~23:20 UTC)
- /data/clean-kwin.log ended with 8x `MESA: error: panfrost_batch_submit failed: 7`; KWin then
  disappeared (no exit message). errno 7 = E2BIG. Driver caps were 64 BOs / 16 in-syncs
  (`P7580_MAX_SUBMIT_BOS`, `P7580_MAX_IN_SYNCS`); Mesa 26/KWin batches exceed 64.
- Fix (patch 0143): caps 128 / 32; also skip p7580_drv_map_bo() for already-resident BOs
  (iova_valid) in the per-submit file-BO walk (CPU reduction).
- Kernel built: Image md5 cd2403c214499dc539a93904d755e363, stack frames 2080/3392 B (<16K).
- Session was restarted with cs48: KWin 28184 + plasmashell 28234, mode 1, launcher favourites
  visible (KWin screenshot): top status panel, homescreen wallpaper, bottom taskpanel with
  settings/keyboard/spectacle/files/terminal icons.

## int139 (caps 128/32 + skip-map) flashed 2026-11-29 23:21 UTC
- Patch 0143 committed/pushed: 05a0da3 (main).
- /tmp/boot-int139.img md5 0aceb5fc2f61872c3f0be9214141b0b5; p10 readback identical.
- After reboot: ping answers, 22/tcp closed (initramfs stage), waiting for userspace.
  Traced ramdisk present; if it hangs, TWRP can read /data/boot-trace.log.
- Expected next: verify kwin log has no `panfrost_batch_submit failed: 7`, KWin stable,
  measure submit CPU / frame rate.

## llvmpipe root cause + fix (2026-11-29 ~23:30 UTC)
- KWin's zwp_linux_dmabuf_v1 v6 feedback has NO main_device and lists
  target_device=226:0 (/dev/dri/card0, KMS-only) first, then 226:128 (renderD128).
- Mesa 26.3 platform_wayland.c:2654-2663 takes the FIRST sampling tranche, calls
  loader_get_render_node(226:0) -> NULL (card0 has primary node only), leaves
  fd_render_gpu=-1, and never tries the next tranche. eglInitialize then retries
  zink and finally ForceSoftware -> wayland swrast -> llvmpipe.
- No env can fix it (WAYLAND_DRM_DEVICE doesn't exist; MESA_LOADER_DRIVER_OVERRIDE,
  DRI_PRIME, EGL_PLATFORM=device need the fd that is never opened). strace showed
  no /dev/dri open by eglinfo -p wayland.
- Fixes: (1) 2-line Mesa libEGL patch: only break when fd_render_gpu != -1
  (/tmp/mesa-26.3-wayland-tranche.patch); (2) zero-build LD_PRELOAD shim
  /tmp/devsel.c that substitutes the render-capable device at the loader boundary;
  (3) KWin-side tranche ordering (needs KWin rebuild, not preferred).
- Landmine: /etc/profile.d/j7elte-softgl.sh exports LIBGL_ALWAYS_SOFTWARE=1 for
  login shells; must be disabled (plasmashell from cs48 is not a login shell, but
  any login-shell Qt client is forced to swrast).
- int139 (caps 128/32 + skip-map, patch 0143 pushed as 05a0da3) flashed; phone is
  in the slow initramfs stage, waiting for sshd to run finaltest.sh.

## Stock GPU perf RE (2026-11-29) — docs/reports/gpu-ui-perf-stock-vs-ours.md
- AFBC is a non-goal on T720: gralloc AFBC default property is 0, and Mesa panfrost
  requires arch>=5 (T720 is arch4). PAN_MESA_DEBUG=noafbc costs nothing.
- Stock HWC uses up to windows-1 (2) client overlays + FB target on 3 DECON windows;
  GPU composition only on unsupported format/rotation/scale/window exhaustion.
  Direct scanout is the safe first win for KWin; overlays need a zpos property and
  ARGB-premult color tests (our plane remap is BLENDING_NONE-gated).
- Stock kbase: interactive DVFS 160-800MHz, one atom/frame, zero per-frame cache
  maintenance (UI BOs noncached). Our mode-1 gating matches; remaining costs are
  O(all file BOs) map walk (now skip-resident in 0143) and WAIT_BO.
- Ranked: 1) fix Qt EGL llvmpipe, 2) unset KWIN_DRM_NO_DIRECT_SCANOUT, 3) zpos+overlays,
  4) map_file_bos O(new), 5) devfreq min 420MHz, 6) triple buffering (RAM risk),
  7) PAN_MESA_DEBUG=nocache A/B.

## Posted to main (2026-11-29 23:33 UTC)
- 05a0da3: kernel 0143 (submit caps 128/32, skip resident-BO remap).
- 457de33: Mesa 26.3 libEGL fix (skip Wayland dmabuf tranches without a render node),
  devsel-shim.c, and docs/reports/gpu-llvmpipe-root-cause.md.
- Phone still in int139 initramfs stage (ping only, 22 closed) after 12+ min; no TWRP/adb.
  Next physical step: TWRP -> Reboot -> System (clean reboot path booted the same traced
  ramdisk in <1 min before). If that fails, restore /data/boot-int133.img.

## E2BIG is the chain cap, not BO count (2026-11-29 ~23:45 UTC)
- Only -E2BIG in submit is `nodes == P7580_CHAIN_MAX_JOBS` (16) in the chain split;
  Mesa 26/KWin chains exceed 16 nodes. Patch 0144 raises it to 64 and rate-limit logs
  the cap hit (nodes/BO/sync) so dmesg identifies the true chain length.
- 0143 caps (BO 128 / sync 32) did not remove the errors; they were a different limit.
- Shim deployed: plasmashell now reports 0 llvmpipe threads (QSGRenderThread only) and
  a renderD128 fd; `/usr/local/lib/nura-devsel.so` preloaded for plasmashell in cs48.
- Still unstable: KWin/plasmashell log `panfrost_batch_submit failed: 7`, plasmashell
  137/134 exits, ~116 MB available after cache drop. Chain cap fix pending flash.

## STATE SNAPSHOT 2026-11-30 00:0x UTC (post-compaction reference)
Device: Galaxy J7 j7elte, kernel 3.10.108 #50 (int140 image), display module int129,
KWin 6.8.3 + Plasma Mobile 6.8.3 on Wayland. SSH user@172.16.42.1 password nura,
root via setuid `rootshell`; askpass /tmp/ap.sh; TWRP adb serial 3300c2b1c58e235b.

Current deployed config (stable fallback):
- cs48.sh: sync_mode=0 (legacy coherent), NO devsel LD_PRELOAD for plasmashell.
  The shim .so remains at /usr/local/lib/nura-devsel.so for isolated qmlscene tests.
- Mode 1 (full gating) gave 69.7 fps small / ~57-60 full-screen BUT produced GPU
  recoveries and "tiler did not idle on power-off" under the real shell, panel
  flashing/black. Treat mode 1 as experimental; mode 3 (submit clean only) is the
  proposed safe fast mode, not implemented yet.
- Frame budget: GPU median job 0.28 ms, p95 11.6 ms, duty ~14.5%; GPU is not the
  bottleneck. CPU was dominated by Qt clients on llvmpipe.

llvmpipe root cause/fix (posted):
- KWin dmabuf v6 feedback: no main_device, first tranche 226:0 (/dev/dri/card0, no
  render node); Mesa 26.3 takes first tranche, loader_get_render_node fails, no retry,
  eglInitialize falls back to ForceSoftware -> llvmpipe.
- Fix: Mesa libEGL 2-line patch (skip tranche when fd_render_gpu == -1) in
  code/userspace/mesa/0001-egl-wayland-skip-sampling-tranche-without-render-node.patch;
  zero-build shim code/userspace/mesa/devsel-shim.c. Prove with
  /tmp/finaltest.sh: B/D -> Mali-T720 MC2, 0 llvmpipe threads, renderD128 fd.
- Landmine removed: /etc/profile.d/j7elte-softgl.sh (LIBGL_ALWAYS_SOFTWARE=1) renamed
  .disabled.
- GPU shell with shim rendered full UI (screenshot) but crashes/recoveries made it
  unstable; hence shim removed from cs48 for now.

Kernel patches (posted, main):
- 44c77bc 0142 sync gating (mode 0/1/2, cpu_dirty/cached_dirty, WC wmb, debugfs).
- 05a0da3 0143 submit caps 64->128 BOs, 16->32 syncs, skip resident BO remap.
- 457de33 Mesa libEGL patch + devsel shim + gpu-llvmpipe-root-cause.md.
- e85ef2f 0144 chain cap 16->64 + rate-limited cap logging.
- Suspicion: chain >16 jobs or mode1 WC barrier still causes GPU hangs/recoveries;
  E2BIG (errno 7) was the chain cap, not BO count. int140 KERR=0 but recoveries and
  "tiler did not idle on power-off, aborting suspend" appear.

Reboot regression:
- Direct `reboot` from Nura hangs pre-userspace (ping/rndis, no sshd); TWRP
  Reboot->System boots the same image in <1 min. User says this worked in int49 days
  and is a post-int49 regression. RebootFix subagent assigned; no result yet.
- Workaround for every kernel cycle: flash from running system, then TWRP reboot.
- Do NOT use direct reboot for testing until fixed.

Build/flash notes:
- Kernel tree: /run/media/asdf/db69437b-ed35-414a-8bd1-bade16b06830/j7k/gpu31/scratch-k94
- Build: make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- KCFLAGS="-Wno-error" -j$(nproc) Image
- Pack: python3 /home/asdf/Downloads/pack_boot.py /tmp/boot-int133.img <Image> /tmp/ramdisk-trace2.img <out>
  (traced ramdisk logs /data/boot-trace.log; clean stock ramdisk is /tmp/ramdisk.img)
- int140: /tmp/boot-int140.img md5 4f6c313d6688a25095a94b34341432b2, p10 readback verified.
- Rollback: /tmp/boot-int133.img md5 0e3a67275ff735ca9574acec801320e9; /data/boot-int133.img.

Open work:
1. Stable GPU shell: decide mode3 vs mode1 and fix GPU recovery/tiler hang before
   re-enabling shim/Mesa fix for plasmashell.
2. Verify launcher app grid and app launch (favourites dock visible; app grid not).
3. Reboot regression fix (RebootFix agent).
4. Modem: EL3 CP power gate identified; PMU probe/next steps need approval.
5. Touch: fully working; earlier failures were plasmashell surfaces + side-effecting
   sysfs reads.

## Rollback to int133 for stability (2026-11-30 ~00:30 UTC)
- int140 (#50, chain cap 64) with mode 0/no shim still produced KWin main-thread hangs:
  ScreenShot2 DBus no-reply, cursor-only black screen, repeated
  "panfrost: tiler did not idle on power-off, aborting suspend". GPU recoveries persist.
- Decision: restore known-good int133 (#46) to get a usable phone; GPU fast-path work
  continues from the posted patches (0142/0143/0144, Mesa libEGL patch/shim) later.
- int133 dd verified: readback md5 0e3a67275ff735ca9574acec801320e9.
- Reboot regression still UNFIXED; RebootFix was killed before output and has been revived.
  Direct reboot still requires TWRP Reboot->System.

## int133 warm boot still has KWin main-thread hang (2026-11-30 ~00:05 UTC)
- int133 restored/rebooted via TWRP; KWin 4206 + plasmashell 4443 alive, p7580 jobs completing
  (~14 IRQ/s), but ScreenShot2 DBus no-reply and log "kwin_wayland_drm: main thread was
  hanging temporarily", framebuffer capture black.
- This persists on the known-good kernel, so it is likely a warm-reset GPU/display/PM state
  or rootfs/session issue, not the 0142-0144 patches. Next: cold boot (power off, battery/
  15 s Power, power on) to reset hardware; then re-verify UI. Do not flash again before that.

## Dark-screen pattern clarified (2026-11-30 ~00:10 UTC)
- User observation: on "going dark", wallpaper + top bar go black while bottom taskpanel icons
  remain drawn but dark (not disappearing). This suggests a dim/blank overlay (KWin dimscreen /
  idle DPMS), not a surface crash. KWin 6.8 loads a `dimscreen` effect; powerdevil is absent, so
  idle dim can trigger autonomously.
- Distinguish from the earlier cursor-only black: that was a real KWin main-thread hang
  (ScreenShot2 no-reply, "kwin_wayland_drm: main thread was hanging temporarily").
- Plan after cold boot: unload/disable `dimscreen` via org.kde.KWin /Effects and kwinrc, watch
  whether dark episodes stop; verify touch wakes if not.

## Reboot bisect result (2026-11-30 ~00:15 UTC)
- `sync; reboot -n -f` (skips init/OpenRC and sync) DID reset the phone: port 22 reopened ~70s later.
  => kernel_restart_prepare / notifiers / device_shutdown are fine; the hang is on the warm-reset
  boot side or in userspace shutdown BEFORE reboot(2).
- However the next boot then wedges: TCP 22 accepts but no SSH banner for 30 s; ping 0.17 ms.
  sshd listener is up, children block (likely filesystem I/O or /usr//data bind state).
- Old-boot rc.log ends at 04:22:19 shutdown; need the NEW boot's /data/rc.log and boot-trace.log.
- RebootFix hypothesis: /usr bind from /data keeps /data rw through shutdown; int49 had /usr on
  root, so this is the post-int49 change; mmc shutdown state may corrupt the next boot's I/O.
- User also confirmed the dark screen is idle power-save: tapping wakes the UI; dimscreen effect is
  NOT loaded, so another idle/DPMS mechanism is responsible (separate from the KWin hang).

## CORRECTION: reboot -n -f did NOT reset (2026-11-30 ~00:20 UTC)
- USB devnum stayed 124 since the 00:05 cold boot; no RNDIS re-enumeration. A real reset would
  re-enumerate. The ssh process that issued `reboot -n -f` never returned (hung inside reboot(2)).
- Port 22 "accepts" because sshd is frozen; no banner. Ping is kernel softirq.
- => hang is inside kernel_restart_prepare(): notifier chain / freeze_processes /
  usermodehelper_disable / device_shutdown. machine_restart not reached.
- RebootFix is building boot-rbdiag.img: writes a breadcrumb to p10 tail page (32MiB-4096)
  before each stage (1 prepare, 2 notifiers, 3 freeze, 4 umh_disable, 5 device_shutdown,
  6 syscore). Flash, boot, normal reboot, power-cycle to TWRP, read:
  dd if=/dev/block/mmcblk0p10 bs=4096 skip=8191 count=1 | hexdump -C
- Phone currently wedged in the -n -f hang; needs power cycle/TWRP.

## Reboot fix candidate ready (2026-11-30 ~00:50 UTC)
- RebootFix complete: no-freeze candidate /home/asdf/Downloads/boot-rbfix-nofreeze.img
  md5 689b501c027e321c6ef4b52b18c4368f (kernel md5 d1181827...); removes Samsung-only
  freeze_processes() from kernel_restart_prepare() in kernel/sys.c.
- Fallback breadcrumb image: boot-rbdiag.img md5 5b54137eba78dab0105408271af97c6d.
- Test: flash no-freeze, boot, run TWO normal reboots; sshd must return both times.
  If hang persists, userspace is unfrozen -> capture /proc/1/stack + D-state tasks.
- Phone still wedged in the old reboot(2); needs power-cycle to TWRP to flash.

## mode3 candidate (clean-on-submit, skip-completion) 2026-11-30 ~01:00 UTC
- mode1 (wmb submit barrier + skip completion) gave GPU recoveries/tiler hangs under the real
  shell. New mode 3 keeps the legacy per-page submit clean (coherence) and only gates the
  completion clean+invalidate (the 74 ms leg). Implemented in gem.c/job.c; debugfs accepts 0..3.
- Being built into a kernel Image now; will post as patch 0145. Test only after the reboot
  regression is fixed (no-freeze candidate boot-rbfix-nofreeze.img, md5 689b501c...).
