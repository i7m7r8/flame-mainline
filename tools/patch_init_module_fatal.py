#!/usr/bin/env python3
"""Take the module-load abort out of the ROM's first stage, in the copy we ship.

Why this file exists. Android's first stage ends its module phase with
`LOG(FATAL) << "Failed to load kernel modules"`, and in the ROMs this port
targets that abort is unconditional on the load result: `FirstStageMain`
saves the `Modprobe::LoadListedModules()` result and tests that result alone
before falling through to the fatal. Our kernel has `CONFIG_MODULES=n`, so
every entry in `modules.load` fails with `-ENOSYS`, none are blocklisted,
and the abort is certain. `Insmod` forgives one errno only, EEXIST, which
does not apply.

The data-level escapes are closed, and by kernel code rather than opinion.
The first stage reads `/lib/modules/modules.load` out of the *vendor* half
of the initramfs, and ABL concatenates our generic half ahead of it, so the
vendor archive is unpacked last - and `clean_path()` in init/initramfs.c:333
resolves every conflict in favour of the later entry, unlinking or rmdir'ing
whatever we put there first. Writing an empty `modules.load` of our own, or
a `lib/modules` that is a file rather than a directory, therefore cannot
win. What *would* escape is `opendir("/lib/modules")` failing
(first_stage_init.cpp:232, an INFO line and no abort), but that needs the
vendor half gone, and the vendor half is also where the fstab that
first-stage mount needs lives.

So the change is one instruction, in the `/init` we already carry: turn
that test into the unconditional branch that its own true path takes, which
makes first stage continue exactly as if the modules had loaded. Nothing
else in `/init` reads the result. This is a real behaviour change and it is
meant to be visible: every driver flame needs is built into the Image, so
the module phase has nothing left to do, and a future ROM whose `/init`
differs is refused below rather than silently shipped half-patched.

Two binaries are known (see ROM-REPORT.md next to this file for the full
derivation of the second one):

* 2026-10 (`INIT_SIZE` 2763568): `FirstStageMain` tests the result in
  `w21` (`0x31b328 mov w21, w0`, `0x31b3f0 tbnz w21, #0, 0x31b408`)
  before falling through to the fatal at 0x31c960. Preserved verbatim
  from the original `tools/patch_init_module_fatal.py`; no 2026-10
  `/init` was on disk when the 2026-11 entry was added, so that path is
  unchanged and untested here.
* 2026-11 (`INIT_SIZE` 3356536, `/init` sha256
  `3d98a44f48ec140f8227e326f9895a8fb20235e32b694559b534038223b1b0d7`):
  `FirstStageMain` (`0x368084`, 0x358c bytes) calls
  `Modprobe::LoadListedModules()` (`0x3bd8b4`) at `0x36974c`, saves the
  result in `w27` (`0x369758 mov w27, w0`), and tests it exactly once,
  at `0x369820 tbnz w27, #0, 0x3698e8`. The first call's result (saved
  in `w25` at `0x3694ec`, copied to `w27` at `0x369504`) is dead: `w27`
  is overwritten at `0x369758` before any test. On failure with no
  console wanted (`FirstStageConsole()` false), the fall-through logs
  `LOG(FATAL)` (`LogSeverity` 6, first_stage_init.cpp:461) with the
  string `"Failed to load kernel modules"` (rodata VA `0x20b838`) and
  `~LogMessage` aborts (its abort gate is `severity == 6`); with a
  console wanted it logs `ERROR` `"Failed to load kernel modules,
  starting console"` and continues. Patching the `tbnz` to `b 0x3698e8`
  skips both failure logs and continues exactly where success goes.

Both binaries are static non-PIE with every LOAD segment at VA minus
file offset `0x200000`, so VA - `0x200000` is the file offset in both.

The bytes come from the ROM, so this runs where the ROM's bytes are: CI
runs it inside the "Attach the ROM's first stage" step, on the
hash-checked download, and hands the result to attach_rom_ramdisk.py
with --rom-ramdisk. A user attaching their own copy runs it the same
way, and may point it straight at their boot image - it reads the
ramdisk section out of a v3/v4 Android boot image too.

  python3 tools/patch_init_module_fatal.py boot.img -o ramdisk-patched.img
  python3 tools/attach_rom_ramdisk.py --boot <ci.img> \\
          --rom-ramdisk ramdisk-patched.img -o <final.img>

--check writes nothing and fails unless the archive already carries the
skip, so CI can assert it against the packed image it is about to
publish - the section is read back out of the Android boot header, which
is the same path a phone takes.

This file is self-contained: the LZ4-legacy and boot-image helpers it
needs are vendored below, copied verbatim from
`tools/mklz4legacy.py`, `tools/payload_extract.py` and
`tools/attach_rom_ramdisk.py` in the same tree, so it runs from any
directory and can be dropped into `tools/` as-is.
"""
import argparse
import hashlib
import struct
import sys

LZ4_LEGACY = b"\x02\x21\x4c\x18"

# One entry per /init this patch is derived for. `sha256` is the full
# sha256 of the /init binary (None where the original tool never recorded
# one); `veto_va` is the result-test instruction, `before` its bytes,
# `after` the unconditional branch to the test's own true target.
# Dispatch is by /init size, then sha256 (when known), then the bytes at
# the site: anything else is refused, never guessed.
KNOWN_INITS = (
    {
        "rom": "2026-10",
        "init_size": 2763568,
        "init_sha256": None,  # never recorded by the original tool
        "veto_va": 0x31B3F0,
        "veto_reg": "w21",
        "veto_target": 0x31B408,
        # tbnz w21, #0, 0x31b408  ->  b 0x31b408
        "before": bytes.fromhex("d5000037"),
        "after": bytes.fromhex("06000014"),
    },
    {
        "rom": "2026-11",
        "init_size": 3356536,
        "init_sha256": "3d98a44f48ec140f8227e326f9895a8fb20235e32b694559b534038223b1b0d7",
        "veto_va": 0x369820,
        "veto_reg": "w27",
        "veto_target": 0x3698E8,
        # tbnz w27, #0, 0x3698e8  ->  b 0x3698e8
        "before": bytes.fromhex("5b060037"),
        "after": bytes.fromhex("32000014"),
    },
)

# /init is static non-PIE; every LOAD segment maps VA - 0x200000 to its
# file offset (verified from the 2026-11 program headers; stated by the
# original tool for 2026-10).
ELF_DELTA = 0x200000


def sha(b):
    return hashlib.sha256(b).hexdigest()[:16]


# --- vendored from tools/mklz4legacy.py (verbatim) -----------------------
LZ4_BLOCK = 4 * 1024 * 1024


def lz4_literal_block(data):
    out = bytearray()
    n = len(data)
    if n >= 15:
        out.append(0xF0)
        rem = n - 15
        while rem >= 255:
            out.append(255)
            rem -= 255
        out.append(rem)
    else:
        out.append(n << 4)
    out += data
    return bytes(out)


def wrap(data):
    out = bytearray(b"\x02\x21\x4c\x18")
    for i in range(0, len(data), LZ4_BLOCK):
        blk = lz4_literal_block(data[i:i + LZ4_BLOCK])
        out += struct.pack("<I", len(blk)) + blk
    return bytes(out)


# --- vendored from tools/payload_extract.py (verbatim) -------------------
def lz4_block(src):
    out = bytearray()
    i = 0
    n = len(src)
    while i < n:
        tok = src[i]
        i += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        out += src[i:i + lit]
        i += lit
        if i >= n:
            break
        off = src[i] | (src[i + 1] << 8)
        i += 2
        ml = tok & 15
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(out) - off
        for k in range(ml):
            out.append(out[start + k])
    return bytes(out)


def lz4_frame_decompress(buf):
    if buf[:4] == b"\x02\x21\x4c\x18":  # legacy frame (Android ramdisks)
        i = 4
        out = bytearray()
        while True:
            size = int.from_bytes(buf[i:i + 4], "little")
            i += 4
            if size == 0:
                break
            out += lz4_block(buf[i:i + size])
            i += size
        return bytes(out)
    if buf[:4] != b"\x04\x22\x4d\x18":
        raise ValueError("not an lz4 frame")
    i = 4
    flg = buf[i]
    i += 2  # FLG, BD
    if flg & 0x08:
        i += 8
    if flg & 0x01:
        i += 4
    i += 1  # header checksum
    out = bytearray()
    while True:
        size = int.from_bytes(buf[i:i + 4], "little")
        i += 4
        if size == 0:
            break
        if size & 0x80000000:
            out += buf[i:i + (size & 0x7FFFFFFF)]
            i += size & 0x7FFFFFFF
        else:
            out += lz4_block(buf[i:i + size])
            i += size
    return bytes(out)


# --- vendored from tools/attach_rom_ramdisk.py (verbatim, read_boot) -----
PAGE = 4096
HDR_OFF = {
    "kernel_size": 8,
    "ramdisk_size": 12,
    "os_version": 16,
    "header_size": 20,
    "header_version": 40,
    "cmdline": 44,
}


def pageup(n):
    return (n + PAGE - 1) // PAGE * PAGE


def read_boot(path):
    """Return (kernel_bytes, ramdisk_bytes, os_version, cmdline) from a v3/v4 image."""
    data = open(path, "rb").read()
    if data[:8] != b"ANDROID!":
        sys.exit(f"{path}: not an Android boot image (magic {data[:8]!r})")
    u = lambda key: struct.unpack_from("<I", data, HDR_OFF[key])[0]  # noqa: E731
    ks, rs = u("kernel_size"), u("ramdisk_size")
    hv, hs = u("header_version"), u("header_size")
    if hv not in (3, 4):
        sys.exit(f"{path}: header v{hv}, this script only knows v3 and v4")
    if not 0 < hs <= PAGE:
        sys.exit(f"{path}: header_size {hs} does not fit in the first page")
    if len(data) < PAGE + pageup(ks) + pageup(rs):
        sys.exit(f"{path}: truncated, {len(data)} bytes cannot hold kernel {ks} + ramdisk {rs}")
    cmdline = data[HDR_OFF["cmdline"]:HDR_OFF["cmdline"] + 1536].split(b"\0")[0]
    return (data[PAGE:PAGE + ks],
            data[PAGE + pageup(ks):PAGE + pageup(ks) + rs],
            u("os_version"),
            cmdline.decode("utf8", "replace"))


def cpio_walk(cpio):
    """Yield (name, header_offset, data_offset, size) for each newc entry."""
    i = 0
    while cpio[i:i + 6] in (b"070701", b"070702"):
        # The 13 hex fields start right after the 6-byte magic, at offset 6
        # *of this header*, so every read is relative to i.
        field = lambda idx: int(cpio[i + 6 + idx * 8:i + 14 + idx * 8], 16)  # noqa: E731
        size, namesize = field(6), field(11)
        name = cpio[i + 110:i + 110 + namesize - 1].decode("utf8", "replace")
        data = i + 110 + namesize + ((4 - ((110 + namesize) & 3)) & 3)
        yield name, i, data, size
        if name == "TRAILER!!!":
            return
        i = data + size + ((4 - (size & 3)) & 3)


def apply_to_image(raw, tag):
    """Take the module-load abort out of the /init inside a generic ramdisk.

    raw is the ramdisk section as bytes: an LZ4 legacy frame or a bare newc cpio.
    Returns (bytes safe to pack, lines saying what happened). Refuses by raising
    SystemExit, which is what a build step wants: a run that cannot identify the
    /init these addresses belong to must fail rather than ship a first stage that
    aborts. Idempotent, so a pipeline may run it over its own output.
    """
    compressed = raw[:4] == LZ4_LEGACY
    cpio = lz4_frame_decompress(raw) if compressed else raw

    if cpio[:6] not in (b"070701", b"070702"):
        sys.exit(f"{tag}: neither an LZ4 legacy frame nor a newc cpio "
                 f"(starts {cpio[:8]!r})")

    inits = [e for e in cpio_walk(cpio) if e[0].lstrip("./") == "init"]
    if len(inits) != 1:
        sys.exit(f"{tag}: found {len(inits)} entries named init, expected 1")
    _, _, data_off, size = inits[0]

    known = [k for k in KNOWN_INITS if k["init_size"] == size]
    if not known:
        sizes = ", ".join(f'{k["init_size"]} ({k["rom"]})' for k in KNOWN_INITS)
        sys.exit(f"{tag}: /init is {size} bytes, not one of the known sizes "
                 f"{sizes}; the patch addresses are per-binary and this ROM "
                 "is another build - re-derive with derive_init_patch.py, "
                 "do not guess")
    entry = known[0]
    init_bytes = cpio[data_off:data_off + size]
    if entry["init_sha256"] is not None:
        # Accept the pristine binary AND the already-patched one: patching
        # changes /init's sha, so requiring the pristine hash would make
        # --check and idempotent re-runs refuse their own output.
        site = entry["veto_va"] - ELF_DELTA
        patched_init = (init_bytes[:site] + entry["after"] +
                        init_bytes[site + 4:])
        ok_shas = {entry["init_sha256"],
                   hashlib.sha256(patched_init).hexdigest()}
        got = hashlib.sha256(init_bytes).hexdigest()
        if got not in ok_shas:
            sys.exit(f"{tag}: /init is {size} bytes like the {entry['rom']} "
                     f"binary but sha256 {got} matches neither its pristine "
                     f"nor its patched hash; refusing to patch a different "
                     "build of the same size")

    va = entry["veto_va"]
    before, after = entry["before"], entry["after"]
    off = data_off + (va - ELF_DELTA)
    here = cpio[off:off + 4]
    already = here == after
    if already:
        lines = [f"{tag}: already patched ({entry['rom']} /init, 0x{va:x} is "
                 "the unconditional branch)"]
    elif here != before:
        sys.exit(f"{tag}: 0x{va:x} holds {here.hex()}, not the "
                 f"{entry['veto_reg']} test {before.hex()} this patch "
                 f"expects for the {entry['rom']} /init; refusing to guess")
    else:
        cpio = cpio[:off] + after + cpio[off + 4:]
        lines = []

    original = cpio if already else (cpio[:off] + before + cpio[off + 4:])
    diff = sum(1 for x, y in zip(cpio, original) if x != y)

    # Everything but those four bytes has to be the archive we were given.
    if compressed:
        out = wrap(cpio)
        if lz4_frame_decompress(out) != cpio:
            sys.exit(f"{tag}: re-framed archive does not read back identically")
    else:
        out = cpio

    lines.insert(0, f"/init at ramdisk offset 0x{off:x} (VA 0x{va:x}, "
                    f"{entry['rom']} ROM)")
    lines.append(f"  {before.hex()} -> {after.hex()}"
                 f"   tbnz {entry['veto_reg']},#0 -> b, so a failed vendor "
                 "insmod no longer aborts")
    lines.append(f"  archive differs in {diff} byte(s), as expected")
    lines.append(f"  ramdisk {sha(raw)} -> {sha(out)}  "
                 f"({len(raw)} -> {len(out)} bytes"
                 f"{', re-framed literal-only, so larger' if compressed and len(out) > len(raw) else ''})")
    return out, lines, entry


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src", help="the ROM's generic ramdisk (LZ4 legacy or cpio), "
                                "or the ROM's boot image to take it from")
    ap.add_argument("-o", "--out", help="where to write the patched ramdisk")
    ap.add_argument("--check", action="store_true",
                    help="write nothing and fail unless the archive already has the "
                         "skip: what a build step asserts about its own output")
    a = ap.parse_args()

    if a.check and not a.out:
        a.out = "/dev/null"

    raw = open(a.src, "rb").read()
    tag = a.src
    if raw[:8] == b"ANDROID!":
        _, ramdisk_section, _, _ = read_boot(a.src)
        raw, tag = ramdisk_section, f"{a.src} ramdisk section"
        print(f"{a.src}: v3/v4 boot image, taking its {len(raw)}-byte ramdisk")

    patched, lines, entry = apply_to_image(raw, tag)
    report = "\n".join(lines)

    if a.check:
        if "already patched" not in report:
            sys.exit(f"{tag}: /init still tests the module result at "
                     f"0x{entry['veto_va']:x}, so this image aborts in first stage and "
                     "never reaches second stage")
        print(f"{tag}: checked, not written; "
              f"0x{entry['veto_va']:x} is the unconditional branch")
        return

    if not a.out:
        sys.exit("no -o and no --check: refusing to patch into the void")
    open(a.out, "wb").write(patched)

    print(f"{a.out}: {lines[0]}")
    for line in lines[1:]:
        print(line)
    print(f"  next: python3 tools/attach_rom_ramdisk.py --boot <ci.img> "
          f"--rom-ramdisk {a.out} -o <final.img>")


if __name__ == "__main__":
    main()
