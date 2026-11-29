# J7 (Exynos 7580) modem boot chain, EL3/TrustZone gate, and firmware decompilability

**Question answered: "can the (modem) firmware be decompiled so Linux can use the
modem?" — Yes, it decompiles trivially, and that is irrelevant: nothing on the AP
side verifies it, and the kernel already pushes the stock image verbatim. The
actual blocker is an EL3/secure-world state gate on the SoC CP-power SMC
(`0x82000700`), not firmware authenticity.**

New artefacts analysed this session (all read-only, host side): the **BL tar**
member (never opened before — previous sessions only extracted the AP tar and
concluded "no sboot/TZSW"), the stock `boot.img` ramdisk (`/sbin/cbd`), and a
full structural parse of `modem.bin`.

| member | size | sha256 | notes |
|---|---|---|---|
| `BL_…BRC2…tar.md5` → `sboot.bin` | 1 618 192 | `2df1a797…fb03` | AArch64 BL1 + S-Boot/EL3 monitor (no TZSW) |
| `BL…` → `cm.bin` | 2 113 808 | `b0b3e1f4…bfae` | `CryptoManagerV20`, ARM64; CM partition (DRM), not modem |
| `BL…` → `param.bin` | 819 200 | `24461661…6401` | ustar: `adv-env.img` (`console=ram loglevel=4`) + boot logos |
| `CP…` → `modem.bin` | 34 887 024 | `5f7e778e…2a26` (sha512 `4a4e459e…dd97`, identical to `parity/firmware/modem.bin`) | TOC container, see §4 |
| ramdisk `/sbin/cbd` | 398 760 | — | stock CP boot daemon (ARM32, static, stripped) |

The BL tar ships **no TZSW image** (`sboot.bin`, `cm.bin`, `param.bin` only);
TZSW lives on a separate factory-programmed partition and is therefore *not*
analysable from any firmware package.

---

## 1. Boot chain (observed)

```
iROM (mask ROM, Samsung key fuses)
  └─ sboot.bin stage 1 ("Exynos BL1", AArch64, reset vector at file +0x10)
       ├─ verifies the next stage with ace_hash_sha_* + Verify_Binary_Signature
       │  (fuse-gated: string "This is a non-secure chip. Skip.")
       └─ S-Boot / EL3 monitor  (image base 0x02022000, file offsets below)
            ├─ TZSW partition: "TZSW" name string, s5p_check_tzsw(),
            │    "SecureOS : %d (MB)", "invalid tzsw type! dummy?"
            │    + MobiCore/Kinibi bring-up ("MobiCore MCI init", "RTM IDLE",
            │      "tboot ctx base", "SMC Num")
            ├─ AP boot/recovery: hash compare (0x3e4bc/0x413xx), messages
            │    "%s (%s) does not have a signature.", "Set invalid sign flag"
            ├─ informs TZ of boot mode: SMC 0x83000006, arg2 = bit19 of the
            │    boot-context status word ("DMV: … informed TZ of boot mode")
            └─ stays resident at EL3: SMC entry at file 0xd400 (ESR_EL3,
                 EC 0x13→0xc584, 0x17→0xc59c), handler table at 0xcee0
                 (32-byte records, runtime-populated owner table at 0x142b8)

modem path (after Linux/Android is up):
AP kernel drivers/misc/modem_v1 + mcu/shm_ipc + mailbox
  └─ /dev/umts_boot0  ← userspace CP loader (stock /sbin/cbd, Nura j7elte-cbd)
       ├─ SMC 0x82000700 mode 0/2  (SHMEM secure-memory request)  [secure world]
       ├─ SMC 0x82000700 sub 3/4   (CP_CTRL read/write)           [secure world]
       ├─ write BOOT/MAIN/NV into SHMEM boot region (0x90000000, ipc 0x95800000)
       └─ CP wakes at 0x40000000 (BOOT, 6 176 B, ARM32) → pulls MAIN
          (0x40010000, 34 879 544 B, ARM32) over the SHMEM/UDL protocol
```

Nothing in `sboot.bin` references the modem: `strings` counts for
`modem`/`MODEM`/`S310`/`SHMEM`/`mailbox`/`CP2AP`/`cbd` are **0**. S-Boot never
loads, checks, or powers the CP; it only exposes the PMU primitives the secure
world (or its own fallback) uses.

### 1.1 Who verifies what

| image | verifier | stage | evidence |
|---|---|---|---|
| sboot.bin itself | iROM, Samsung key fuses | before any code runs | BL1 reset vector + `Verify_Binary_Signature`/`ace_hash_sha_*` in-image; not observable |
| TZSW (Kinibi) | S-Boot | early boot | `s5p_check_tzsw`, `TZSW` partition string, "SecureOS : %d (MB)", "invalid tzsw type! dummy?" |
| boot.img / recovery.img | S-Boot | before hand-off | hash compare at 0x3e4bc/0x413xx, "does not have a signature", "Set invalid sign flag"; enforcement fuse-gated |
| **modem.bin (CP BOOT/MAIN)** | **nobody on the AP side** | — | no modem strings in sboot; no `request_firmware()` in `drivers/misc/modem_v1/**` or `drivers/misc/mcu/**` (grep = 0); image is streamed by userspace; container has CRC32 only (§4) |
| CP firmware inside the CP | possibly CP mask ROM | CP reset vector | not observable: no signature field consumed by any AP loader, and the 6 176-byte BOOT stage contains no crypto tables |

---

## 2. The `0x82000700` CP-power SMC — what "8" actually is

Kernel side (stock 3.10.61 `kernel.bin`, re-verified at file offsets 0x17ce0 and
0x18064; identical in the Nura tree `arch/arm64/mach-exynos/pmu-cp.c`):

```
mov x0,#0x700 ; movk x0,#0x8200,lsl#16 ; mov x1,#3 ; x2=0 ; x3=0 ; bl exynos_smc
      ; READ_CTRL -> check (ret & 0xffff) == 0, use ret>>16
mov x0,#0x700 ; movk x0,#0x8200,lsl#16 ; mov x1,#4 ; x2=0xa ; x3=0 ; bl exynos_smc
      ; WRITE_CTRL(CP_PWRON|CP_START), arg3=0 => read-modify-write OR
```

`SMC_ID 0x82000700`, `READ_CTRL 0x3`, `WRITE_CTRL 0x4` (`include/mach/pmu.h:21-28`).

Secure side, recovered from `sboot.bin` (all offsets are file offsets; image
base 0x02022000, proven by the handler table entry `0x0202c2b8` = base+0xa2b8):

* OEM-ID dispatcher at **0xa2b8**…0xa404, ID literal pool at **0xa408**
  (0x82000003/06/07/65/78/ee…, 0x82000400/401, 0x82000500, **0x82000700**, …).
  `0x82000700` → branch to **0x5488** (`cmp w0,w5` / `b.eq 0x5488` at 0xa3d8).
* Handler prologue 0x5488; `w27 = w1` (sub-command); `cmp w27,#4; b.hi` →
  returns **3**; otherwise a 5-entry jump table at 0xc9c8 (rel. to 0x5524):

| sub | addr | behaviour (recovered) |
|---|---|---|
| 0 | 0x5524 | "secure mode" request: programs CP2AP windows 0x10460050/54/58/5c (`0x4444` pattern), protects two SHMEM regions with the SSS helpers (0x5200/0x526c), writes `0x0c9d0129` to base+0x3ffff800, then **sets the enable flag = 1**; returns 0 (or 7 on helper failure) |
| 1 | 0x5610 | window/map update variant |
| 2 | 0x56c8 | "non-secure/re-init" request: windows to `0xcccc` pattern, **clears the enable flag = 0**; returns 0 |
| 3 | 0x5710 | **READ_CTRL**: `if (*(u32*)0x0203c2e0 == 0) return 8;` else `return readl(0x10460030) << 16;` |
| 4 | 0x5738 | **WRITE_CTRL**: same flag test → 8; `arg3==0`: `writel(readl(0x10460030) | arg2)`, return 0; `arg3!=0`: `writel(arg2)`, return 0 |

The flag is a plain word at VA `0x0203c2e0` (base+0x1a2e0) referenced by exactly
four instructions — 0x55f4 (set), 0x5700 (clear), 0x5710 (test), 0x5738 (test).
`readl/writel` are the bare `ldr w0,[x0]` / `str w1,[x0]` stubs at 0x9ce8/0x9ce0.

**Therefore `8` is a constant "CP-power service not enabled" error code produced
by the EL3 handler, not the CP_CTRL register value.** With `CP_CTRL` bit 3
(`CP_START`) alone, a raw register bogusly equalling 8 is exactly the kind of
coincidence that produced the earlier "TZ echoes the raw register" theory; the
handler shows the real reason.

**PMU base correction.** Exynos 7580's PMU is at **0x10460000**
(`arch/arm64/mach-exynos/include/mach/map.h:103`), not 0x105C0000 (that is the
5433/7420 PMU; on 7580 the 0x105C0000 page is CHIPID5, `map.h:77`). The register
the secure handler touches is **0x10460030**, matching `regs-pmu-exynos7580.h`
(`CP_CTRL = PMU+0x30`, `CP_START=+0x34`, `CP2AP_MEM_CONFIG=+0x50`, windows
`+0x54/+0x58/+0x5c`, `MIF_TZPC_CONFIG=+0x68`, `SFR_ACCESS_CONTROL=+0x24`).
S-Boot never writes +0x24 or +0x68, i.e. it does not self-lock the PMU page.

### 2.1 Is this S-Boot handler the one that runs on the device?

Probably not, and that matters:

* The on-unit mode-0 request returns **0xFEED0002** (`modem-cp-power.md` §3.1).
  The BRC2 in-image handler can only return 0, 3 or 7. `0xFEED0002` is instead
  the *stock-accepted* code: the genuine `/sbin/cbd` extracted this session
  carries the table `{0x0000FEED02, 0x0000FEED04, 0xFEED0002}` at VA 0x62b74
  (verified in the extracted ramdisk), immediately before the tag names
  `std_boot_load_loader`/`check_csc_sales_code`/`std_security_req`. So the
  mode-0 handshake is stock-normal on the unit.
* S-Boot contains `std_svc`, `tbase_smc`, `tbase_fastcall`, `tbase_oem_fastcall`
  and `tbase_dummy_sip_fastcall` names, the handler-table record for 0xa2b8 is
  named `std_svc`/`tbase_oem_fastcall`, and the owner→handler byte table at
  0x142b8 is zero-filled in the file (runtime-populated). Together with the
  MobiCore/Kinibi loader strings this is a *dual* design: the local OEM handler
  is the non-secure/"dummy" path, while on a device with TZSW the fastcall
  (bit 31 of the SMC ID is set for 0x8200xxxx) is routed to Kinibi, which calls
  back into EL3 for the PMU primitives.

[INFERENCE] On this unit the `0x82000700` service is served by **TZSW
(Kinibi)**, whose policy decides whether to call the EL3 sub-command that opens
the gate. TZSW is not in any firmware package, so that policy cannot be read
from files; it can only be read from the device's TZSW partition.

---

## 3. Is the "TrustZone must accept the firmware" claim true?

**Not as stated, for the CP firmware.** Observed:

* `modem.bin` is copied into SHMEM by userspace and executed by the CP. No AP
  component opens it with `request_firmware`, signs it, or checks it; S-Boot has
  no modem references at all.
* The CP container is CRC32-only, unencrypted, and its 6 KB BOOT stage has no
  crypto tables; nothing in the AP boot protocol consumes a signature.
* What *is* gated in TrustZone is the **CP power switch and the SHMEM
  protection request** (`0x82000700` sub 0/3/4), i.e. a runtime IPC/service
  policy, not an image signature.

[INFERENCE] The claim could still be *indirectly* right: if Kinibi's OEM handler
refuses CP power because the AP boot image was not Samsung-verified (S-Boot
informs TZ of boot mode via SMC 0x83000006 with the odin/secure-boot bit before
hand-off), then an unsigned Nura kernel would be refused — but that is a policy
keyed on the *AP* image, and it is unproven. The alternative, simpler reading is
that the gate is only the EL3 enable-flag and the correct sequence/parameters to
set it were never hit by the Nura loader.

---

## 4. Modem firmware format and decompilability (observed)

`modem.bin` = Samsung CP TOC container: 5 × 32-byte entries, CRC32 per image
(verified: `zlib.crc32` of BOOT/MAIN equals the TOC CRC fields).

| entry | offset | load addr | size | CRC32 | note |
|---|---|---|---|---|---|
| TOC | 0x0 | — | 0x200 | — | header/pseudo-entry |
| BOOT | 0x200 | 0x40000000 | 0x1820 (6 176) | `0x24d1e187` | first-stage CP loader |
| MAIN | 0x1a20 | 0x40010000 | 0x2143a38 (34 879 544) | `0x124a5825` | baseband RTOS/protocol stack |
| NV | — | 0x44900000 | 0x100000 | 0 | NV payload (AP supplies `/efs/nv_data.bin`) |
| OFFSET | 0x7aa00 | 0 | 0x85600 | 0 | pseudo-entry inside MAIN's range, semantics unknown |

* **ISA: ARM32 (AArch64 not involved).** BOOT entry at 0x40000000 is ARM mode
  (`b 0x40000094`; at 0x94 `msr cpsr_c,#0xd3`), MAIN begins with the 8 ARM
  exception vectors (`ldr pc,[pc,#0x3c]`×8) followed by 32-bit big-endian-tagged
  ASCII `LTE`/`VER`/`DATE`/`MAP` at +0x20…+0x34. `objdump -m arm`/Ghidra
  ARM:LE:32 disassembles both directly; the AP-side companion toolchain is
  crosstool-NG Linaro GCC 4.8 (BOOT strings "Nov 27 2015", "S310AP").
* No encryption, no compression (entropy is normal code density), no RSA/ECC/AES
  tables in BOOT or the first 2 MB of MAIN; no CRC32/SHA/AES table constants.
* 280-byte trailer after MAIN end (0x2145458…0x2145570): `{0,0,2,0…, 32-byte
  blob, 224-byte blob}` — shape-compatible with a detached RSA-2048 signature
  [INFERENCE], but **no AP-side loader ever reads past MAIN** (stock cbd's stage
  table sends TOC[0..0x200], MAIN[0x1a20 + 0x2143a38], NV), so it cannot
  influence the boot handshake.

Conclusion: patching/decompiling the CP firmware is straightforward but buys
nothing for bring-up — Linux needs the *stock* image, which it already loads
byte-for-byte, and the blocker lives in the AP's secure world.

---

## 5. Stock vs Nura split (who does what)

| layer | stock | Nura today |
|---|---|---|
| kernel drivers | `modem_v1`, `mcu/shm_ipc`, mailbox, PMU CP | same sources, P1–P4 parity (`modem.md`), config enabled |
| userspace CP loader | `/sbin/cbd` (ARM32 static): RESET → SEC(2) → XMIT_BOOT → SEC(0) → MODEM_ON → BOOT_ON → stages; accepts 0xFEED02/0xFEED04/0xFEED0002 | `j7elte-cbd` reproducing that order and codes |
| RIL | `rild` + `libsec-ril.so` over SIPC5 `/dev/umts_ipc0` + `/dev/umts_rfs0`; **no** mobicore/TEE linkage | absent; Samsung's proprietary `IpcProtocol` must be reimplemented (`ril-userspace.md` §7) |
| secure world | Kinibi TZSW: CP power policy + SHMEM protection fronts, EL3 S-Boot as backend | unchanged (stock BL/TZSW assumed); the only thing missing |

---

## 6. Ranked verdict

**(a) Full modem in Linux — CONDITIONALLY FEASIBLE, one hardware experiment
away from being decided.** Kernel parity is complete and the loader exists. The
only stop is CP power. Two candidate ways through, both testable without
touching firmware:

1. **Direct PMU access (bypass the SMC).** The PMU page is demonstrably
   non-secure readable — the kernel's own `exynos_cp_dump_pmu_reg()` reads
   `CP_START/CP_DEBUG/CP_SEMAPHORE/AUD_PATH_CFG` at 0x10460034/38/40/6c and the
   unit reported `CP_STAT=0x10` (`ril-deploy.md` §4.3). S-Boot never programs the
   PMU SFR-access-control (0x10460024) or `MIF_TZPC_CONFIG` (0x10460068), so a
   non-secure write of `CP_PWRON|CP_START` to **0x10460030** is plausible and
   would sidestep the EL3 flag entirely.
2. **Satisfy the secure-world state machine.** If the gate is Kinibi policy
   keyed to AP-image verification, this needs Samsung signing keys or a TZ
   exploit — i.e. path (c).

**(b) Data/SMS via a userspace proxy to a secure-world service — NOT VIABLE.**
There is no modem/call trustlet: the stock image has no `*.tlbin`, no
`mcRegistry/` modem UUIDs, `mcDriverDaemon` has no modem endpoint, and
`libsec-ril.so` links no mobicore/TEE symbols (re-verified in `modem-tz.md` §2).
The RIL path is SIPC5 straight to the CP; TrustZone is only in the power/protect
path.

**(c) Impossible without keys/exploit — NOT ESTABLISHED.** Nothing so far
requires Samsung's CP-firmware key: the CP image is unsigned and unchecked
AP-side. The only key-dependent scenario is the *unproven* one in §3. If the
direct-PMU experiment fails with a data abort and the TZSW dump shows an
image-verification dependency, then (c) becomes the answer and the required
artefact is the AP boot-chain signing key (unavailable) or an EL3/S-EL1 exploit.

---

## 7. Next experiments (read-only first, no flashing)

The device link dropped mid-session (USB enumerates `18d1:d001`, ping OK,
sshd refused) while the kernel flash was in progress, so nothing below was run.

**E1 (host, no device).** Compare the resident bootloader to the analysed one:
once ssh works, `dd if=/dev/block/by-name/BL bs=1M count=2 2>/dev/null | sha256sum`
and compare with `2df1a7978509e5deb1a7d11bc5264af5b2cd2f68e42e76a445ab2e594a79fb03`.
If it differs, the resident S-Boot is an older build and its 0x82000700 handler
must be disassembled the same way (same technique: ID literal pool → handler →
flag address).

**E2 (device, read-only).** Read the PMU directly and compare with the SMC:
`devmem 0x10460030` (CP_CTRL), `0x10460034` (CP_STAT), `0x10460024`
(SFR_ACCESS_CONTROL), `0x10460068` (MIF_TZPC_CONFIG), `0x10460050/54/58/5c`.
If `devmem` is absent, the repo's `0001-cp-power-raw-ctrl.patch` already logs
`direct CP_CTRL=…` from the SMC path — the missing #34+probe dmesg line is
exactly this datum. Acceptance: `CP_CTRL` reads (proves no TZPC read lock);
a value of 0x8 = CP held in reset, PWRON clear.

**E3 (device, read-only).** Dump the TZSW partition
(`dd if=/dev/block/by-name/TZSW bs=1M count=2 | strings | head`) to identify the
Kinibi build and locate its OEM fastcall handler; this is the only place the
image-verification hypothesis can be confirmed or killed. Also grep the running
`/proc/kallsyms`-free dmesg for `PMU CP RegDump` to capture the existing dump.

**E4 (device, state change — needs Main's approval).** After E2 proves reads and
E3 is captured: issue the mode-0 request as today, then write
`CP_PWRON|CP_START = 0x0a` to 0x10460030 from a throwaway kernel thread (not a
panic-on-oops path), read back, and call `IOCTL_MODEM_BOOT_ON`. If the CP boots
(`mbx_cp_status != 0`, `CMD_PHONE_START`), the TrustZone gate is fully bypassed;
then the only remaining work is the SIPC5 RIL (path (a) complete).

---

## 8. Observed vs inferred

**Observed:** BL/CP tar contents and hashes; TOC layout + CRC match; BOOT/MAIN
ARM32 entry code; absence of modem references in sboot.bin; S-Boot SMC entry,
ID table, handler 0x5488 and its sub-3/4 semantics/flag at 0x0203c2e0; PMU base
0x10460000 and CP_CTRL=+0x30; stock kernel SMC sequence at 0x17d0c/0x18064;
cbd accept table at VA 0x62b74; PMU direct reads work (CP_STAT=0x10); no
`request_firmware` in the modem drivers; no TZSW image in the package.

**Inferred:** the resident 0x82000700 implementation is TZSW (not the BRC2
in-image handler) because mode 0 returns 0xFEED0002 which the in-image handler
cannot produce; the trailer is signature-shaped but unused; direct PMU writes
will not abort (S-Boot leaves no TZPC/SFR lock, and the page is non-secure
readable); TZSW's refusal reason (if E4 fails) is boot-image policy.

---

## 9. Live device evidence (session 2, kernel 3.10.108 #48)

Device reachable via ssh (172.16.42.2 → .1). Read-only partition work only; no
flashing, no reboot, no modem power.

### 9.1 Resident bootloader ≠ package, but the same handler

Partitions have no `/dev/block/by-name`; labels are in `/dev/disk/by-partlabel`
(no `TZSW` label exists, and no `BOTA*` data):

| label | dev | content found |
|---|---|---|
| — | `mmcblk0boot0` (4 MiB) | **the real sboot** — same header layout as the package (`10 00 00 00` + checksum), different checksum `1d6b3ed8`; last nonzero byte 0x1ffcf9; `Built : 15:18:47, Dec 28 2016` (package: `Dec 20 2017`) |
| — | `mmcblk0boot1` | `cm.bin` (`CryptoManagerV20`, header identical to the package) |
| `BOTA0`/`BOTA1` (p1/p2) | — | read back all-zero (unused) |
| `RADIO` (p14) | 88 MiB | TOC container, but a **different CP build than the package**: BOOT CRC `0x54d582a3` (package `0x24d1e187`), MAIN size `0x02141498` / CRC `0xb64516b6` (package `0x02143a38` / `0x124a5825`) |
| `PARAM` (p9) | — | same `adv-env.img` (`console=ram loglevel=4`) |

The resident sboot (Dec 2016) has the **same CP-power handler at the same file
offset 0x5488**, the same enable flag at `0x0203c2e0` (`adrp #0x1a000` +
`#0x2e0`), the same `0x10460030` access, and the same sub→case table (byte table
at `0xc8f8`: `{0x00,0x31,0x5f,0x71,0x7b}` → `0x5524/0x55e8/0x56a0/0x56e8/0x5710`).
So every conclusion in §2 applies to the bootloader actually running.

The SMC owner→handler table (`0x142b8`) is zero in **both** images, i.e. all
owners select handler record 0 = `std_svc`/`tbase_oem_fastcall`, whose ID list
then dispatches `0x82000700` to 0x5488. **No TZSW partition exists on this
unit**, so there is no shipped Kinibi image for the fastcall to be routed to:
the EL3 local handler of §2 is the implementation in use. (This supersedes the
§7/E3 TZSW-dump plan; the TZSW image simply is not on the device.)

### 9.2 The CP images carry a `shared_sigdata_t` at `image_end - 0x110`

Both CP stages end with the structure the mode-0 handler looks for:

* BOOT image (file 0x200..0x1a20), last 0x110 bytes at image offset 0x1710:
  `u32 count = 2`, 12 zero bytes, then 2 × 0x80 bytes of hash/signature data.
* MAIN image (file 0x1a20..0x2145458), at `end-0x110`: UTF-16LE name
  (`…otim.c`), `u32 count = 2`, 12 zero bytes, 2 × 0x80 bytes of data.
* The resident RADIO BOOT has the identical layout (`count = 2` at its
  `end-0x110`).

This matches S-Boot's own format strings (`shared_sigdata_t`, `HASH_INFO`,
`ace_hash_sha_*`) and the code of the mode-0 path: the EL3 handler protects
`[SHMEM, +size_boot)` and `[SHMEM+0x10000, +param3)` and calls `0x526c` /
`0x5200` → `0xbed0` → `0x27bc`, which reads a descriptor at `region_end-0x110`
(`ldr w2,[x1,x19]` after `sub x1,x1,#0x110`), copies 0x20 bytes and registers
the entry with the SSS (`0x10080000`, `0x10050008`).

Consequence: the second region's length (`param3`) must make
`region_end-0x110` land on a valid descriptor. `j7elte-cbd` passes
`toc->data_start` = **0x200**, so `region_end-0x110` lands at TOC offset
0xF0 — inside the 512-byte TOC header, where the word is **0**. The mode-0
handler then returns a non-zero FEED magic instead of 0 and **skips the
`flag = 1` store at 0x55dc**, which is exactly why sub 3/4 then answer 8.

### 9.3 Corrected reading of the mode-0 return

* Success is `0`; the flag is written only on the `w0 == 0` path.
* The observed `0xFEED0002` (log `return_value=-18022398`) is a **failure
  magic**, not an ACK: the resident code path can only yield
  `0xFEED0020` (built at `0x52e4: mov w2,#0x20; movk w2,#0xfeed,lsl16`) or a
  value bubbled up from `0x5200`/`0xbed0`/`0x27bc`; the stock cbd's accept
  table `{0x00FEED02,0x00FEED04,0xFEED0002}` merely tolerates it.
* Therefore the earlier "TZ echoes 8" and "mode 0 accepted" readings are both
  wrong: mode 0 failed, the flag stayed 0, and 8 is the constant "service
  disabled" code.

### 9.4 Verdict after live evidence

The CP power gate is a **software state machine inside the resident S-Boot**
(fully mapped in §2), not a firmware-authenticity verdict and not an
inaccessible Kinibi policy. It opens when the mode-0 request returns 0. The
CP images do carry signature descriptors that the secure world registers, so
*modifying* the CP image would be the wrong direction — but Linux only ever
needs to load the stock image unmodified.

Bypass candidates, in order:

1. **Fix the mode-0 geometry** (no keys, no exploit): pass a `size_main` that
   makes the second protected region end on the MAIN image's
   `shared_sigdata_t` (`0x2143a38` for the package image; the resident RADIO
   value `0x02141498`), or place the MAIN image so the descriptor is there
   when the request runs. Then the flag is set and `READ_CTRL`/`WRITE_CTRL`
   start working.
2. **Direct PMU write** to `0x10460030` (`CP_PWRON|CP_START = 0x0a`) after the
   mode-0 request, bypassing the flag entirely. Blocked for userspace by
   `CONFIG_DEVMEM=n` (`/dev/mem` absent) — needs a small module or a kernel
   patch, i.e. the next kernel build, not a flash of anything new.
3. Only if both fail: treat it as an EL3 policy that needs Samsung keys or an
   exploit (not supported by any evidence yet).

Also note for bring-up: use the **resident** RADIO firmware (88 MiB partition),
not `parity/firmware/modem.bin` — the package CP build is different.
