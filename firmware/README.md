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
  (`WCNSS_qcom_cfg_odm.ini`, `WCNSS_qcom_cfg.ini`), supplicant configs
  (`wpa_supplicant*.conf`, `icm.conf`, `vendor_cmd.xml`), `wigig.ini`,
  and `wlanmdsp.otaupdate` (a 34-byte marker, not firmware — it points at
  `/data/vendor/firmware/wlanmdsp.mbn`, which is OTA-provisioned, not in
  the ROM). The ath10k firmware itself (`firmware-6.bin`, flame
  `board-2.bin`, `wlanmdsp.mbn`) is NOT here — see below.
- `audio/` — ACDB calibration + mixer/resource-manager routing XMLs.
- `modem.mdt` + `modem.b00`–`b30` (root) — modem firmware, carried
  2026-12-01 from the fastboot ROM's `NON-HLOS.bin` (FAT16 `image/`).
  The MSS PAS driver loads `modem.mdt`; `mba.mbn` does not exist in the
  ROM (the MDT loader is the path, no separate MBA).
- `adsp.mdt` + `adsp.b00`–`b41` (root) — ADSP firmware, same source.
  The ADSP PAS driver loads `adsp.mdt`.
- `adrastea/wpss.mdt` + `wpss.b00`–`b10` — WPSS firmware, same source.
  The WPSS PAS driver loads `adrastea/wpss.mdt` (vendor dtbo
  fragment@48 overrides the base DTB's `qca6750/wpss.mdt`).
- `wlan/fw/` — WCN3990 board data, same source: per-region `bd3f*.bin`
  (default `bd3950*`, China `bd3fcn*`, Global `bd3fgl*`, India `bd3fin*`,
  Japan `bd3fjp*`), `regdb.bin`, and the `bdwlan.*` board-data family
  (binary segments + text NV descriptors). The downstream icnss driver
  loads these from `wlan/fw/`; they are the board's RF calibration, not
  ath10k firmware.
- `qca/` — Bluetooth firmware from the fastboot ROM's `BTFM.bin`
  (FAT16 `image/`): `apbtfw10/11.tlv` + `apnv10/11.bin`,
  `crbtfw11/20/21.tlv` + `crnv11/20/21.bin`, `cmbtfw13.tlv` +
  `cmnv13/13s/13t.bin`. Three silicon-revision variants; the driver
  picks by the version it reads. `btqca.c` requests them as
  `qca/crbtfw21.tlv`, `qca/crnv21.bin`, etc.
- `qcom/a710_sqe.fw` + `a710_zap.*` — Adreno 710 firmware from the ROM's
  vendor image. Flame's GPU is Adreno 613 (`a630_sqe.fw`,
  `gen6_3_26_0_zap.*`); the a710 files are carried verbatim because the
  ROM ships them, not because this board uses them.

## What is NOT here (and why)

- `cdsp.mbn`, `slpi.mbn`, `wlanmdsp.mbn`, ath10k `firmware-6.bin` +
  flame `board-2.bin`, `WCNSS_qcom_wlan_nv*.bin` — **not in the fastboot
  ROM at all** (searched `NON-HLOS.bin`, `BTFM.bin`, `dspso.bin`,
  `super.img` vendor/system, `persist.img`): no `cdsp.*`, `slpi.*`,
  `mba.mbn`, `wlanmdsp.mbn`, `firmware-6.bin` or `board-2.bin` filename
  exists anywhere in the extracted ROM. `wlanmdsp.mbn` is expected at
  `/data/vendor/firmware/wlanmdsp.mbn` (OTA-provisioned, see
  `wifi/wlanmdsp.otaupdate`). CDSP/SLPI firmware and the ath10k blobs
  are a live-device pull only — never invented.
- `CAMERA_ICP.*`, `vpu20_*`, `sipa.bin` have **no mainline driver in
  7.3.6** — they are carried for a future driver, not for a working
  feature today. Do not imply camera works because these files exist.
- No Xiaomi/TP-Link 5G RF tables or firmware, no USB RTL8832BU or 8852C
  blobs — different chips, never substitutes for this board.
