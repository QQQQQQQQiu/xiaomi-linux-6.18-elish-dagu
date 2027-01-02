#!/usr/bin/env python3
"""Rename the sm8250 soc node for the dagu AOSP build (soc@0 -> soc).

Ported verbatim from the 7.0 port (scripts/aosp-patch-dts.py): Android's
fstab/ueventd expect /devices/platform/soc/<bootdevice>; with soc@0 the
by-name symlinks never appear and vold/init cannot find partitions.  The
dagu CAF ABL also aborts boot with the soc@0 node (7.0-port verified).

Idempotent; only touches the soc node rename needed by the AOSP build.
"""
from __future__ import annotations

import sys
from pathlib import Path

SOC_OLD = "\tsoc: soc@0 {\n"
SOC_NEW = "\tsoc: soc {\n"


def rename_soc_node(root: Path) -> int:
    """Drop the unit address from the sm8250 soc node (soc@0 -> soc)."""
    p = root / "arch/arm64/boot/dts/qcom/sm8250.dtsi"
    t = p.read_text(encoding="utf-8")
    if "soc: soc {\n" in t:
        print("sm8250.dtsi: soc node already renamed")
        return 0
    if t.count(SOC_OLD) != 1:
        raise SystemExit(f"error: {p}: expected 1 'soc: soc@0 {{' node")
    p.write_bytes(t.replace(SOC_OLD, SOC_NEW, 1).encode("utf-8"))
    print("sm8250.dtsi: renamed soc@0 -> soc (Android boot_devices path)")
    return 0


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <kernel-src>", file=sys.stderr)
        return 2
    rename_soc_node(Path(sys.argv[1]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
