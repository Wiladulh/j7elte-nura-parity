# OLED burn-in protection on j7elte — status and minimal fix plan

Scope: Super AMOLED panel (SDC `SDC_400003`, ea8061 DDIC) on the current Nura stack:
kernel `3.10.108 #46` (2026-11-28), `exynos-drm7580` KMS + vendor `decon_7580`,
`kwin_wayland 6.8.3 --drm` + `plasmashell 6.8.3`.
Verdict up front: **the feature does not exist on this stack, not even partially.**
What is present is the panel's *luminance* machinery (AID dimming + ACL current limit),
which is bound to the brightness setting, not to time-on-screen; nothing shifts pixels,
nothing dims on idle, nothing ever turns the panel off.

---

## 1. Evidence — current stack (observed unless marked `[INFERRED]`)

### 1.1 Session: no display-policy owner

| Fact | Evidence |
|---|---|
| Compositor started as `kwin_wayland --drm --no-lockscreen --socket wayland-0` | `/proc/<kwin>/cmdline` |
| No `kwinrc`, no per-user KWin config at all | `/root/.config/kwinrc` does not exist |
| **powerdevil daemon not installed** (only its KCMs are) | `ls /usr/lib/*/powerdevil*` -> none; `kcm_mobile_power.so`, `kcm_powerdevilprofilesconfig.so` exist |
| KWin 6.8.3 exposes **no DPMS setter** | `strings /usr/bin/kwin_wayland` -> only `KWin::Workspace::dpmsState()`/`dpmsStateChanged`; DBus `org.kde.KWin /KWin` introspection has no dpms/energy method; DBus names list has no `org.kde.KWin.PowerManagement` |
| 25 effects loaded, none idle/timer driven (`zoom`, `screentransform`, `dimscreen`, …) | `busctl introspect … /Effects` `loadedEffects` / `listOfEffects` |
| `elogind` runs with **no config file**; `IdleHint=false` | `busctl get-property org.freedesktop.login1 … IdleHint` -> `b false`; `/etc/elogind/` absent |
| Only brightness automation = OpenRC `brightnessctl` (restore at boot / save at stop) | `/etc/init.d/brightnessctl`; `/var/lib/brightnessctl/state` = `255` |
| No burn-in/pixel-shift/dim daemon anywhere | `ps aux` (220 procs) — kwin, plasmashell, kioworkers, gettys, network/bt/ril services only |

### 1.2 Panel: luminance chain is live, but nothing drives it

```
# /sys/class/backlight/panel  (device -> ../../../14800000.dsim, DRIVER=exynos-mipi-dsi)
brightness=255  actual_brightness=350  max_brightness=355  bl_power=0  type=raw
# /sys/class/lcd/panel
lcd_type=SDC_400003   adaptive_control=1   power_reduce=1   siop_enable=0
manufacture_date=2016, 8, 15   color_coordinate=2983, 3174
```
`brightness 255 -> actual 350 nit` is exactly `br_tbl[255]`
(`drivers/video/exynos/decon_7580/panels/ea8061_lcd_ctrl.c:489`, table value `350` at
index 255; `256…354` also `350`, index 355 = 500 nit HBM). `power_reduce` is the printer
for `lcd->acl_enable` (`:1234-1262`), so **ACL is on (8 % cutoff, `SEQ_ACL_8 = 0x55,0x01`,
`ea8061_param.h:304`)**; ACL is only skipped when *neither* `ACL_IS_ON(nit)` nor
`adaptive_control` (`ea8061_lcd_ctrl.c:426`, `ACL_IS_ON(nit) = (nit != 350)`,
`ea8061_param.h:39`) — `adaptive_control` defaults to `ACL_STATUS_8P` (`:1142`), so ACL
stays engaged even at max UI brightness.

That is the *entire* mitigation present today: a panel-side current limiter plus
per-index calibrated gamma/ELVSS tables (`br_tbl`, `aid_dimming`/`ea8061_aid_dimming.h`).
It reduces stress for high-APL content, but the same pixels keep the same duty cycle
forever, and there is no time-based component whatsoever.

### 1.3 Nothing turns the panel off / moves it

- `crtc_disable` / `disable_link` never appear in the retained dmesg; `fb0/state` = 0
  (`FBINFO_STATE_RUNNING`). *Caveat (observed):* the ring buffer holds only ~10 s of log
  because `decon_info()` dumps every commit (`dmesg` head `[1318.3]`, 1123 lines), so this
  is weak on its own; the strong argument is the total absence of an owner in §1.1.
- The KMS commit path never disables the pipe: `exynos7580_crtc_disable()` is only reached
  from `drm_atomic_helper` disable paths (`code/gpu31/kms/exynos_drm7580_crtc.c:289-306`),
  and KWin runs with `--no-lockscreen` and no idle action.
- Commits are sparse when content is static: 3 `decon_kms_program:` blocks in ~9 s of log,
  i.e. the compositor does **not** keep producing frames on a static screen (matters for
  any compositor-side shift, see §5).

`[INFERRED]` Consequently the panel scans a static frame indefinitely; on an AMOLED that
is the worst case for differential aging of the status bar/panel chrome.

### 1.4 What a compositor-side shift would have to hook — and cannot

- KWin 6.8 `paintScreen()` takes **const** render state:
  `bool paintScreen(const RenderTarget &, const RenderViewport &, int mask, const Region &deviceRegion, LogicalOutput *)`
  (`/usr/include/kwin/effect/effect.h:712`). `ScreenPaintData` survives only in comments
  (`effect.h:378-397`); the JS effect API (develop.kde.org/docs/plasma/kwin/api) exposes
  `addRepaint()/addRepaintFull()` but **no screen paint data**.
- `WindowPaintData::setXTranslation()` exists, but translating every window individually
  shifts content *inside each window's own clip rect* -> seams at window boundaries.
  KWin therefore has no clean whole-screen offset hook at 6.8.

---

## 2. Evidence — what the stock J7 ROM shipped

Source: `SAMFW.COM_SM-J700M_PCW_J700MUBU2BRC2_fac.zip` ->
`AP_J700MUBU2BRC2_CL13213628_QB17312148_REV00_user_low_ship.tar.md5` -> `system.img`
(sparse, 1 886 944 320 B -> raw ext4, 2 206 203 904 B), plus `boot.img` from the same tar.
Host scratch copies: `/home/asdf/tmp-stock/` (`dump/`, `dump/kernel.bin`, parser `/tmp/arsc.py`).

| Mechanism | Where | Value / symbol |
|---|---|---|
| AOSP ambient-mode display shift, **compiled in** | `/framework/services.jar` -> `com/android/server/policy/BurnInProtectionHelper` (+`$1`), fields `mLastBurnInXOffset`, `mMaxHorizontalBurnInOffset`, `mBurnInRadiusMaxSquared` | class present |
| …**but disabled** | `/framework/framework-res.apk` `resources.arsc` | `config_enableBurnInProtection = false`; `config_burnInProtectionMaxRadius = -1`; Min/Max H/V offsets = `0` (AOSP defaults) |
| Dim before off | `/priv-app/SecSettingsProvider2/SecSettingsProvider2.apk` | `def_dim_screen = true`, `def_screen_off_timeout = 30000` (30 s) |
| Brightness scale | `framework-res.apk` | min 5, max 255, default 140, `config_screenBrightnessDim = 19`, `config_screenBrightnessDark = 1`, doze 1 |
| Doze / dreams | `framework-res.apk` | `config_dozeAfterScreenOff = false`; `config_dreamsSupported = true`, `dreamsEnabledByDefault = false`, `dreamsActivatedOnDockByDefault = true`, `dreamsActivatedOnSleepByDefault = false` |
| Panel-side ACL/dimming + mDNIe | `boot.img` (uncompressed ARM64 `Image`, `kernel_size = 15 987 880`, page 2048) strings | `acl: %d, auto_brightness: %d`, `fail to write acl command.`, `set current by siop level(%d)`, `this panel does not support dimming`, `drivers/video/exynos/decon_7580/panels/mdnie_lite.c`, `failed to allocate mdnie` |

Interpretation: Samsung shipped **no pixel shift at all** on this device — the AOSP
ambient-mode helper is present as dead code (`config_enableBurnInProtection=false`, and it
would only act while dozing anyway, `config_dozeAfterScreenOff=false`). The shipped
protection was **time-based**: dim to index 19 (`≈20 nit`) then panel off at 30 s, on top
of the same panel ACL/AID-dimming tables our kernel already carries. Note `mdnie_lite`
(mDNIe) **is** in the stock kernel but `# CONFIG_EXYNOS_DECON_MDNIE_LITE is not set` in our
`.config`, so that path is absent from Nura as well (it is colour/tone, not a burn-in fix).

### AOSP reference (android-6.0.1_r81)

- `core/res/res/values/config.xml:2244-2261`: *"If true, the display will be shifted around
  in ambient mode."* -> `config_enableBurnInProtection` (default **false**), offsets,
  `config_burnInProtectionMaxRadius`.
- `services/core/java/com/android/server/policy/BurnInProtectionHelper.java`:
  `BURN_IN_SHIFT_STEP = 2`, one-minute `AlarmManager` wakeup,
  `DisplayManagerInternal.setDisplayOffsets(displayId, x, y)`; only active between
  `startBurnInProtection()`/`cancelBurnInProtection()`.
- `PhoneWindowManager.java:1340-1373`: constructs the helper only when the bool is true or
  `persist.debug.force_burn_in` is set.
- SurfaceFlinger (6.0) has **no** burn-in logic; the shift is a display-projection offset
  applied by the framework. There is no `ro.surface_flinger.*` burn-in property in this era.

---

## 3. Root cause

Burn-in protection is a *policy* feature that must sit where time and panel state meet.
On AOSP that was `system_server` (absent here); on Plasma it is **powerdevil**
(dim + DPMS), which is **not installed**; the vendor panel driver only exposes
brightness-bound machinery (AID dimming/ACL) and has no time-based hook. KWin 6.8 removed
the screen-level paint-data hook, so the remaining place to implement a *pixel shift* is
our own DRM/KMS code, which is exactly where we already own the DECON window programming.

---

## 4. Options and trade-offs

| # | Option | Mechanism | Risk | Verdict |
|---|---|---|---|---|
| A | KWin C++ effect plugin | `loadEffect` at runtime; per-window `WindowPaintData::setXTranslation` (no screen hook) | seams between windows; on-device C++ build (gcc/cmake/KWin6 headers **are** present); compositor crash = lost UI | reject: no clean screen offset at 6.8 |
| B | KWin JS effect | JS API has `addRepaint*` only | no screen offset API | reject |
| C | **Kernel DECON window shift** (our KMS shim) | advance a 4-position ±2 px pattern; window shrinks by the offset so the image moves with a 2 px black edge; every commit carries the current offset, plus an idle re-program | driver code, needs new kernel image; 2 px content crop; one vsync wait per shift | **recommended (P1)** |
| D | **Userspace idle dimmer** | daemon: after idle, write `/sys/class/backlight/panel/brightness` 19 then 5; restore on input | none on the display path (same sysfs path `brightnessctl` already uses); must restore user brightness | **recommended (P2), ship first** |
| E | Real DPMS / panel off | KWin has no setter; would need `exynos7580_crtc_disable` -> `decon_kms_disable` -> `dsim s_stream(0)` + panel re-init, none of it exercised under KMS; "panel flashing" still open (`docs/reports/panel-flash-status.md`) | high (panel power sequencing, black screen) | defer; needs its own bring-up |
| F | Panel gamma/ABL changes in DDIC | ACL already present; no further gain beyond D (brightness is already panel gamma) | low but no benefit | reject |

Note on E: `drm_atomic_helper_connector_dpms` is wired
(`code/gpu31/kms/exynos_drm7580_dsi.c:284`) but **nothing calls it**; KWin never sets
CRTC `ACTIVE=false` in this session.

---

## 5. Recommended minimal plan

Two patches, ~180 lines total. **Ship P2 first** (no flash, measurable today), then P1.

### P2 — `burnin-guard` idle dimmer (userspace, no kernel change)

`code/experience/burnin-guard.c` (~120 lines, C, no deps) + OpenRC service
`patches/pmaports/…/j7elte-burnin-guard/{burnin-guard.initd,install}`.

```c
/* policy: measured, reversible, uses the panel's own calibrated dim tables */
#define DIM_AFTER_MS   30000   /* stock ROM: def_screen_off_timeout = 30000 */
#define DARK_AFTER_MS 120000
#define DIM_LEVEL      19      /* stock: config_screenBrightnessDim -> br_tbl[19] = 20 nit */
#define DARK_LEVEL      5      /* br_tbl[5] = 5 nit; level 0 is a no-op in the driver */
#define SYS_BRIGHTNESS "/sys/class/backlight/panel/brightness"

/* idle source: any evdev node that reports EV_KEY or EV_ABS (gpio-keys, touch, prox).
 * poll() on those fds with a 30 s timeout; a readable fd == user activity. */
static int idle_ms;            /* activity resets it */
static int saved = -1;         /* brightness we found on start */

if (idle_ms >= DARK_AFTER_MS && level != DARK_LEVEL)  set_brightness(DARK_LEVEL);
else if (idle_ms >= DIM_AFTER_MS && level != DIM_LEVEL) set_brightness(DIM_LEVEL);
else if (activity && level != saved)                  set_brightness(saved);
```

Rules: read `brightness` on start as the baseline; if an external write changes it while
dimmed, adopt it as the new baseline; restore on `SIGTERM` so the OpenRC `brightnessctl`
save-on-stop never records a dimmed value. Never write `0` (driver skips it:
`ea8061_lcd_ctrl.c:442` `if ((acutal_br == 0) || (real_br == 0)) goto set_br_exit;`).
Do not touch `bl_power` (the ops have no `check_fb`; `bl_power` is ignored).

Why it is the dominant mitigation: at 20 nit then 5 nit the panel is 17x/70x below the
current 350 nit, and OLED aging scales with luminance; this is exactly what the stock ROM
did (dim -> off), minus the panel-off that we cannot do safely yet.

### P1 — DECON pixel shift (kernel, `patches/drm-kms/0202-kms-burnin-shift.patch`)

Hook 1 — offset in the plane gatherer, `code/gpu31/kms/exynos_drm7580_plane.c`
(after `exynos7580_check_rect()` returns at `exynos_drm7580_plane.c:312`, primary window only):

```c
+/*
+ * Burn-in pixel shift.  The DECON window cannot scale, so the shift is
+ * expressed by shrinking the window on the trailing edges: the image moves
+ * dx right / dy down, dx/dy source columns/rows fall off the panel and the
+ * leading edges show the (black) DECON background.  src stays at 0, so no
+ * source-offset alignment or scaling constraint is touched.
+ */
+const struct { u8 dx, dy; } exynos7580_burnin_pattern[] = {
+	{ 0, 0 }, { 2, 0 }, { 2, 2 }, { 0, 2 },
+};
+unsigned int exynos7580_burnin_step;
+
+static void exynos7580_plane_burnin(struct decon_kms_win *win)
+{
+	u32 dx = exynos7580_burnin_pattern[exynos7580_burnin_step].dx;
+	u32 dy = exynos7580_burnin_pattern[exynos7580_burnin_step].dy;
+
+	if (!win->dst.w || !win->dst.h)		/* guarded by check_rect */
+		return;
+	dx = min(dx, win->dst.w - 1);
+	dy = min(dy, win->dst.h - 1);
+	win->dst.x += dx;  win->dst.y += dy;
+	win->dst.w -= dx;  win->dst.h -= dy;	/* right/bottom edge stays on-panel */
+	win->src.w -= dx;  win->src.h -= dy;	/* keeps src.w == dst.w: no scaler */
+}
```
Call site: `if (win_idx == 0 && burnin_shift) exynos7580_plane_burnin(win);`

Hook 2 — advance the pattern, `code/gpu31/kms/decon_kms_api.c` (next to
`decon_kms_commit()`, `:740`):

```c
+static struct delayed_work decon_burnin_work;
+static void decon_burnin_tick(struct work_struct *w)
+{
+	exynos7580_burnin_step = (exynos7580_burnin_step + 1) %
+		ARRAY_SIZE(exynos7580_burnin_pattern);
+	schedule_delayed_work(&decon_burnin_work, msecs_to_jiffies(burnin_period_ms));
+}
```
`INIT_DELAYED_WORK` + `schedule_delayed_work()` in `decon_kms_enable()`,
`cancel_delayed_work_sync()` in `decon_kms_disable()`; module params
`burnin_shift` (bool, default 1) and `burnin_period_ms` (default 60000).

Behaviour and its one limitation (observe before believing): the new offset is picked up by
the **next** DECON program, i.e. by the next KWin commit. On a live Plasma session that is
guaranteed at least by the minute clock, and on any touch; if the session is fully static
for many minutes the shift waits (P2's dimming covers that window). Optional step 3, only
if needed: cache the last `wins[]` in `struct decon_kms_dev` and re-issue
`decon_kms_commit()` from the tick under `decon->output_lock` (same call path as a normal
frame; costs one vsync wait per period).

Existing instrumentation already proves the shift, no new debug needed:
`decon_kms_program: win[0] … dst=2,0 718x1280` and
`decon_kms_regs[after update_regs]: win[0] … VIDOSD_A=00020002 B=…` print on every commit
(`decon_kms_api.c:711-735`).

### Why not touch gamma/LUT for the shift

A CRTC gamma LUT (`gamma_size=256`, per `docs/reports/decon-kms-STATUS.md` int80)
can only scale channels, i.e. dim — which is what P2 already does through the panel's
calibrated AID tables. Shifting requires geometry, hence the window offset above.

---

## 6. Verification

**P2 (no reboot):**
1. `cat /sys/class/backlight/panel/brightness /sys/class/backlight/panel/actual_brightness`
   -> `255 350` at start; after 30 s idle -> `19 20`; after 2 min -> `5 5`; on touch ->
   back to `255 350`.
2. `dmesg | grep -E 'dsim_panel_set_brightness|acl:'` -> `platform : 19, : mapping : 20,
   real : 20, index : …` + `acl: 1, brightness: 19` proves the DSI AID write happened
   (not just the sysfs value).
3. `cat /sys/class/lcd/panel/power_reduce` stays `1` (ACL untouched).
4. Photo evidence with the laptop cam (same rig as `docs/reports/camera-flash` work):
   fixed exposure, crop of a white rectangle; expect ~17x luminance drop from step 1.

**P1 (new kernel image):**
1. `dmesg | grep 'decon_kms_program: win\[0\]'` — `dst=` must cycle
   `0,0 → 2,0 → 2,2 → 0,2` once per `burnin_period_ms`; `VIDOSD_A` must read
   `00000000 → 00000002 → 00020002 → 00020000`.
2. No new `decon` errors: no `left X coordinate not properly aligned`, no
   `win[0] size is abnormal`, no `update timeout`.
3. Liveness: `/proc/interrupts` line `14830000.decon_fb` keeps incrementing; KWin keeps
   flipping (fps unchanged) — no bandwidth change (window is 718x1280, if anything lower).
4. Photo evidence: 2 minutes apart, crop the status-bar clock; expect exactly 2 px
   displacement, and a 2 px black edge on the leading side.
5. `echo 0 > /sys/module/exynos_drm7580/parameters/burnin_shift` (or reboot the old image)
   returns the display to a byte-identical geometry.

---

## 7. Risks

| Risk | Severity | Mitigation |
|---|---|---|
| P1: right/bottom edge out of range if `dst.w` were not shrunk | medium (unverified DECON clip behaviour) | shrink `dst.w/h` and `src.w/h` by the offset so the right/bottom edge stays exactly at 719/1279 (no scaling, no source-offset change) |
| P1: content cropped 2 px at right/bottom, 2 px black at left/top | cosmetic | 2 px only, border area; disable via module param to A/B it |
| P1: extra vsync wait once a minute may cost one frame of pacing (hitch) | low | pattern advance only; optional self-commit reuses the normal commit path |
| P1: shift silently stops on a fully static screen | low (functional gap) | P2 covers it; optional cached-wins re-commit |
| P1: shifted window while KWin believes 0,0 | low — KWin reprograms the whole window on every commit; damage tracking is unaffected | already the case for any driver-side geometry |
| P2: fights the user's brightness | low | baseline read at start; adopt external changes; restore on SIGTERM before `brightnessctl` save |
| P2: dim while watching video / reading | low | 30 s/120 s thresholds; note as a known limitation (no inhibit source without powerdevil) |
| Both: colour | none | no gamma/LUT modification; dimming uses the panel's calibrated per-index tables |

---

## 8. Commands run (host unless noted)

```
unzip -l SAMFW…zip ; tar tvf /tmp/stock/AP_J700MUBU2BRC2_….tar.md5
tar -xOf … system.img | xxd            # sparse magic 0xed26ff3a
simg2img sys.sparse sys.raw ; debugfs -R 'ls -l /priv-app' sys.raw
debugfs -R 'dump /framework/framework-res.apk dump/…' sys.raw   (+ services.jar, SystemUI.apk,
        SecSettingsProvider2.apk, SecSettings2.apk, DeviceTest.apk, build.prop, twframework-res.apk)
python3 /tmp/arsc.py  dump/arsc/resources.arsc                  # resource values (own parser)
python3 /tmp/arsc2.py dump/sp/resources.arsc                    # NEEDLE=<name> filter
LC_ALL=C grep -a -o -E '…burn.?in…' sys.raw                     # found the config_burnIn* names
python3 - <<PY  # boot.img header: kernel_size 15987880, page 2048, "ANDROID!" magic
PY ; LC_ALL=C grep -a -o -E '…(acl|siop|mdnie)…' dump/kernel.bin
# device (read-only, via ssh user@172.16.42.1 + rootshell):
cat /sys/class/backlight/panel/{brightness,actual_brightness,max_brightness,bl_power}
ls /sys/class/lcd/panel/ ; cat …/{lcd_type,adaptive_control,power_reduce,siop_enable,…}
cat /proc/$(pgrep -n kwin_wayland)/cmdline ; strings /usr/bin/kwin_wayland | grep -i dpms
busctl --address=unix:path=/data/plasma-run/bus tree/introspect org.kde.KWin
busctl get-property org.freedesktop.login1 … IdleHint
ps aux ; rc-status ; dmesg | grep -E 'decon_kms_program|decon_kms_regs|crtc_disable'
grep -rn 'paintScreen\|ProjectionMatrix\|ScreenPaintData' /usr/include/kwin
```
No display configuration was changed and no brightness write was made.

## 9. Reproduce / artifacts

- Host scratch: `/home/asdf/tmp-stock/dump/{framework-res.apk, services.jar, SystemUI.apk,
  SecSettingsProvider2.apk, SecSettings2.apk, kernel.bin}`, `…/arsc/resources.arsc`, `…/sp/resources.arsc`.
- Re-run the resource reader: `python3 /tmp/arsc.py <resources.arsc>` (NEEDLE=<substr> with `/tmp/arsc2.py`).
- Kernel sources cited live in the build tree
  `/run/media/asdf/db69437b-…/j7k/android_kernel_samsung_universal7580-2a746c1b…`
  (tree `.config` has `CONFIG_PANEL_EA8061_DYNAMIC=y`, `CONFIG_PANEL_AID_DIMMING=y`,
  `CONFIG_EXYNOS_DECON_LCD_SYSFS=y`, `# CONFIG_EXYNOS_DECON_MDNIE_LITE is not set`).
- KMS side: `code/gpu31/kms/{decon_kms_api.c,exynos_drm7580_plane.c}`, consolidated into
  `code/gpu31/driver/0141-j7elte-kernel-final-2026-11-28.patch` (`decon_kms_api.c` hunk at
  line 28365). Next free patch number: `patches/drm-kms/0202-…` (highest is 0201).
