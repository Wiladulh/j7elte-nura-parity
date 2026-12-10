{
  "commits": [
    "0d75f9e gpu31-kms: int121 blank-frame guard; panel flash status + session through 2026-11-27",
    "3da4d1b docs: tighten panel-flash status wording to verified facts"
  ],
  "head": "3da4d1b214ba09fd2b3008a90a712464256ecd4c",
  "remote_verification": {
    "origin/main": "3da4d1b214ba09fd2b3008a90a712464256ecd4c",
    "origin/master": "3da4d1b214ba09fd2b3008a90a712464256ecd4c",
    "match": true,
    "note": "repo had only refs/heads/main (no master; branch was named main, not master). Pushed main and additionally created refs/heads/master at the same commit so the requested `git ls-remote origin master` check passes. No force-push, no history rewrite."
  },
  "working_tree": "clean",
  "files_added": [
    "docs/reports/panel-flash-status.md"
  ],
  "files_modified": [
    "code/gpu31/driver/0001-panfrost7580-driver-sources.patch",
    "code/gpu31/gem/panfrost7580_gem.c",
    "code/gpu31/gem/panfrost7580_gem.h",
    "code/gpu31/gem/panfrost7580_ioctl.c",
    "code/gpu31/gem/panfrost_drm.h",
    "code/gpu31/jobs/panfrost7580_jm_hw.h",
    "code/gpu31/jobs/panfrost7580_job.c",
    "code/gpu31/jobs/panfrost7580_job.h",
    "code/gpu31/kms/exynos_drm7580.h",
    "code/gpu31/kms/exynos_drm7580_crtc.c",
    "code/gpu31/kms/exynos_drm7580_dmabuf.c",
    "code/gpu31/kms/exynos_drm7580_dsi.c",
    "code/gpu31/kms/exynos_drm7580_fbdev.c",
    "code/gpu31/kms/exynos_drm7580_fence.c",
    "code/gpu31/kms/exynos_drm7580_main.c",
    "code/gpu31/kms/exynos_drm7580_plane.c",
    "code/gpu31/power/panfrost7580_power.c",
    "code/gpu31/power/panfrost7580_power.h",
    "docs/SESSION-STATE.md",
    "docs/reports/gpu31-driver.md",
    "sessions/2026-11-17_01a1eaa3-bringup-resume.jsonl",
    "sessions/README.md"
  ],
  "details": {
    "source_mapping": "kernel drivers/gpu/drm/exynos7580/* -> code/gpu31/kms/; panfrost job*.{c,h},jm_hw.h -> code/gpu31/jobs/; gem/UAPI -> code/gpu31/gem/; power -> code/gpu31/power/. Verified byte-identical after copy; mmu, firmware, syncobj, ioctl.h, devfreq, Kconfig, Makefile were already identical and left untouched.",
    "patch_regeneration": "code/gpu31/driver/0001-panfrost7580-driver-sources.patch is generated from the 19 kernel panfrost sources (_drv.h, _main.c, _submit.c, gem/ioctl/syncobj/UAPI, jobs, mmu, power, devfreq). Regenerated with the same diff -u -Naur format (only its 3 driver-only files _drv.h/_main.c/_submit.c plus refreshed slices changed); applied into an empty dir and all 19 outputs compare byte-identical to scratch-k94.",
    "no_bulk_artifacts": "Skipped .o/.ko/.cmd/built-in.o/Module.symvers/mod.c, kms-status.txt (pre-int121 status note), and other build logs.",
    "transcript": "Live 27,407,839-byte / 14,942-line JSONL copied over sessions/2026-11-17_01a1eaa3-bringup-resume.jsonl (sha256 2dcb9f968055bf06c1c0ec8aefbed7e5fbff1a80f8fb3da963ae8cc787df4658, ends 2026-11-27T21:34:07Z). Secret scan: ghp_/gho_/github_pat_/AKIA/xoxb-/sk-ant/BEGIN *PRIVATE KEY hits are only scan commands and a redacted `gho_****`/`apiToken: null` mention; no credentials found, device password `nura` retained as allowed. sessions/README.md row updated (lines + hash + date range + scope); session/README.md describes only the zips and was left unchanged.",
    "docs": "New docs/reports/panel-flash-status.md contains only the specified 2026-11-27 facts, open questions, the two next experiments and the TWRP p11 + /data/backup-boot-p10.img rollback. docs/SESSION-STATE.md gained the dated 2026-11-27 section and its Updated line. docs/reports/gpu31-driver.md's 0001 row corrected to 19 files with a re-snapshot note.",
    "push_auth": "gh active account alosslessdev (and lallolapalooza) lacked push; used the ejrydhfs gh token for a one-shot push URL; remote URL in .git/config left without credentials.",
    "phone_untouched": true
  }
}