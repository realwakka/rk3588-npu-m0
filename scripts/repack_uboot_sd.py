#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Repack an existing RK3588 mainline/Armbian SD u-boot-rockchip.bin by replacing
only the TF-A BL31 (atf-*) segments inside the u-boot.itb FIT image while
keeping idbloader (TPL+SPL), u-boot-nodtb.bin, and all board DTBs byte-identical.
"""

import argparse
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile


ITB_OFFSET = 0x7F8000  # Sector 16320 from start of u-boot-rockchip.bin (disk LBA 16384)


def parse_fit_dts(dts_text: str):
    """Parse image metadata (data-offset, data-size, description, load, entry, type)
    and configuration nodes from a decompiled FIT header DTS."""
    images = {}
    img_block = re.search(r"images\s*\{(.*?)\n\t\};", dts_text, re.S)
    if not img_block:
        raise RuntimeError("Could not find images {} block in FIT header")

    for m in re.finditer(r"\n\t\t([a-zA-Z0-9_.-]+)\s*\{(.*?)\n\t\t\};", img_block.group(1), re.S):
        name, body = m.group(1), m.group(2)
        info = {}
        for key in ("data-offset", "data-size", "load", "entry"):
            km = re.search(rf"\b{key}\s*=\s*<0x([0-9a-fA-F]+)>", body)
            if km:
                info[key] = int(km.group(1), 16)
        for key in ("description", "type", "os", "arch", "compression"):
            km = re.search(rf'\b{key}\s*=\s*"([^"]+)"', body)
            if km:
                info[key] = km.group(1)
        images[name] = info

    cfg_block = re.search(r"configurations\s*\{(.*?)\n\t\};", dts_text, re.S)
    if not cfg_block:
        raise RuntimeError("Could not find configurations {} block in FIT header")

    default_cfg = "config-1"
    dm = re.search(r'default\s*=\s*"([^"]+)"', cfg_block.group(1))
    if dm:
        default_cfg = dm.group(1)

    configs = []
    for m in re.finditer(r"\n\t\t([a-zA-Z0-9_.-]+)\s*\{(.*?)\n\t\t\};", cfg_block.group(1), re.S):
        name, body = m.group(1), m.group(2)
        cfg = {"name": name}
        for key in ("description", "firmware", "fdt"):
            km = re.search(rf'\b{key}\s*=\s*"([^"]+)"', body)
            if km:
                cfg[key] = km.group(1)
        cm = re.search(r"\bcompatible\s*=\s*([^;]+);", body)
        if cm:
            cfg["compatible"] = cm.group(1).strip()
        configs.append(cfg)

    return images, default_cfg, configs


def extract_bl31_segments(elf_path: str, work_dir: str):
    """Extract PT_LOAD segments with filesz > 0 from a 64-bit little-endian bl31.elf."""
    elf = open(elf_path, "rb").read()
    if elf[:4] != b"\x7fELF" or elf[4] != 2 or elf[5] != 1:
        raise RuntimeError(f"{elf_path} is not a 64-bit little-endian ELF")

    e_entry, e_phoff = struct.unpack_from("<QQ", elf, 24)
    e_phentsize, e_phnum = struct.unpack_from("<HH", elf, 54)
    segments = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, _flags, p_offset, _vaddr, p_paddr, p_filesz, _memsz, _align = (
            struct.unpack_from("<IIQQQQQQ", elf, off)
        )
        if p_type == 1 and p_filesz > 0:
            idx = len(segments) + 1
            seg_path = os.path.join(work_dir, f"atf-{idx}.bin")
            data = elf[p_offset : p_offset + p_filesz]
            open(seg_path, "wb").write(data)
            segments.append((f"atf-{idx}", p_paddr, seg_path, len(data), hashlib.sha256(data).hexdigest()))
    if not segments:
        raise RuntimeError("No PT_LOAD segments found in bl31.elf")
    if segments[0][1] != e_entry:
        raise RuntimeError(f"BL31 entry {hex(e_entry)} != first PT_LOAD paddr {hex(segments[0][1])}")
    return e_entry, segments


def main():
    ap = argparse.ArgumentParser(description="Repack RK3588 u-boot-rockchip.bin with custom TF-A bl31.elf")
    ap.add_argument("--orig-uboot", required=True, help="Path to stock u-boot-rockchip.bin")
    ap.add_argument("--bl31-elf", required=True, help="Path to patched TF-A bl31.elf")
    ap.add_argument("--output", required=True, help="Output path for repacked u-boot-rockchip.bin")
    args = ap.parse_args()

    orig = open(args.orig_uboot, "rb").read()
    if orig[:4] != b"RKNS":
        raise RuntimeError("Input does not start with RKNS idbloader magic")
    if len(orig) <= ITB_OFFSET or orig[ITB_OFFSET : ITB_OFFSET + 4] != b"\xd0\x0d\xfe\xed":
        raise RuntimeError(f"Expected FIT FDT magic at offset {hex(ITB_OFFSET)}")

    itb = orig[ITB_OFFSET:]
    hdr_size = struct.unpack(">I", itb[4:8])[0]

    with tempfile.TemporaryDirectory(prefix="rk3588-repack-") as work:
        hdr_dtb = os.path.join(work, "orig-fit-hdr.dtb")
        open(hdr_dtb, "wb").write(itb[:hdr_size])
        dts_text = subprocess.check_output(
            ["dtc", "-I", "dtb", "-O", "dts", hdr_dtb], stderr=subprocess.DEVNULL
        ).decode()

        images, default_cfg, configs = parse_fit_dts(dts_text)
        e_entry, atf_segs = extract_bl31_segments(args.bl31_elf, work)

        # Extract non-ATF payloads (u-boot and fdt-*) byte-for-byte
        kept_nodes = []
        for name, info in images.items():
            if name.startswith("atf-"):
                continue
            off, sz = info["data-offset"], info["data-size"]
            blob = itb[hdr_size + off : hdr_size + off + sz]
            if len(blob) != sz:
                raise RuntimeError(f"Truncated payload for {name}")
            out_path = os.path.join(work, f"{name}.bin")
            open(out_path, "wb").write(blob)
            kept_nodes.append((name, info, out_path))

        # Assemble ITS description
        lines = [
            "/dts-v1/;",
            "",
            "/ {",
            '\tdescription = "FIT image for U-Boot with patched TF-A BL31 (NPU_M0)";',
            "\t#address-cells = <1>;",
            "",
            "\timages {",
        ]

        # Emit u-boot first, then atf-*, then fdt-*
        def emit_kept(name, info, path):
            lines.append(f"\t\t{name} {{")
            lines.append(f'\t\t\tdescription = "{info.get("description", name)}";')
            lines.append(f'\t\t\tdata = /incbin/("{path}");')
            lines.append(f'\t\t\ttype = "{info["type"]}";')
            if "os" in info:
                lines.append(f'\t\t\tos = "{info["os"]}";')
            if "arch" in info:
                lines.append(f'\t\t\tarch = "{info["arch"]}";')
            lines.append(f'\t\t\tcompression = "{info.get("compression", "none")}";')
            if "load" in info:
                lines.append(f'\t\t\tload = <{hex(info["load"])}>;')
            if "entry" in info:
                lines.append(f'\t\t\tentry = <{hex(info["entry"])}>;')
            lines.append('\t\t\thash { algo = "sha256"; };')
            lines.append("\t\t};")

        for name, info, path in kept_nodes:
            if name == "u-boot":
                emit_kept(name, info, path)

        for idx, (seg_name, paddr, seg_path, seg_sz, seg_sha) in enumerate(atf_segs):
            print(f"[BL31] {seg_name}: load={hex(paddr)} size={hex(seg_sz)} sha256={seg_sha[:16]}...")
            lines.append(f"\t\t{seg_name} {{")
            lines.append('\t\t\tdescription = "ARM Trusted Firmware";')
            lines.append(f'\t\t\tdata = /incbin/("{seg_path}");')
            lines.append('\t\t\ttype = "firmware";')
            lines.append('\t\t\tos = "arm-trusted-firmware";')
            lines.append('\t\t\tarch = "arm64";')
            lines.append('\t\t\tcompression = "none";')
            lines.append(f"\t\t\tload = <{hex(paddr)}>;")
            if idx == 0:
                lines.append(f"\t\t\tentry = <{hex(e_entry)}>;")
            lines.append('\t\t\thash { algo = "sha256"; };')
            lines.append("\t\t};")

        for name, info, path in kept_nodes:
            if name != "u-boot":
                emit_kept(name, info, path)

        lines.append("\t};")
        lines.append("")
        lines.append("\tconfigurations {")
        lines.append(f'\t\tdefault = "{default_cfg}";')

        loadables = ['"u-boot"'] + [f'"{s[0]}"' for s in atf_segs[1:]]
        loadables_str = ", ".join(loadables)

        for cfg in configs:
            lines.append(f'\t\t{cfg["name"]} {{')
            if "description" in cfg:
                lines.append(f'\t\t\tdescription = "{cfg["description"]}";')
            if "compatible" in cfg:
                lines.append(f'\t\t\tcompatible = {cfg["compatible"]};')
            lines.append(f'\t\t\tfirmware = "{atf_segs[0][0]}";')
            lines.append(f"\t\t\tloadables = {loadables_str};")
            if "fdt" in cfg:
                lines.append(f'\t\t\tfdt = "{cfg["fdt"]}";')
            lines.append("\t\t};")

        lines.append("\t};")
        lines.append("};")

        its_path = os.path.join(work, "custom-u-boot.its")
        itb_path = os.path.join(work, "custom-u-boot.itb")
        open(its_path, "w").write("\n".join(lines) + "\n")

        subprocess.check_call(["mkimage", "-E", "-B", "0x200", "-f", its_path, itb_path])

        new_itb = open(itb_path, "rb").read()
        out_data = orig[:ITB_OFFSET] + new_itb
        open(args.output, "wb").write(out_data)

        sha = hashlib.sha256(out_data).hexdigest()
        sectors = (len(out_data) + 511) // 512
        print(f"Wrote {args.output}: {len(out_data)} bytes ({sectors} sectors), sha256={sha}")


if __name__ == "__main__":
    sys.exit(main())
