flame-mainline AnyKernel3 — Redmi 14C 5G (flame)
================================================
Kernel: Linux 7.3.6 mainline, CI run {{RUN}}, commit {{SHA}}
  Image (shim payload) sha256: {{PAYLOAD_SHA}}
  Patched /init sha256:       {{INIT_SHA}}
  (patched /init differs from the ROM's /init in exactly 3 bytes: the
   module-load abort instruction is now an unconditional branch)

What this zip does
------------------
- Replaces ONLY the kernel in the CURRENT slot's boot partition with the
  mainline payload (EL1 shim + Linux 7.3.6 Image + flame DTB).
- Replaces ONLY /init in the ramdisk with the patched one, so first-stage
  init does not abort when the 6.6 vendor modules fail to load.
- Keeps everything else in the ramdisk exactly as it is on the phone
  (including the KernelSU userspace parts).
- Does NOT touch vbmeta, vendor_boot, dtbo, or the other slot.

How to flash
------------
- From KernelSU Next (flash a zip) or a custom recovery. Flashes the
  CURRENT slot only.
- The other slot stays untouched as your way back. Do NOT flash both slots.
- vbmeta verification must already be off — it is, on a custom ROM that
  already runs KernelSU. If the phone refuses the image, that is the cause.

What to expect (report back in this order)
-------------------------------------------
1. Colour bars on the screen = the shim halted; count the bands, that is
   the halt code.
2. Panel text / boot animation = the kernel started.
3. Mi logo ~6s then reboot = the same failure as before.
4. Lock screen = it booted. WiFi, camera and audio are known-missing in
   this build; booting and working are two different things.

Revert
------
- Flash your stock boot.img (or the other slot) in fastboot, or restore
  the backup the installer keeps. AnyKernel3 keeps a backup of the
  replaced boot image.

Build notes
-----------
- Kernel payload = the kernel section of flame-mainline-boot.img from the
  same CI run (payload.bin = Image + flame dtb + shim).
- Patched /init = the 2026-11 ramdisk from the ROM's boot image, patched
  with tools/patch_init_module_fatal.py (--check passed).
- AnyKernel3 template: osm0sis/AnyKernel3 (see tools/ak3/README.md).
