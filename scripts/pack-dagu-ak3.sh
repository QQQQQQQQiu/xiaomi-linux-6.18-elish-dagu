#!/usr/bin/env bash
# ============================================================================
# Package dagu AOSP Linux 6.18 kernel as an AnyKernel3 flashable zip
# ============================================================================
# The zip replaces:
#   * boot partition kernel (raw Image)
#   * vendor_boot DTB (sm8250-xiaomi-dagu.dtb -> dtb)
# AnyKernel3 (osm0sis) automatically detects boot + vendor_boot on A/B
# devices and repacks each partition with magiskboot, keeping the ROM's
# ramdisk and vendor_boot ramdisk untouched.
#
# Environment:
#   DAGU_DIST_DIR   artifact dir produced by build-dagu-aosp.sh (default dist/dagu-aosp)
#   DAGU_WORK_DIR   build work dir (default build/dagu-aosp)
#   DAGU_KSU        1 if kernel was built with KernelSU (only affects zip name)
#   AK3_COMMIT      AnyKernel3 commit to pin (default 41f04bdb4ee30a44e429c2c1131d5e8bb32b15f1)
# ============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
KERNEL_VER="${KERNEL_VER:-6.18.32}"
DIST_DIR="${DAGU_DIST_DIR:-${ROOT_DIR}/dist/dagu-aosp}"
WORK_DIR="${DAGU_WORK_DIR:-${ROOT_DIR}/build/dagu-aosp}"
DAGU_KSU="${DAGU_KSU:-0}"
AK3_URL="https://github.com/osm0sis/AnyKernel3.git"
AK3_COMMIT="${AK3_COMMIT:-41f04bdb4ee30a44e429c2c1131d5e8bb32b15f1}"
AK3_WORK="${WORK_DIR}/anykernel3"

log() { echo "==> $*"; }
die() { echo "错误: $*" >&2; exit 1; }

[ -f "${DIST_DIR}/Image" ] || die "缺少 ${DIST_DIR}/Image，请先运行 build-dagu-aosp.sh kernel/pack"
[ -f "${DIST_DIR}/sm8250-xiaomi-dagu.dtb" ] || die "缺少 ${DIST_DIR}/sm8250-xiaomi-dagu.dtb"

# ----------------------------------------------------------------------------
# Fetch AnyKernel3 at a pinned commit
# ----------------------------------------------------------------------------
if [ ! -f "${AK3_WORK}/tools/ak3-core.sh" ]; then
  log "获取 AnyKernel3 @ ${AK3_COMMIT} ..."
  rm -rf "${AK3_WORK}"
  mkdir -p "${AK3_WORK}"
  git -C "${AK3_WORK}" init -q
  git -C "${AK3_WORK}" remote add origin "${AK3_URL}"
  git -C "${AK3_WORK}" fetch -q --depth 1 origin "${AK3_COMMIT}"
  git -C "${AK3_WORK}" checkout -q FETCH_HEAD
else
  log "复用已缓存的 AnyKernel3: ${AK3_WORK}"
fi

# ----------------------------------------------------------------------------
# Configure anykernel.sh for dagu (boot kernel + vendor_boot dtb)
# ----------------------------------------------------------------------------
cat > "${AK3_WORK}/anykernel.sh" <<'EOF'
### AnyKernel3 Ramdisk Mod Script for Xiaomi Pad 5 Pro 12.4 (dagu)
### Kernel: Linux 6.18.32 AOSP (xiaomi-linux-6.18-elish-dagu)

### AnyKernel setup
properties() { '
kernel.string=Dagu AOSP Linux 6.18.32
do.devicecheck=1
do.modules=0
do.systemless=0
do.cleanup=1
do.cleanuponabort=0
device.name1=dagu
device.name2=
device.name3=
device.name4=
device.name5=
supported.versions=
supported.patchlevels=
supported.vendorpatchlevels=
'; } # end properties

### AnyKernel install
## boot files attributes
boot_attributes() {
set_perm_recursive 0 0 755 644 $RAMDISK/*;
set_perm_recursive 0 0 750 750 $RAMDISK/init* $RAMDISK/sbin;
} # end attributes

# boot (kernel) shell variables
BLOCK=boot;
IS_SLOT_DEVICE=1;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;

# import functions/variables and setup patching - see for reference (DO NOT REMOVE)
. tools/ak3-core.sh;

# boot install: replace kernel in boot partition, keep ROM ramdisk/root patches
dump_boot;
write_boot;

# vendor_boot (DTB) shell variables
BLOCK=vendor_boot;
IS_SLOT_DEVICE=1;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;

# switch to the vendor_boot partition detected by the automatic AK3 split
reset_ak;

# vendor_boot install: replace DTB (vendor_boot-files/dtb), keep vendor ramdisk
dump_boot;
write_boot;
EOF

# Root payload: raw Image (kernel) + dtb (AnyKernel3 auto-splits it into
# vendor_boot-files when a vendor_boot partition is present).
cp -f "${DIST_DIR}/Image" "${AK3_WORK}/Image"
cp -f "${DIST_DIR}/sm8250-xiaomi-dagu.dtb" "${AK3_WORK}/dtb"
# Drop template ramdisk/patch/modules stubs: no ramdisk edits, no module copy.
rm -rf "${AK3_WORK}/ramdisk" "${AK3_WORK}/patch" "${AK3_WORK}/modules"

# ----------------------------------------------------------------------------
# Zip it (files must be at zip root)
# ----------------------------------------------------------------------------
TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
KSU_STR="NoKernelSU"
[ "${DAGU_KSU}" = "1" ] && KSU_STR="KernelSU"
OUT="${DIST_DIR}/AnyKernel3_dagu_aosp_${KERNEL_VER}_${KSU_STR}_${TIMESTAMP}.zip"
rm -f "${OUT}"

log "打包 AnyKernel3: ${OUT}"
( cd "${AK3_WORK}" && zip -q -r9 "${OUT}" META-INF tools anykernel.sh Image dtb -x '*.git*' )
( cd "${DIST_DIR}" && sha256sum "$(basename "${OUT}")" > "$(basename "${OUT}").sha256" )

log "AnyKernel3 就绪: ${OUT} ($(du -h "${OUT}" | cut -f1))"
python3 - "${OUT}" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    infos = sorted(z.infolist(), key=lambda i: i.filename)
    print(f"zip entries: {len(infos)}")
    for i in infos:
        if i.filename.count('/') <= 2:
            print(f"  {i.file_size:>10}  {i.filename}")
PY
