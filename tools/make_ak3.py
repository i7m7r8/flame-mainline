#!/usr/bin/env python3
"""Package a built flame-mainline kernel payload as a flashable AnyKernel3 zip.

Inputs are the two things a phone needs to boot this kernel and nothing
else: the shim payload the kernel job packs (`payload.bin` - EL1 shim +
Linux Image + flame DTB, the kernel section of flame-mainline-boot.img)
and the ROM's generic ramdisk (`ramdisk.img` from flame-stock, hash-checked
by the caller the same way the Attach step checks it).

What it does:
  * patches /init in the ramdisk with tools/patch_init_module_fatal.py
    (the module-load abort -> unconditional branch), exactly as the Attach
    step does, and extracts the patched /init as a standalone file;
  * stages the AnyKernel3 template (tools/ak3/template/), the customized
    anykernel.sh, the payload as `Image`, and the patched /init as
    `ramdisk/init` (AnyKernel3 copies ramdisk/ over the phone's ramdisk,
    so only /init is replaced and everything else stays the phone's own);
  * writes the zip (stored, deterministic order, fixed timestamps) and
    verifies it by re-reading it: the file list, and the sha256 of `Image`
    and `ramdisk/init` against the sources.

The zip flashes the CURRENT slot's boot partition only, keeps the phone's
live ramdisk, and does not touch vbmeta, vendor_boot, dtbo, or the other
slot. It carries the ROM's /init (3 bytes changed), so like the kernel
artifact it is published with a 1-day retention, not kept.

Self-contained apart from tools/patch_init_module_fatal.py, whose vendored
LZ4 and newc-cpio helpers are reused here so no extra package is needed.

  python3 tools/make_ak3.py --payload kernel-artifact/payload.bin \\
      --ramdisk "$RUNNER_TEMP/ramdisk.img" \\
      --out flame-mainline-ak3-<sha>.zip --sha <sha> --run <run number>
"""
import argparse
import hashlib
import os
import shutil
import struct
import sys
import tempfile
import zipfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, TOOLS)
import patch_init_module_fatal as pim  # noqa: E402  (vendored LZ4 + cpio)

ARM64_IMAGE_MAGIC = 0x644D5241  # "ARM\x64", u32 at 0x38 of the Image header
ZIP_DATE = (2026, 1, 1, 0, 0, 0)  # fixed, so rebuilds are byte-identical


def sha(b):
    return hashlib.sha256(b).hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--payload", required=True,
                    help="payload.bin from the kernel artifact")
    ap.add_argument("--ramdisk", required=True,
                    help="the ROM's generic ramdisk (flame-stock ramdisk.img)")
    ap.add_argument("--template", default=os.path.join(TOOLS, "ak3", "template"),
                    help="AnyKernel3 template dir (META-INF/ + tools/)")
    ap.add_argument("--anykernel", default=os.path.join(TOOLS, "ak3", "anykernel.sh"))
    ap.add_argument("--readme", default=os.path.join(TOOLS, "ak3", "README-FLASH.txt"))
    ap.add_argument("--out", required=True, help="zip to write")
    ap.add_argument("--sha", default="unknown", help="commit sha (full)")
    ap.add_argument("--run", default="0", help="CI run number")
    a = ap.parse_args()

    payload = open(a.payload, "rb").read()
    if len(payload) < 0x40 or struct.unpack_from("<I", payload, 0x38)[0] != ARM64_IMAGE_MAGIC:
        sys.exit(f"{a.payload}: no ARM64 Image magic at 0x38, not a kernel payload")
    if payload.rfind(b"SWEETLNX") < 0:
        sys.exit(f"{a.payload}: no SWEETLNX header, not a shim payload "
                 "(a raw Image without the shim will not boot on flame)")
    print(f"payload: {len(payload)} bytes, sha256 {sha(payload)}")

    raw = open(a.ramdisk, "rb").read()
    patched, lines, entry = pim.apply_to_image(raw, a.ramdisk)
    for line in lines:
        print(f"  {line}")
    cpio = (pim.lz4_frame_decompress(patched) if patched[:4] == pim.LZ4_LEGACY
            else patched)
    inits = [e for e in pim.cpio_walk(cpio) if e[0].lstrip("./") == "init"]
    if len(inits) != 1:
        sys.exit(f"patched ramdisk: expected exactly one init entry, found {len(inits)}")
    _, _, data_off, size = inits[0]
    init_bytes = cpio[data_off:data_off + size]
    site = entry["veto_va"] - pim.ELF_DELTA
    if init_bytes[site:site + 4] != entry["after"]:
        sys.exit("patched /init: veto site does not hold the unconditional branch")
    print(f"/init: {size} bytes, sha256 {sha(init_bytes)}, "
          f"veto at 0x{entry['veto_va']:x} is the branch")

    subs = {
        "{{SHA}}": a.sha,
        "{{SHA7}}": a.sha[:7],
        "{{RUN}}": a.run,
        "{{PAYLOAD_SHA}}": sha(payload),
        "{{INIT_SHA}}": sha(init_bytes),
    }

    def render(path):
        text = open(path, encoding="utf-8").read()
        for k, v in subs.items():
            text = text.replace(k, v)
        return text

    stage = tempfile.mkdtemp(prefix="ak3-stage-")
    try:
        for sub in ("META-INF", "tools"):
            shutil.copytree(os.path.join(a.template, sub),
                            os.path.join(stage, sub))
        open(os.path.join(stage, "anykernel.sh"), "w", encoding="utf-8").write(
            render(a.anykernel))
        open(os.path.join(stage, "Image"), "wb").write(payload)
        os.mkdir(os.path.join(stage, "ramdisk"))
        open(os.path.join(stage, "ramdisk", "init"), "wb").write(init_bytes)
        open(os.path.join(stage, "README-FLASH.txt"), "w", encoding="utf-8").write(
            render(a.readme))

        # Deterministic order; stored, so the 85 MB payload is not recompressed.
        names = []
        for root, dirs, files in os.walk(stage):
            dirs.sort()
            for f in sorted(files):
                names.append(os.path.relpath(os.path.join(root, f), stage))
        names.sort()
        exec_names = {"anykernel.sh",
                      "META-INF/com/google/android/update-binary"}
        exec_names |= {n for n in names if n.startswith("tools/")}
        with zipfile.ZipFile(a.out, "w", zipfile.ZIP_STORED) as z:
            for name in names:
                full = os.path.join(stage, name)
                info = zipfile.ZipInfo(name, date_time=ZIP_DATE)
                info.external_attr = (0o755 if name in exec_names else 0o644) << 16
                info.compress_type = zipfile.ZIP_STORED
                with open(full, "rb") as f:
                    z.writestr(info, f.read())
            # Directory entries for every ancestor, so the zip extracts
            # cleanly everywhere (intermediate dirs included).
            all_dirs = set()
            for n in names:
                parts = n.split("/")[:-1]
                for i in range(1, len(parts) + 1):
                    all_dirs.add("/".join(parts[:i]))
            for d in sorted(all_dirs):
                info = zipfile.ZipInfo(d + "/", date_time=ZIP_DATE)
                info.external_attr = 0o755 << 16
                z.writestr(info, b"")
    finally:
        shutil.rmtree(stage, ignore_errors=True)

    # Verify by re-reading the zip: file list, and both payloads by hash.
    with zipfile.ZipFile(a.out, "r") as z:
        bad = z.testzip()
        if bad is not None:
            sys.exit(f"{a.out}: corrupt entry {bad}")
        got = {n: z.read(n) for n in ("Image", "ramdisk/init")}
    if sha(got["Image"]) != sha(payload):
        sys.exit(f"{a.out}: Image inside the zip is not the payload")
    if sha(got["ramdisk/init"]) != sha(init_bytes):
        sys.exit(f"{a.out}: ramdisk/init inside the zip is not the patched /init")
    print(f"zip: {a.out} {os.path.getsize(a.out)} bytes, "
          f"sha256 {sha(open(a.out, 'rb').read())}")
    print("verified: Image and ramdisk/init inside the zip match their sources")


if __name__ == "__main__":
    main()
