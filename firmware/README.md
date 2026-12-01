# Firmware for Redmi 14C 5G (flame, SM4450) — mainline 7.3.6

Every file here is carried **verbatim** from Xiaomi's own stock firmware for
this exact device (proprietary_vendor_xiaomi_flame @ `0b2ed860`, plus the
fastboot ROM `flame_in_global_images_OS3.0.303.0.WGUINXM`). Nothing is
invented, nothing is taken from another device. Verify with:

    sha256sum -c SHA256SUMS

## Install path

The boot image carries kernel + ramdisk only. These blobs are loaded at
runtime from `/vendor/firmware` (or `firmware_mnt` on stock), so installing
the mainline build means copying this tree to `/vendor/firmware` preserving
the subdirectories (`qcom/`, `qcom/venus-5.4/`, `touch/`, `wifi/`,
`audio/`). The `panel/` and `sensors/` directories are **reference data**,
not loadable firmware — panel XMLs/QDCM calibration and sensor SSC JSONs
for driver/reference use only.

## What is here

- `qcom/` — Adreno GMU (`gmu_gen70000.bin`), SQE (`a630_sqe.fw`), signed
  zap shader (`gen6_3_26_0_zap.*`), QUP firmware (`qupfw.img`), camera ICP
  (`CAMERA_ICP.*`), VPU (`vpu20_*`), SIPA (`sipa.bin`).
- `qcom/venus-5.4/` — the whole Venus firmware family (base, 4 MB, 5 MB ×
  unsigned/ecdsa/v6/v6-rsa/v7/v7_3). The runtime loader's variant choice is
  **unconfirmed** — do not delete spares until it is confirmed on-device.
- `touch/` — per-panel-vendor touch firmware (FocalTech HKC, Novatek
  BOE/TXD/Xinli/XL7) + factory-test images and `Conf_MultipleTest.ini`.
- `wifi/` — flame-specific WCN3990 config overlay
  (`WCNSS_qcom_cfg_odm.ini`). The ath10k firmware itself (`firmware-6.bin`,
  flame `board-2.bin`, `wlanmdsp.mbn`) is NOT here — it comes from the
  fastboot ROM's firmware partitions (see below).
- `audio/` — ACDB calibration + mixer/resource-manager routing XMLs.

## What is NOT here (and why)

- `modem.mbn` / `mba.mbn`, `adsp.mbn`, `cdsp.mbn`, `slpi.mbn`,
  ath10k `firmware-6.bin` + flame `board-2.bin`, `wlanmdsp.mbn`,
  `WCNSS_qcom_wlan_nv*.bin`, BT `qca/*` — these live in the fastboot ROM
  (`modem.img`, `bluetooth.img`, `dsp.img`, `super.img` vendor firmware)
  and are carried from there, never invented.
- `CAMERA_ICP.*`, `vpu20_*`, `sipa.bin` have **no mainline driver in
  7.3.6** — they are carried for a future driver, not for a working
  feature today. Do not imply camera works because these files exist.
- No Xiaomi/TP-Link 5G RF tables or firmware, no USB RTL8832BU or 8852C
  blobs — different chips, never substitutes for this board.
