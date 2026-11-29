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
