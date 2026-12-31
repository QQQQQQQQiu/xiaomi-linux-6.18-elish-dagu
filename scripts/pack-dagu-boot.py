#!/usr/bin/env python3
"""
Android boot image helper for XiaoMi Pad 5 Pro 12.4 (dagu) AOSP builds.

Supports:
  * repack-boot: replace the kernel in an existing boot image (v3/v4 AOSP
    boot.img), preserving the ROM ramdisk, os_version and header version.
  * pack-boot: build a standalone boot image v3/v4 from Image.gz (+ optional
    ramdisk).  Useful when no base AOSP boot image is supplied; AOSP normally
    needs the ROM ramdisk, so production use should repack a base image.
  * repack-vendor-boot: replace the DTB in an Android vendor_boot image v3.
  * verify: sanity check a boot image.

Pure Python (no mkbootimg / unpack_bootimg dependency) so it runs on the
GitHub Actions runner without Android build-tools.
"""

import argparse
import os
import struct
import sys

BOOT_MAGIC = b"ANDROID!"
VNDR_MAGIC = b"VNDRBOOT"
BOOT_PAGE_SIZE = 4096
V3_HEADER_SIZE = 1580
V4_HEADER_SIZE = 1584


def align_up(value: int, page: int) -> int:
    return ((value + page - 1) // page) * page


def read_boot(path: str) -> dict:
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != BOOT_MAGIC:
        raise ValueError(f"{path}: not an Android boot image (magic={data[:8]!r})")
    kernel_size, ramdisk_size, os_version, header_size = struct.unpack_from("<4I", data, 8)
    header_version = struct.unpack_from("<I", data, 40)[0]
    if header_version not in (3, 4):
        raise ValueError(
            f"{path}: unsupported boot header version {header_version} (only v3/v4)"
        )
    page = BOOT_PAGE_SIZE
    cmdline = data[44:44 + min(1536, header_size - 44)].split(b"\x00", 1)[0].decode("utf-8", "replace")
    kernel_off = align_up(header_size, page)
    kernel = data[kernel_off:kernel_off + kernel_size]
    ramdisk_off = kernel_off + align_up(kernel_size, page)
    ramdisk = data[ramdisk_off:ramdisk_off + ramdisk_size]
    return {
        "data": data,
        "kernel_size": kernel_size,
        "ramdisk_size": ramdisk_size,
        "os_version": os_version,
        "header_size": header_size,
        "header_version": header_version,
        "cmdline": cmdline,
        "kernel": kernel,
        "ramdisk": ramdisk,
        "signature_size": struct.unpack_from("<I", data, 1580)[0] if header_version == 4 else 0,
    }


def build_header(version: int, kernel_size: int, ramdisk_size: int,
                 os_version: int, cmdline: str) -> bytearray:
    header_size = V4_HEADER_SIZE if version == 4 else V3_HEADER_SIZE
    header = bytearray(BOOT_PAGE_SIZE)
    header[0:8] = BOOT_MAGIC
    struct.pack_into("<4I", header, 8, kernel_size, ramdisk_size,
                     os_version, header_size)
    struct.pack_into("<I", header, 40, version)
    raw = cmdline.encode("utf-8")
    if len(raw) >= 1536:
        raise ValueError("boot cmdline exceeds 1536 bytes")
    header[44:44 + len(raw)] = raw
    if version == 4:
        struct.pack_into("<I", header, 1580, 0)  # signature_size
    return header


def write_boot(path: str, header: bytearray, kernel: bytes, ramdisk: bytes) -> None:
    kpad = b"\x00" * (align_up(len(kernel), BOOT_PAGE_SIZE) - len(kernel))
    rpad = b"\x00" * (align_up(len(ramdisk), BOOT_PAGE_SIZE) - len(ramdisk))
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "wb") as f:
        f.write(bytes(header) + kernel + kpad + ramdisk + rpad)
    print(f"[boot] wrote {path}: header=v{struct.unpack_from('<I', header, 40)[0]} "
          f"kernel={len(kernel)} B ramdisk={len(ramdisk)} B")


def cmd_repack_boot(args: argparse.Namespace) -> None:
    info = read_boot(args.base)
    with open(args.kernel, "rb") as f:
        kernel = f.read()
    if args.cmdline is not None:
        cmdline = (info["cmdline"] + " " + args.cmdline).strip() if args.append_cmdline else args.cmdline
    else:
        cmdline = info["cmdline"]
    header = build_header(info["header_version"], len(kernel), len(info["ramdisk"]),
                          info["os_version"], cmdline)
    # preserve unknown/reserved fields of the original header
    header[24:40] = info["data"][24:40]
    write_boot(args.out, header, kernel, info["ramdisk"])


def cmd_pack_boot(args: argparse.Namespace) -> None:
    version = args.header_version
    with open(args.kernel, "rb") as f:
        kernel = f.read()
    ramdisk = b""
    if args.ramdisk:
        with open(args.ramdisk, "rb") as f:
            ramdisk = f.read()
    header = build_header(version, len(kernel), len(ramdisk), args.os_version, args.cmdline or "")
    write_boot(args.out, header, kernel, ramdisk)


# ---------------------------------------------------------------------------
# vendor_boot v3 (dtb replacement)
# ---------------------------------------------------------------------------

def read_vendor_boot_v3(path: str) -> dict:
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != VNDR_MAGIC:
        raise ValueError(f"{path}: not a vendor_boot image (magic={data[:8]!r})")
    header_version, page_size, kernel_addr, ramdisk_addr, vram_size = struct.unpack_from("<5I", data, 8)
    if header_version != 3:
        raise ValueError(f"{path}: unsupported vendor_boot version {header_version} (only v3)")
    cmdline = data[28:2076].split(b"\x00", 1)[0].decode("utf-8", "replace")
    tags_addr = struct.unpack_from("<I", data, 2076)[0]
    name = data[2080:2096]
    header_size, dtb_size, dtb_addr = struct.unpack_from("<IIQ", data, 2096)
    vram_off = align_up(header_size, page_size)
    vram = data[vram_off:vram_off + vram_size]
    dtb_off = vram_off + align_up(vram_size, page_size)
    dtb = data[dtb_off:dtb_off + dtb_size]
    return {
        "header_version": header_version, "page_size": page_size,
        "kernel_addr": kernel_addr, "ramdisk_addr": ramdisk_addr,
        "vram_size": vram_size, "cmdline": cmdline, "tags_addr": tags_addr,
        "name": name, "header_size": header_size, "dtb_size": dtb_size,
        "dtb_addr": dtb_addr, "vram": vram, "dtb": dtb,
    }


def cmd_repack_vendor_boot(args: argparse.Namespace) -> None:
    info = read_vendor_boot_v3(args.base)
    with open(args.dtb, "rb") as f:
        dtb = f.read()
    if dtb[:4] != b"\xd0\x0d\xfe\xed":
        raise ValueError(f"{args.dtb}: not a flattened device tree")
    page = info["page_size"]
    cmdline = info["cmdline"]
    if args.append_cmdline:
        cmdline = (cmdline + " " + args.append_cmdline).strip()
    raw_cmd = cmdline.encode("utf-8")
    if len(raw_cmd) >= 2048:
        raise ValueError("vendor_boot cmdline exceeds 2048 bytes")
    hdr_pad = align_up(info["header_size"], page)
    header = bytearray(hdr_pad)
    header[0:8] = VNDR_MAGIC
    struct.pack_into("<5I", header, 8, 3, page, info["kernel_addr"],
                     info["ramdisk_addr"], info["vram_size"])
    header[28:28 + len(raw_cmd)] = raw_cmd
    struct.pack_into("<I", header, 2076, info["tags_addr"])
    header[2080:2096] = info["name"]
    struct.pack_into("<IIQ", header, 2096, info["header_size"], len(dtb), info["dtb_addr"])
    vram_pad = b"\x00" * (align_up(len(info["vram"]), page) - len(info["vram"]))
    dtb_pad = b"\x00" * (align_up(len(dtb), page) - len(dtb))
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(bytes(header) + info["vram"] + vram_pad + dtb + dtb_pad)
    print(f"[vendor_boot] wrote {args.out}: vram={len(info['vram'])} B dtb={len(dtb)} B")


def cmd_verify(args: argparse.Namespace) -> None:
    info = read_boot(args.boot)
    print(f"boot OK: v{info['header_version']} kernel={info['kernel_size']} B "
          f"ramdisk={info['ramdisk_size']} B cmdline={info['cmdline']!r}")
    if info["kernel"][:2] != b"\x1f\x8b":
        print("warning: kernel payload is not gzip compressed (Image.gz expected)", file=sys.stderr)
    if args.dtb:
        with open(args.dtb, "rb") as f:
            data = f.read(4)
        if data != b"\xd0\x0d\xfe\xed":
            raise ValueError(f"{args.dtb}: bad FDT magic {data.hex()}")


def main() -> int:
    parser = argparse.ArgumentParser(description="dagu AOSP boot image packer")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("repack-boot", help="repack an existing boot v3/v4 image with a new kernel")
    p.add_argument("--base", required=True)
    p.add_argument("--kernel", required=True, help="Image.gz")
    p.add_argument("--out", required=True)
    p.add_argument("--cmdline", default=None)
    p.add_argument("--append-cmdline", action="store_true")
    p.set_defaults(func=cmd_repack_boot)

    p = sub.add_parser("pack-boot", help="create a standalone boot v3/v4 image")
    p.add_argument("--kernel", required=True, help="Image.gz")
    p.add_argument("--ramdisk", default=None)
    p.add_argument("--out", required=True)
    p.add_argument("--cmdline", default="")
    p.add_argument("--header-version", type=int, choices=(3, 4), default=3)
    p.add_argument("--os-version", type=int, default=0)
    p.set_defaults(func=cmd_pack_boot)

    p = sub.add_parser("repack-vendor-boot", help="replace the DTB of a vendor_boot v3 image")
    p.add_argument("--base", required=True)
    p.add_argument("--dtb", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--append-cmdline", default=None)
    p.set_defaults(func=cmd_repack_vendor_boot)

    p = sub.add_parser("verify")
    p.add_argument("--boot", required=True)
    p.add_argument("--dtb", default=None)
    p.set_defaults(func=cmd_verify)

    args = parser.parse_args()
    args.func(args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
