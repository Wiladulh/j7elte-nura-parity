# Vibration / haptics on j7elte under Nura (kernel 3.10.108 #46)

Date: 2026-11-28.  Device: live `nura-j7elte`, kernel `3.10.108 #46 SMP PREEMPT Sat Nov 28 00:36:09 EST 2026`
(matches `scratch-k94/vmlinux`, built 2026-11-28 00:36).  Read-only probe except two short pulses
(200 ms and 250 ms, user-confirmed felt) and a 4 s foreground run of `feedbackd` with debug logging.

## Status

| Layer | State |
|---|---|
| Motor + PMIC rail (VDD_MOTOR = S2MPU03 LDO37) | **works** |
| Kernel driver `sec_vib` (legacy `timed_output`) | **works**, built-in (`CONFIG_SEC_VIB=y`) |
| `/sys/class/timed_output/vibrator/enable` | **works** (root write produces vibrate) |
| Input force-feedback (FF) node for the motor | **missing** |
| feedbackd haptic backend | **inactive**: "No vibra capable device found" |
| Plasma Mobile touch haptics (`VibrationManager` → feedbackd) | **dead**, falls back to nothing |

Short version: the hardware and the vendor kernel path are fine; the Nura stack has no
force-feedback device for the motor, and feedbackd (the only haptic consumer in the Plasma
userspace) only speaks evdev FF.  Writing `timed_output` by hand works; nothing in the UI can
reach it.

## Evidence (observed)

### Live device

Commands (over USB SSH, root via `rootshell`):

```
uname -a
ls /sys/class/timed_output; ls /sys/class/leds; ls /sys/class/misc
ls -l /sys/bus/platform/devices | grep -e vib -e motor
for d in /sys/bus/i2c/devices/*; do echo "$d $(cat $d/name)"; done
cat /proc/bus/input/devices; for e in /sys/class/input/event*; do cat $e/device/capabilities/ff; done
cat /proc/device-tree/model; cat /proc/device-tree/sec_vib/sec_vib_pdata/sec_vib,regulator
echo 250 > /sys/class/timed_output/vibrator/enable
dmesg | grep 'VIB\]'
zcat /proc/config.gz        # (absent)
```

Results:

* `/sys/class/timed_output/vibrator/enable` (mode 0644 root) exists; `/sys/class/leds` is empty,
  no `/sys/class/vibrator*`, no haptic misc device.
* Platform device `sec_vib.36` is present; `/proc/device-tree/model` =
  `Samsung J7ELTE revision 00 board based on EXYNOS7580`,
  `.../sec_vib/sec_vib_pdata/sec_vib,regulator` = `VDD_MOTOR`.
* I2C inventory contains **no** haptic IC (`0-001d k2hh`, `0-0048 stk3013`, `0-0060 cm36672p`,
  `2-0071 sm5703-fuelgauge`, `8-0049 sm5703mfd`, `9-0048 mms_ts`, ...).  No `isa1000`, no `max77854`.
* All seven evdev nodes (`meta_event`, `sec_touchkey`, `sec_touchscreen`, `accelerometer_sensor`,
  `proximity_sensor`, `gpio_keys.21`, `hall`) have `capabilities/ff = 0`, i.e. **no FF device in the
  system**.
* Pulse (root): `echo 200 > .../vibrator/enable`, read back 198; `VDD_MOTOR` regulator
  `state=disabled → enabled → disabled` during the write; dmesg:
  ```
  [VIB] sec_vib_enable 250ms
  [VIB] on
  [VIB] off
  ```
  The user reported feeling the vibration.  An independent accelerometer check
  (`/dev/input/event3`, decoded input_event records) showed, over a 0.7 s window containing a
  250 ms pulse, `REL_Y` range 78 and `REL_Z` range 161 counts vs 6 / 2 counts in the preceding idle
  0.6 s window — i.e. physical motion of the handset.
* `feedbackd 0.8.10-r0` is installed (`/usr/libexec/feedbackd`, D-Bus activatable via
  `/usr/share/dbus-1/services/org.sigxcpu.Feedback.service`).  It is **not** running normally, but
  D-Bus activation works: `gdbus ... Properties.Get org.sigxcpu.Feedback Profile` on
  `DBUS_SESSION_BUS_ADDRESS=unix:path=/data/plasma-run/bus` returned `(<'full'>,)` and started the
  process.
* Running it foreground with `G_MESSAGES_DEBUG=all` gives the decisive line:
  ```
  fbd-feedback-manager-DEBUG: No vibra capable device found
  fbd-feedback-manager-DEBUG: Failed to init leds device: No usable LEDs found
  fbd-feedback-manager-DEBUG: Switching profile to 'full'
  ```
* Because no vibra device exists, feedbackd does not even export the haptic D-Bus object:
  ```
  gdbus call ... --method org.sigxcpu.Feedback.Haptic.Vibrate org.kde.plasmashell "[(1.0, uint32 200)]"
  Error: org.freedesktop.DBus.Error.UnknownMethod: No such interface "org.sigxcpu.Feedback.Haptic" ...
  ```
  (feedbackd source `src/fbd-feedback-manager.c:556` in the 0.8.x tree: `if (self->vibra || debug_flag) haptic_manager = ...`
  — the `org.sigxcpu.Feedback.Haptic` interface only exists when a vibra device was found.)
* udev is healthy (`/sbin/udevd`, `/run/udev`, `udevadm info -q property -n /dev/input/event5`
  yields `ID_INPUT=1`, etc.), so a new input device will be processed by the existing
  `/usr/lib/udev/rules.d/72-feedbackd.rules`.
* Plasma Mobile's haptics path is `components/hapticsplugin/vibrationmanager.cpp`
  (plasma-phone-components): service `org.sigxcpu.Feedback`, path `/org/sigxcpu/Feedback`,
  `Haptic.Vibrate(app_id, a(du))`, gated on `ShellSettings.Settings.vibrationsEnabled`
  (default **true**, `components/shellsettingsplugin/mobileshellsettings.cpp:66`) and on feedbackd
  profile != `silent`.  On failure it logs `feedbackd vibration failed`.  Because the Haptic
  interface is absent today, every such call fails.

### Hardware identity and stock control path

* Device tree (vendor tree): `arch/arm64/boot/dts/exynos7580-j7elte_rev00.dts:1210-1217`
  (`sec_vib { compatible = "sec_vib"; sec_vib_pdata { sec_vib,max_timeout = <10000>;
  sec_vib,regulator = "VDD_MOTOR"; }; };`), rail at `:710-714`
  (`ldo37_reg: LDO37 { regulator-name = "VDD_MOTOR"; min=max=3300000; }` — fixed 3.3 V, not
  always-on).  Same node in rev04/rev06 dts.  This is what the running DT shows.
* Driver: `scratch-k94/drivers/motor/sec_vib.c` — regulator-only DC-motor driver:
  `sec_vib_enable()` (line 97) calls `sec_vib_reg_en()` (line 61) which is just
  `regulator_enable()/regulator_disable()` on the named rail; an hrtimer stops it after the
  requested ms (max 10000).  Registers `timed_output_dev` named `"vibrator"` (line 269,
  `timed_output_dev_register` line 273) → `/sys/class/timed_output/vibrator/enable`.
* Kernel config (the tree that produced vmlinux 2026-11-28 00:36 and the running #46):
  `.config:3209 CONFIG_ANDROID_TIMED_OUTPUT=y`, `.config:3515 CONFIG_SEC_VIB=y`,
  `.config:3516 # CONFIG_ISA1000 is not set`, `.config:1424 CONFIG_INPUT_FF_MEMLESS=y`,
  `.config:1551 CONFIG_INPUT_UINPUT=y`.
  `vmlinux` has the driver linked in: `sec_vib_probe` at `ffffffc0008d2b80`, `sec_vib_enable` at
  `ffffffc0008d2e8c`.  `docs/logs/build-*.log` show `CC drivers/motor/sec_vib.o` in every Nura
  build, including `build-final.log:3017`.
* `drivers/motor/isa1000.c` (PWM/GPIO haptics IC) is dead code for this board: the pinctrl group
  names `vibetonz_pwm` (gpc1-1) and `motor_en` (gpe0-7) exist in the dts but are never referenced by
  any node, `CONFIG_ISA1000` is off, and no ISA1000 sits on any I2C bus at runtime.
* Stock ROM `SAMFW.COM_SM-J700M_PCW_J700MUBU2BRC2_fac.zip`:
  * `boot.img` kernel is `Linux version 3.10.61-13213628`; its strings contain `[VIB] sec_vib_enable`,
    `[VIB] %s %dms`, `sec_vib,regulator`, `sec_vib,max_timeout`, `vibrator`, `sec_vib` — i.e. stock
    used **the same regulator driver**, and no `isa1000` strings.
  * `system.img` (sparse → `simg2img`) `/lib/hw/vibrator.default.so`
    (13952 bytes, md5 `3e7fcf9def56848ed3a1305dac59a7a7`) contains exactly one sysfs path:
    `/sys/class/timed_output/vibrator/enable` ("Default vibrator HAL", module id `vibrator`).
    Disassembly (Thumb-2, function at `0x984`):
    ```
    0x988 ldr  r7, [pc, #0x88]   ; literal @0xa14 = 0x19b0
    0x98c add  r7, pc            ; 0x990 + 0x19b0 = 0x2340 = "/sys/class/timed_output/vibrator/enable"
    0x990 movs r1, #2            ; O_RDWR
    0x992 blx  open@plt (0x730)
    ```
    so stock's control path is userspace → `timed_output` sysfs, same as what works here.

## Root cause

The motor is a plain ERM on PMIC LDO37 and works.  What is missing is the **interface the Nura
userspace expects**: an evdev device with `EV_FF`/`FF_RUMBLE`.

Chain (all observed):

1. Plasma Mobile touch haptics call `org.sigxcpu.Feedback.Haptic.Vibrate` (plasma-phone-components
   `vibrationmanager.cpp`).
2. feedbackd implements that interface **only if it found a vibra device**
   (`fbd-feedback-manager.c:556`).
3. feedbackd's vibra backend (`src/fbd-dev-vibra.c`) is evdev-FF only (FF_RUMBLE / FF_PERIODIC /
   FF_GAIN).  Discovery is udev-property based:
   `72-feedbackd.rules` tags `input/event*` with `FEEDBACKD_TYPE="vibra"` for known driver names,
   including `regulator-haptic`.
4. This kernel exports only the legacy Android `timed_output` class; there is no input device for
   the motor (all `capabilities/ff` are 0).  Hence
   `fbd-feedback-manager-DEBUG: No vibra capable device found`, no Haptic interface, and Plasma's
   calls fail (in the current session the UI has not logged `feedbackd vibration failed` yet, but
   the exact call already fails when issued by hand).
5. stock Android coped because its HAL (`vibrator.default.so`) writes the same `timed_output` file;
   Nura has no Android HAL, and no other component (udev, libinput, Plasma) understands
   `timed_output`.

So: not a missing kernel driver for the motor, not a DT problem, not permissions — it is a missing
**FF-class shell** around the existing regulator driver (plus the resulting feedbackd state).

## Fix plan

### Primary (recommended): expose the motor as an FF input device

Minimal patch: extend the existing `sec_vib` driver (same regulator, same DT node, no new Kconfig,
no DT edit) so it also registers an input device named **`regulator-haptic`** (the name the
feedbackd udev rule already matches) with `EV_FF`/`FF_RUMBLE` via `input_ff_create_memless()`.
This mirrors both the in-tree `drivers/input/misc/pm8xxx-vibrator.c` pattern and the mainline
`drivers/input/misc/regulator-haptic.c` driver (which is literally a regulator+ERM FF driver,
Samsung 2014), which cannot be dropped in unchanged because the current upstream file uses 6.x-only constructs
(`guard()`/`scoped_guard()`, `devm_kzalloc_obj`, `DEFINE_SIMPLE_DEV_PM_OPS`, `str_on_off()`).

Sketch (`scratch-k94/drivers/motor/sec_vib.c`):

```c
#include <linux/input.h>

struct sec_vib_drvdata {
    ...
    struct input_dev *input;
    struct work_struct ff_work;
    bool ff_on;
};

static void sec_vib_ff_work(struct work_struct *work)
{
    struct sec_vib_drvdata *d = container_of(work, struct sec_vib_drvdata, ff_work);
    sec_vib_reg_en(d, d->ff_on);
}

static int sec_vib_ff_play(struct input_dev *dev, void *data, struct ff_effect *effect)
{
    struct sec_vib_drvdata *d = input_get_drvdata(dev);
    d->ff_on = effect->u.rumble.strong_magnitude || effect->u.rumble.weak_magnitude;
    schedule_work(&d->ff_work);
    return 0;
}

static void sec_vib_ff_close(struct input_dev *dev)
{
    struct sec_vib_drvdata *d = input_get_drvdata(dev);
    cancel_work_sync(&d->ff_work);
    sec_vib_reg_en(d, false);
}

/* in sec_vib_probe(), after the timed_output registration: */
    INIT_WORK(&ddata->ff_work, sec_vib_ff_work);
    ddata->input = input_allocate_device();
    ddata->input->name = "regulator-haptic";
    ddata->input->dev.parent = &pdev->dev;
    ddata->input->close = sec_vib_ff_close;
    input_set_drvdata(ddata->input, ddata);
    input_set_capability(ddata->input, EV_FF, FF_RUMBLE);
    ret = input_ff_create_memless(ddata->input, NULL, sec_vib_ff_play);
    if (ret) { ... }
    ret = input_register_device(ddata->input);
```

`input_ff_create_memless()` already handles effect upload / durations / stop; it is enabled in this
kernel (`CONFIG_INPUT_FF_MEMLESS=y`) and used in-tree by `pm8xxx-vibrator.c`.
`sec_vib_suspend` should also `cancel_work_sync(&ddata->ff_work); sec_vib_reg_en(ddata, false);`.

Optional belt-and-braces udev rule (in case `input_id` does not set `ID_INPUT=1` for an FF-only
device on this udev build):

```
# /etc/udev/rules.d/99-j7elte-haptic.rules
SUBSYSTEM=="input", KERNEL=="event*", ATTRS{name}=="regulator-haptic", TAG+="uaccess", ENV{FEEDBACKD_TYPE}="vibra"
```

Everything else already exists: `feedbackd-0.8.10-r0` + `feedbackd-udev-0.8.10-r0` are installed,
the theme is `default`, the profile is `full`, D-Bus activation works, `vibrationsEnabled` defaults
to true.  After the driver appears, feedbackd will expose `org.sigxcpu.Feedback.Haptic` at the next
activation (it is already re-activated by Plasma's `Properties.Get`).

### Alternative, no kernel change: userspace shim

A ~100-line service owning `org.sigxcpu.Feedback` on the session bus
(`/data/plasma-run/bus`) that implements `Profile` (read `full`) and
`Haptic.Vibrate(app_id, a(du))` by writing the ms sum to
`/sys/class/timed_output/vibrator/enable`, plus `TriggerFeedback` as a no-op.  It must replace
`/usr/share/dbus-1/services/org.sigxcpu.Feedback.service`'s `Exec=` or be started before
feedbackd, and it gives up profiles/themes/silent handling.  A uinput-based fake FF device is
another variant but strictly more work than the 50-line kernel patch.

### Do not

* Do not enable `CONFIG_ISA1000`: there is no ISA1000 on any I2C bus on this board, and the
  `vibetonz_pwm`/`motor_en` pinctrl groups are unreferenced leftovers.
* Do not try to use `/sys/class/leds`: this kernel has no LED-class vibrator device.

## Verification

After rebuild + flash of the patched kernel (no config change needed):

1. `grep -A6 regulator-haptic /proc/bus/input/devices` → new evdev device.
   `cat /sys/class/input/eventN/device/capabilities/ff` → non-zero (FF_RUMBLE bit set).
2. `udevadm info -q property -n /dev/input/eventN | grep FEEDBACKD_TYPE` → `vibra`
   (if empty, add the rule above and `udevadm control --reload`).
3. `G_MESSAGES_DEBUG=all /usr/libexec/feedbackd` on the session bus → `Found vibra device` /
   `Vibra device at '/dev/input/eventN' usable`, and no `No vibra capable device found`.
4. End-to-end without touching the UI:
   ```
   export DBUS_SESSION_BUS_ADDRESS=unix:path=/data/plasma-run/bus
   gdbus call --session --dest org.sigxcpu.Feedback --object-path /org/sigxcpu/Feedback \
     --method org.sigxcpu.Feedback.Haptic.Vibrate org.kde.plasmashell "[(1.0, uint32 200)]"
   ```
   Expected `(true,)`, a ~200 ms buzz, `dmesg | grep 'VIB\]'` showing `on`/`off`, and
   `/sys/class/timed_output/vibrator/enable` counting down from ~200.
5. UI: lock-screen keypad / quick-settings tiles / task switcher (`HapticsEffect.buttonVibrate()`)
   buzz on tap.
6. Regression: `echo 200 > /sys/class/timed_output/vibrator/enable` still works (timed_output path
   kept for Android-style consumers).

## Risks

* Rebuild/flash required (driver is built-in, `CONFIG_SEC_VIB=y`); module-only test would need a
  matching `.ko` and `insmod`, still a kernel-tree build.
* Two consumers share one regulator (`timed_output` hrtimer and FF).  `sec_vib_reg_en()` is not
  refcount-safe by design (it uses `regulator_is_enabled()`), so concurrent use could cut the other
  path short.  Nothing in Nura uses `timed_output` today; keep both handlers serialized or drop the
  timed_output registration in a follow-up.
* The rail is fixed 3.3 V (LDO37 min=max), so amplitude control is not possible — feedbackd's
  `FF_RUMBLE` magnitudes collapse to on/off (`magnitude==0` → off).  Haptic strength settings have
  no effect beyond that.
* The hrtimer/workqueue stop is scheduler-dependent: under heavy logging load (this kernel is
  currently flooding `p7580_*` messages) a 250 ms pulse measured ~0.79 s in dmesg timestamps; keep
  verification pulses short.
* feedbackd runs on demand only (D-Bus activation verified).  If the session bus config changes or
  feedbackd is removed, haptics silently stop — no init script exists.
* If the Plasma session is later moved off root, feedbackd needs `uaccess` on the evdev node (the
  rule above adds `TAG+="uaccess"`; feedbackd itself needs read/write access to the event node) and
  the sysfs write happens inside feedbackd, so no extra `timed_output` permission is needed.
* Suspend/resume: without `cancel_work_sync` in `sec_vib_suspend` a pending FF stop could race the
  PMIC rail; the sketch includes it.
