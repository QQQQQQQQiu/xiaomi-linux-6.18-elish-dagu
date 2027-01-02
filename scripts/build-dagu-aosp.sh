#!/usr/bin/env bash
# ============================================================================
# Build Linux 6.18.32 for Xiaomi Pad 5 Pro 12.4 (dagu) on AOSP
# ============================================================================
# AOSP-only sibling of scripts/build-kernel.sh (which targets HyperOS 4 elish).
# It does NOT apply HyperOS/MIUI-specific patches or userspace components:
#   * skips 0067 (elish HyperOS thermal_message sysfs shim)
#   * does not build/package HyperOS ramdisk bridges (miface, MSLG, FPC...)
#   * keeps mainline 6.18 AOSP interfaces (binder, ashmem, SELinux, dm-*)
#
# Usage:
#   ./scripts/build-dagu-aosp.sh            # run all stages
#   ./scripts/build-dagu-aosp.sh <stage>... # fetch patch config dtb kernel pack
#
# Environment:
#   DAGU_KSU=1            build with KernelSU (v3.3.2) integrated
#   DAGU_BASE_BOOT=path   AOSP boot.img used as ramdisk/header template
#   DAGU_BASE_VBOOT=path  AOSP vendor_boot.img (v3) template for DTB repack
#   DAGU_CMDLINE=...      extra kernel cmdline
#   DAGU_USE_GCC=1        force GCC cross compiler instead of LLVM
#   DAGU_CCACHE=1         wrap CC/HOSTCC with ccache
# ============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
KERNEL_VER="${KERNEL_VER:-6.18.32}"
KERNEL_SHA256="067dadd445578284ea6158f312f7970d8940fed3e094dbe49cff66d188d3bda4"
TARGET_OS="${TARGET_OS:-aosp}"

WORK_DIR="${DAGU_WORK_DIR:-${ROOT_DIR}/build/dagu-aosp}"
SRC_DIR="${DAGU_SRC_DIR:-${WORK_DIR}/linux-${KERNEL_VER}}"
OUT_DIR="${DAGU_OUT_DIR:-${WORK_DIR}/out}"
MOD_STAGE="${WORK_DIR}/modules-stage"
DIST_DIR="${DAGU_DIST_DIR:-${ROOT_DIR}/dist/dagu-aosp}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}"
DAGU_KSU="${DAGU_KSU:-0}"
BASE_BOOT="${DAGU_BASE_BOOT:-}"
BASE_VBOOT="${DAGU_BASE_VBOOT:-}"
CMDLINE="${DAGU_CMDLINE:-}"

KSU_TAG="v3.3.2"
KSU_GIT_VERSION="2767"
KSU_TARBALL_SHA256="a4e14f76f04569cc18cb32b8b6b75c3c4613d2964b75ddf19eafa4edeb47e4b3"
DEFAULT_CMDLINE="panic=5 loglevel=7 ignore_loglevel clk_ignore_unused pd_ignore_unused firmware_class.path=/vendor/firmware_mnt/image"

# GitHub-hosted archive is fast from Actions runners; kernel.org is the
# checksum-verified fallback (and local default if GitHub is unreachable).
GH_URL="https://github.com/gregkh/linux/archive/refs/tags/v${KERNEL_VER}.tar.gz"
KO_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${KERNEL_VER}.tar.xz"
GH_TARBALL="${DAGU_GH_TARBALL:-${WORK_DIR}/linux-${KERNEL_VER}.tar.gz}"
KO_TARBALL="${DAGU_KO_TARBALL:-${WORK_DIR}/linux-${KERNEL_VER}.tar.xz}"

log() { echo "==> $*"; }
die() { echo "错误: $*" >&2; exit 1; }

[ "${TARGET_OS}" = "aosp" ] || die "build-dagu-aosp.sh 仅支持 TARGET_OS=aosp"

mkdir -p "${WORK_DIR}" "${DIST_DIR}" "${ROOT_DIR}/build"

MAKE_TOOL=()
CC_WRAP=()
setup_toolchain() {
  if [ "${DAGU_USE_GCC:-0}" != "1" ] && command -v clang >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1; then
    MAKE_TOOL=(LLVM=1 LLVM_IAS=1)
    if [ "${DAGU_CCACHE:-0}" = "1" ] && command -v ccache >/dev/null 2>&1; then
      CC_WRAP=(CC="ccache clang" HOSTCC="ccache clang")
    fi
    log "Toolchain: $(clang --version | head -1)"
  else
    MAKE_TOOL=(CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}")
    log "Toolchain: ${MAKE_TOOL[*]}"
  fi
}

verify_source_version() {
  local v p s
  v=$(sed -n 's/^VERSION = //p' "${SRC_DIR}/Makefile")
  p=$(sed -n 's/^PATCHLEVEL = //p' "${SRC_DIR}/Makefile")
  s=$(sed -n 's/^SUBLEVEL = //p' "${SRC_DIR}/Makefile")
  [ "${v}.${p}.${s}" = "${KERNEL_VER}" ] || die "源码版本 ${v}.${p}.${s} 与期望 ${KERNEL_VER} 不符"
  [ -f "${SRC_DIR}/arch/arm64/boot/dts/qcom/sm8250.dtsi" ] || die "源码树不完整"
}

# ----------------------------------------------------------------------------
# Stage: fetch
# ----------------------------------------------------------------------------
stage_fetch() {
  if [ -f "${SRC_DIR}/Makefile" ]; then
    verify_source_version
    log "源码已存在: ${SRC_DIR}"
    return
  fi
  rm -rf "${SRC_DIR}"
  mkdir -p "${SRC_DIR}"

  if [ -s "${GH_TARBALL}" ]; then
    log "使用已缓存的 GitHub 源码包 ${GH_TARBALL}"
    tar -xzf "${GH_TARBALL}" --strip-components=1 -C "${SRC_DIR}"
  else
    log "下载 Linux ${KERNEL_VER} (GitHub stable mirror)..."
    if curl -fL --retry 4 --retry-all-errors --connect-timeout 30 \
         --speed-limit 20000 --speed-time 60 -C - "${GH_URL}" -o "${GH_TARBALL}.part"; then
      mv "${GH_TARBALL}.part" "${GH_TARBALL}"
      tar -xzf "${GH_TARBALL}" --strip-components=1 -C "${SRC_DIR}"
    else
      rm -f "${GH_TARBALL}.part"
      rm -rf "${SRC_DIR}" && mkdir -p "${SRC_DIR}"
      log "GitHub mirror 下载失败，回退 kernel.org (校验 SHA256)..."
      if [ ! -s "${KO_TARBALL}" ]; then
        curl -fL --retry 5 --retry-all-errors --connect-timeout 30 \
          --speed-limit 20000 --speed-time 60 -C - "${KO_URL}" -o "${KO_TARBALL}"
      fi
      echo "${KERNEL_SHA256}  ${KO_TARBALL}" | sha256sum -c -
      tar -xf "${KO_TARBALL}" --strip-components=1 -C "${SRC_DIR}"
    fi
  fi
  verify_source_version
  log "源码解压完成并校验版本 ${KERNEL_VER}"
}

# ----------------------------------------------------------------------------
# Stage: patch (idempotent; AOSP mode skips HyperOS-only shims)
# ----------------------------------------------------------------------------
stage_patch() {
  verify_source_version
  cd "${SRC_DIR}"
  log "应用 ${KERNEL_VER} 内核补丁 (TARGET_OS=${TARGET_OS})..."
  for pf in \
    "${ROOT_DIR}"/patches/0001-*.patch \
    "${ROOT_DIR}"/patches/000[4-9]-*.patch \
    "${ROOT_DIR}"/patches/001[01689]-*.patch \
    "${ROOT_DIR}"/patches/00[2-7][0-9]-*.patch \
    "${ROOT_DIR}"/patches/008[0-9]-*.patch \
    "${ROOT_DIR}"/patches/gki/*.patch; do
    [ -f "${pf}" ] || continue
    base="$(basename "${pf}")"
    if [ "${TARGET_OS}" = "aosp" ]; then
      case "${base}" in
        0067-*)
          echo "  [AOSP 跳过] ${base} (HyperOS thermal_message 兼容层)"
          continue
          ;;
        0001-ack-elish-gki-fixes.patch)
          # ACK 源树专用：clk/genpd sync_state 修复依赖 ACK 的 clk_core 上下文，
          # mainline 6.18.32 无对应代码路径，直接应用会 3/4 hunk FAILED。
          echo "  [AOSP 跳过] ${base} (ACK GKI clk/genpd 修复，仅适用于 android17-6.18 ACK 源树)"
          continue
          ;;
      esac
    fi
    stamp=".applied_${base}"
    if [ -f "${stamp}" ] || patch -p1 -R --force --dry-run -s < "${pf}" >/dev/null 2>&1; then
      touch "${stamp}"
      echo "  [已应用] ${base}"
    else
      echo "  [应用中] ${base}"
      patch -p1 --batch --forward < "${pf}"
      touch "${stamp}"
    fi
  done

  # dagu AOSP 需要 mainline 不导出的 QSEECOM SCM 入口（APP_START/SHUTDOWN/
  # LOAD_SERVICES/任意 SEND_DATA 形式），与 7.0 移植相同的幂等源码注入。
  log "注入 qcom_scm_qseecom_raw_call..."
  python3 "${ROOT_DIR}/scripts/dagu-aosp-patch-qcom-scm.py" "${SRC_DIR}"

  # soc@0 -> soc：Android boot_devices 路径与 dagu CAF ABL 都要求无单元地址的
  # soc 节点（7.0 移植已验证，缺失时 ABL 放弃引导、vold 找不到分区）。
  log "重命名 sm8250 soc 节点..."
  python3 "${ROOT_DIR}/scripts/dagu-aosp-patch-dts.py" "${SRC_DIR}"

  log "覆盖 src/kernel 板级与驱动源文件..."
  cp -a "${ROOT_DIR}/src/kernel/." "${SRC_DIR}/"

  if [ "${DAGU_KSU}" = "1" ]; then
    log "集成 KernelSU ${KSU_TAG}..."
    mkdir -p "${ROOT_DIR}/build/ksu"
    local ksu_archive="${ROOT_DIR}/build/ksu/KernelSU-${KSU_TAG}.tar.gz"
    if [ ! -s "${ksu_archive}" ]; then
      curl -fL --retry 3 "https://github.com/tiann/KernelSU/archive/refs/tags/${KSU_TAG}.tar.gz" \
        -o "${ksu_archive}"
    fi
    echo "${KSU_TARBALL_SHA256}  ${ksu_archive}" | sha256sum -c -
    rm -rf "${SRC_DIR}/KernelSU" "${SRC_DIR}/drivers/kernelsu"
    mkdir -p "${SRC_DIR}/KernelSU"
    tar -xzf "${ksu_archive}" --strip-components=1 -C "${SRC_DIR}/KernelSU" \
      "KernelSU-${KSU_TAG#v}/kernel" "KernelSU-${KSU_TAG#v}/uapi"
    # 与上游 scripts/build-kernel.sh 一致：KernelSU v3.3.2 缺少部分内部导出函数前置声明。
    sed -i '1i ccflags-y += -Wno-missing-declarations' "${SRC_DIR}/KernelSU/kernel/Kbuild"
    ln -s ../KernelSU/kernel "${SRC_DIR}/drivers/kernelsu"
    grep -q 'drivers/kernelsu/Kconfig' "${SRC_DIR}/drivers/Kconfig" || \
      sed -i '/^endmenu/i source "drivers/kernelsu/Kconfig"' "${SRC_DIR}/drivers/Kconfig"
    grep -q 'kernelsu/' "${SRC_DIR}/drivers/Makefile" || \
      echo 'obj-$(CONFIG_KSU) += kernelsu/' >> "${SRC_DIR}/drivers/Makefile"
  fi
  log "补丁与覆盖层就绪"
}

# ----------------------------------------------------------------------------
# Stage: config
# ----------------------------------------------------------------------------
stage_config() {
  verify_source_version
  setup_toolchain
  log "生成配置并合并 dagu AOSP 片段..."
  rm -rf "${OUT_DIR}"
  mkdir -p "${OUT_DIR}"
  make -s -C "${SRC_DIR}" O="${OUT_DIR}" ARCH=arm64 defconfig
  "${SRC_DIR}/scripts/kconfig/merge_config.sh" -m -O "${OUT_DIR}" \
    "${OUT_DIR}/.config" "${ROOT_DIR}/config/dagu-6.18.32-aosp.fragment"
  if [ "${DAGU_KSU}" = "1" ]; then
    "${SRC_DIR}/scripts/kconfig/merge_config.sh" -m -O "${OUT_DIR}" \
      "${OUT_DIR}/.config" "${ROOT_DIR}/config/dagu-6.18.32-ksu.fragment"
  fi
  make -C "${SRC_DIR}" O="${OUT_DIR}" ARCH=arm64 olddefconfig

  log "校验关键配置项..."
  for opt in \
    QFMT_V2 DRM_PANEL_NOVATEK_NT36523 BACKLIGHT_KTZ8866 \
    TOUCHSCREEN_HIMAX_DAGU \
    BATTERY_BQ27XXX_I2C ANDROID_BINDER_IPC SECURITY_SELINUX \
    SCSI_UFS_QCOM PHY_QCOM_QMP_UFS USB_DWC3_QCOM TYPEC_QCOM_PMIC \
    ATH11K_PCI BT_HCIUART_QCA SND_SOC_SM8250 QCOM_APR DRM_MSM \
    CFG80211_CERTIFICATION_ONUS ATH_REG_DYNAMIC_USER_REG_HINTS \
    CHARGER_ELISH_CHARGEPUMP_MON CHARGER_ELISH_IDTP9418_MON \
    KEYBOARD_GPIO USB_CONFIGFS_F_FS EXT4_FS F2FS_FS EROFS_FS \
    ZRAM LRU_GEN; do
    grep -qx "CONFIG_${opt}=y" "${OUT_DIR}/.config" || \
      die "缺少必需配置 CONFIG_${opt}=y"
  done
  if grep -qx 'CONFIG_MODULE_SIG=y' "${OUT_DIR}/.config"; then
    die "AOSP dagu 构建不应强制模块签名"
  fi
  grep -E '^(CONFIG_LOCALVERSION|CONFIG_DRM_PANEL_NOVATEK_NT36523|CONFIG_BACKLIGHT_KTZ8866|CONFIG_ARM64_VA_BITS|CONFIG_ANDROID_BINDER_IPC)=' \
    "${OUT_DIR}/.config" | sort
}

# ----------------------------------------------------------------------------
# Stage: dtb (fail fast on DTS errors before the long kernel build)
# ----------------------------------------------------------------------------
stage_dtb() {
  setup_toolchain
  log "编译 sm8250-xiaomi-dagu.dtb..."
  make -j"${JOBS}" -C "${SRC_DIR}" O="${OUT_DIR}" ARCH=arm64 \
    "${MAKE_TOOL[@]}" qcom/sm8250-xiaomi-dagu.dtb
  [ -f "${OUT_DIR}/arch/arm64/boot/dts/qcom/sm8250-xiaomi-dagu.dtb" ] || die "未生成 dagu DTB"
  log "DTB 编译通过"
}

# ----------------------------------------------------------------------------
# Stage: kernel (Image.gz + modules + external modules)
# ----------------------------------------------------------------------------
stage_kernel() {
  setup_toolchain
  log "编译 Image.gz / modules (jobs=${JOBS})..."
  local ksu_make_args=()
  if [ "${DAGU_KSU}" = "1" ]; then
    ksu_make_args=(KSU_GIT_VERSION_VALID=1 KSU_GIT_VERSION="${KSU_GIT_VERSION}")
  fi
  make -j"${JOBS}" -C "${SRC_DIR}" O="${OUT_DIR}" ARCH=arm64 \
    "${MAKE_TOOL[@]}" ${CC_WRAP[@]+"${CC_WRAP[@]}"} \
    ${ksu_make_args[@]+"${ksu_make_args[@]}"} \
    Image.gz modules
  [ -f "${OUT_DIR}/arch/arm64/boot/Image.gz" ] || die "未生成 Image.gz"

  build_external_module() {
    local src_name="$1" mod_name="$2" dir="${WORK_DIR}/$1-build"
    rm -rf "${dir}"
    mkdir -p "${dir}"
    cp "${ROOT_DIR}/src/${src_name}/Makefile" "${ROOT_DIR}/src/${src_name}/${mod_name}.c" "${dir}/"
    make -j"${JOBS}" -C "${SRC_DIR}" O="${OUT_DIR}" ARCH=arm64 \
      "${MAKE_TOOL[@]}" ${CC_WRAP[@]+"${CC_WRAP[@]}"} \
      M="${dir}" KCFLAGS=-Werror modules
    [ -f "${dir}/${mod_name}.ko" ] || die "外部模块 ${mod_name}.ko 编译失败"
  }
  log "编译外部模块 ashmem_linux.ko / elish_dual_fg.ko ..."
  build_external_module ashmem_elish ashmem_linux
  build_external_module dual_fuel_gauge elish_dual_fg
  log "内核编译完成"
}

# ----------------------------------------------------------------------------
# Stage: pack
# ----------------------------------------------------------------------------
stage_pack() {
  setup_toolchain
  log "收集构建产物到 ${DIST_DIR} ..."
  rm -rf "${MOD_STAGE}"
  mkdir -p "${MOD_STAGE}"
  # 必须把 LLVM=1 一并传入：否则 INSTALL_MOD_STRIP=1 会调用宿主 x86 strip
  # 去处理 aarch64 .ko（"Unable to recognise the format of the input file"）。
  make -C "${SRC_DIR}" O="${OUT_DIR}" ARCH=arm64 \
    "${MAKE_TOOL[@]}" \
    INSTALL_MOD_PATH="${MOD_STAGE}" INSTALL_MOD_STRIP=1 modules_install
  local krel
  krel="$(make -s -C "${SRC_DIR}" O="${OUT_DIR}" ARCH=arm64 "${MAKE_TOOL[@]}" kernelrelease)"

  cp "${OUT_DIR}/arch/arm64/boot/Image" "${DIST_DIR}/Image"
  cp "${OUT_DIR}/arch/arm64/boot/Image.gz" "${DIST_DIR}/Image.gz"
  cp "${OUT_DIR}/arch/arm64/boot/dts/qcom/sm8250-xiaomi-dagu.dtb" "${DIST_DIR}/sm8250-xiaomi-dagu.dtb"
  cat "${OUT_DIR}/arch/arm64/boot/Image.gz" "${DIST_DIR}/sm8250-xiaomi-dagu.dtb" > "${DIST_DIR}/Image.gz-dtb"
  cp "${WORK_DIR}/ashmem_elish-build/ashmem_linux.ko" "${DIST_DIR}/"
  cp "${WORK_DIR}/dual_fuel_gauge-build/elish_dual_fg.ko" "${DIST_DIR}/"
  cp "${OUT_DIR}/.config" "${DIST_DIR}/config-${KERNEL_VER}-dagu-aosp"
  tar -C "${MOD_STAGE}" -czf "${DIST_DIR}/modules-${krel}.tar.gz" lib/modules
  echo "${krel}" > "${DIST_DIR}/kernelrelease.txt"

  log "打包启动镜像..."
  local boot_cmd=(python3 "${ROOT_DIR}/scripts/pack-dagu-boot.py")
  local final_cmdline="${DAGU_CMDLINE:-${DEFAULT_CMDLINE}}"
  if [ -n "${BASE_BOOT}" ] && [ -f "${BASE_BOOT}" ]; then
    "${boot_cmd[@]}" repack-boot --base "${BASE_BOOT}" \
      --kernel "${DIST_DIR}/Image.gz" --out "${DIST_DIR}/boot.img" \
      ${CMDLINE:+--append-cmdline} ${CMDLINE:+"${CMDLINE}"}
    echo "boot.img 基于 AOSP 基础 boot 镜像重打包（保留其 ramdisk）。"
  else
    "${boot_cmd[@]}" pack-boot --kernel "${DIST_DIR}/Image.gz" \
      --out "${DIST_DIR}/boot.img" --header-version 3 --cmdline "${final_cmdline}"
    echo "boot.img 为独立内核镜像（空 ramdisk）；如需用于 AOSP 启动，请用 DAGU_BASE_BOOT 指向 ROM 的 boot.img 重打包。"
  fi

  if [ -n "${BASE_VBOOT}" ] && [ -f "${BASE_VBOOT}" ]; then
    "${boot_cmd[@]}" repack-vendor-boot --base "${BASE_VBOOT}" \
      --dtb "${DIST_DIR}/sm8250-xiaomi-dagu.dtb" --out "${DIST_DIR}/vendor_boot.img" \
      ${CMDLINE:+--append-cmdline} ${CMDLINE:+"${CMDLINE}"}
  fi

  "${boot_cmd[@]}" verify --boot "${DIST_DIR}/boot.img" --dtb "${DIST_DIR}/sm8250-xiaomi-dagu.dtb"

  ( cd "${DIST_DIR}" && sha256sum Image Image.gz sm8250-xiaomi-dagu.dtb boot.img \
      modules-*.tar.gz ashmem_linux.ko elish_dual_fg.ko > SHA256SUMS.txt )
  log "构建完成: ${DIST_DIR}"
  ls -lh "${DIST_DIR}"
}

STAGES=("$@")
[ ${#STAGES[@]} -gt 0 ] || STAGES=(fetch patch config dtb kernel pack)
for stage in "${STAGES[@]}"; do
  case "${stage}" in
    fetch)  stage_fetch ;;
    patch)  stage_patch ;;
    config) stage_config ;;
    dtb)    stage_dtb ;;
    kernel) stage_kernel ;;
    pack)   stage_pack ;;
    all)    stage_fetch; stage_patch; stage_config; stage_dtb; stage_kernel; stage_pack ;;
    *)      die "未知阶段: ${stage}（可用: fetch patch config dtb kernel pack all）" ;;
  esac
done
