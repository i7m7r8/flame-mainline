# tools/ak3/ — AnyKernel3 packaging for flame-mainline

## What lives here

- `template/` — the AnyKernel3 installer template, verbatim from
  [osm0sis/AnyKernel3](https://github.com/osm0sis/AnyKernel3) (master,
  2026-10-27): `META-INF/` (the recovery update-binary + updater-script)
  and `tools/` (ak3-core.sh, magiskboot, busybox and the other installer
  binaries), plus its LICENSE. Only the template's own `anykernel.sh` is
  NOT used — ours is `anykernel.sh` next to this file, customized for
  flame (devicecheck flame/flame_in, slot device, current slot only).
- `anykernel.sh` — the installer script, with `{{RUN}}` / `{{SHA7}}`
  placeholders that `tools/make_ak3.py` fills in per build.
- `README-FLASH.txt` — the flash instructions shipped inside the zip,
  with `{{SHA}}`, `{{RUN}}`, `{{PAYLOAD_SHA}}`, `{{INIT_SHA}}`
  placeholders filled in per build.
- `make_ak3.py` lives one level up, in `tools/`, because it also drives
  `tools/patch_init_module_fatal.py`.

## Why the template is committed, not downloaded at build time

The zip must be buildable from this repo alone: a download of the
template at CI time would make every kernel build depend on an unrelated
repository being up, and the template's installer binaries are the part
that actually flashes the phone, so they are pinned here like the ROCKNIX
patch ref is pinned. 5 MB in a repo that already carries 255 MB of
firmware is a fair price for that.

## How the zip is made

`tools/make_ak3.py` (run by the `package-ak3` job in
`.github/workflows/kernel.yml`): it takes the kernel job's `payload.bin`
and the hash-checked `ramdisk.img` from flame-stock, patches /init,
extracts the patched /init, stages template + anykernel.sh + payload as
`Image` + patched /init as `ramdisk/init`, and writes the zip (stored,
deterministic order, fixed timestamps), then re-reads it and verifies
both payloads by sha256. The zip is uploaded as the
`flame-mainline-ak3-<sha>` artifact with a 1-day retention, because it
carries the ROM's /init (3 bytes changed).

## What the installer is allowed to do on the phone

Read `tools/ak3-core.sh` before changing `anykernel.sh`: the payload is
copied verbatim as the new kernel (no mkbootimg/elftool in the template,
so the repack path is a plain replace; the Magisk branch is skipped
because the ramdisk is KernelSU, not Magisk; the KernelSU branch is
skipped because `do.modules=0` and `do.systemless=0`), and the zip's
`ramdisk/` directory is copied over the phone's unpacked ramdisk, so
only /init is replaced. No separate `dtb` file is shipped: the DTB is
embedded in the payload and the shim enters the kernel with x0 = our DTB.
