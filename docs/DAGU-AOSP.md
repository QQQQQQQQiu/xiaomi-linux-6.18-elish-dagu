# Dagu (小米平板 5 Pro 12.4) Linux 6.18 AOSP 内核适配

本文说明如何以 `xiaomi-linux-6.18-elish-dagu` 仓库（elish 6.18 主线移植）为基础，为 **dagu**（小米平板 5 Pro 12.4，SM8250 / 骁龙 870）构建 **AOSP 系统内核**。参考实现为 4.19 的 `android_kernel_xiaomi_sm8250` 仓库中 `dagu_defconfig`、`dagu-sm8250.dtsi` 及对应的 `dagu` 专用驱动。

"> 现状说明：
> - **CI 构建已通过**：GitHub Actions 运行 `52998158467`（提交 `e03376e`）完整通过了 fetch / patch / config / dtb / kernel / pack 全部阶段，生成并校验了 `Image.gz`（kernelrelease `6.18.32-dagu-aosp`）、`sm8250-xiaomi-dagu.dtb`、`modules-6.18.32-dagu-aosp.tar.gz`、`ashmem_linux.ko`、`elish_dual_fg.ko` 与 `boot.img`（boot v3，SHA-256 校验一致）；日志确认 `ktz8866.o`、`panel-novatek-nt36523.o`、`sm8250-xiaomi-dagu.dtb` 均无告警编译通过。
> - **Himax HX83121 触控驱动已从公开 dagu 主线仓库复用并适配到 6.18**（`himax-dagu.c`，`CONFIG_TOUCHSCREEN_HIMAX_DAGU=y`），CI 编译验证后仍需真机确认触摸。
> - **尚未在 dagu 实机上启动验证**（当前环境无设备）。第 6 节列出了尚未移植的器件驱动，合入前请按该清单继续完善并在真机复测。
> - 不传 `base_boot_url` 时 Action 生成的 `boot.img` 是**空 ramdisk 的独立内核镜像**（仅含 `Image.gz`，cmdline 已带 `firmware_class.path=/vendor/firmware_mnt/image`）。要直接用于 AOSP ROM 启动，请在手动触发 Action 时传入该 ROM 的 `base_boot_url`（保留其 ramdisk/os_version），或本地设置 `DAGU_BASE_BOOT` 重跑 `pack` 阶段。

## 1. 与 elish 的硬件差异（来自 4.19 `dagu-sm8250.dtsi` / `bq27z561_fg_dagu.c` / `smb5-lib-dagu.c` 等）

| 模块 | elish（K81A 11"） | dagu（12.4"） | 6.18 处理 |
| --- | --- | --- | --- |
| SoC / 显示屏 | SM8250，K81 42 02 0a（CSOT）或 35 02 0b（BOE）双 C-PHY 面板 | 仅 K81 42 02 0a 双 C-PHY 面板，外形 148×236 mm | 复用 `panel-novatek-nt36523` 的 CSOT 初始化序列/时序，新增 `dagu_csot_desc` 与 `xiaomi,dagu-nt36523` compatible |
| 面板供电 | `vddio = L14A 1.88 V`，`vddpos/vddneg` GPIO130/131 | `vddio = L7A 1.832 V`，`vddpos/vddneg`（原厂 `display_panel_enp/enn`）GPIO130/131 | dagu DTS 新增 `vreg_l7a_1p8` 并作为面板 `vddio`；两路 5.5 V 偏置按原厂 GPIO130/131 |
| 背光 | 单颗 KTZ8866（I2C11，HWEN GPIO139，5 路 sink） | **两颗** KTZ8866：I2C11（`ktz8866a`）+ I2C9（`ktz8866b`），共用 HWEN GPIO139；原厂 `sde_dsi` 使用 `dsi_panel_pwr_supply_l81a`（sink 配置与 elish/K81 不同，4.19 中同名 `ktz8866a/b` 节点只在 I2C 总线上区分） | 扩展 `ktz8866.c`：同一亮度域内多实例同步；主节点注册 backlight，次节点用 `kinetic,secondary` 跟随 |
| 触控 | Novatek NT36523 SPI（IRQ39 / RST 由 SPI 片选，fw01/fw02） | **Himax HX83121 SPI**（SPI4 / QUP0 SE4 4 MHz MODE_3，IRQ GPIO39 LEVEL_LOW，tp-reset GPIO100，CS GPIO11，1600×2560） | 已移植：`src/kernel/drivers/input/touchscreen/himax-dagu.c`（`CONFIG_TOUCHSCREEN_HIMAX_DAGU=y`），`compatible = "himax,hx83121-dagu", "himax,hxcommon"` |
| 振动 | PM8XXX vibrator | **AW8697**（I2C11 @0x5A，原厂节点 disabled） | DTS 保留 disabled 占位，驱动待移植 |
| 双电芯电量计 | 两颗 BQ27Z561（I2C0 slave / I2C13 master，单芯 4.3 Ah） | 两颗 BQ27Z561（I2C0 slave / I2C13 master，单芯 **5.0 Ah**，截止 230 mA） | DTS 电池参数改为 5 Ah/19 Wh；`elish_dual_fg` 增加 `xiaomi,dagu` 机型号匹配（总线编号仍为 13/0） |
| 快充电荷泵 | BQ2597X master@0x65 + slave@0x66（同一 I2C15）+ 可选 LN8000 | BQ2597X/SC8551 **master I2C15@0x66 + slave I2C16@0x66**，无 LN8000；支持 9V/12V 固定档 + 3.3–11V/5A PPS | 复用通用 `elish_chargepump_mon`（按 compatible 绑定），DTS 按 dagu 拓扑与 PDO 配置；保护阈值保持保守（bus OCP 3.8 A/3.5 A） |
| 扬声器功放 | 8× CS35L41（I2C1×4 + I2C3×4） | **4× CS35L41**：I2C3 上 TL@41、TR@43；I2C1 上 BR@40、BL@41（BL 为 right-channel-amp） | 新增 dagu 音频 DTS（WCD938x + 4 功放 + TERTIARY_MI2S 声卡），复用 0006 对 `sm8250.c` 多功放 slot 的修补 |
| 指纹 | 侧边 FPC1540 / Goodix | dagu 4.19 DTS **无指纹节点** | 不启用 FPC/Goodix/QTEE 外部模块 |
| 相机 | PM8008 + OV13B10（DW9714 AF）+ OV8856 | **S5KJN1（广角）+ OV02B1B（景深）+ IMX596（前摄）**，使用 PM8150A LDO 与 GPIO 2.8 V 供电，PM8008 不参与 | 仅保留 CAMCC/CCI/CAMSS 控制器；传感器驱动未移植（见第 6 节） |
| Pogo 键盘 | USB 3206:3ffc（elish_pogo_kb_mon） | **Nanosic WN8031F I2C MCU**（I2C2 @0x4c，IRQ/RST/VDD/SLEEP/HALL 引脚） | 仅保留 I2C2 节点；`elish_pogo_kb_mon` 不适用于 dagu，未启用 |
| 主动笔无线充 | IDT P9418（I2C8@0x3b，只读监测） | IDT P9418（I2C8@0x3b，hall GPIO136/138，WPC_DET GPIO145） | 复用只读监测驱动，DTS 使用其属性名 `hall-int3/4-gpios`、`wpc-det-gpios` |
| USB / Type-C | USB1（主控制器）仅 USB2.0 OTG，DP 关闭 | 原厂使用 USB0 超速 + QMP DP PHY，USB1 关闭，I2C17 PS5169 redriver | 先按 elish 方式启用 `usb_1` 高速 OTG（ADB/MTP 可用）；超速/DP 与 PS5169 待第 6 节 |
| 无线 | QCA6390（ath11k + hci_qca），校准变体 `Xiaomi_Pad_5Pro` | 同左，BT/WLAN 额外 RFA1 由 PM8150 S5 供电 | 沿用 6.18 配置；DTS 使用相同校准变体（若 vendor BDF 变体名不同需按实测调整） |
| 热管理 | 原厂 DTBO ADC 通道 + TSENS + PMIC 保护 | dagu ADC 通道映射不同（`batt_therm`/`sc8551a_therm`/`quiet_therm` 等） | 保留 SM8250 TSENS 与 PMIC/充电保护，未逐个迁移 dagu ADC 标定（见第 6 节） |

## 2. 4.19 参考工程如何区分「AOSP 内核」与「小米内核」

`android_kernel_xiaomi_sm8250/build_kernel.sh` 对两种目标做了明确区分，本移植严格按该区分处理：

| 项目 | 小米 / MIUI 内核 | AOSP 内核 |
| --- | --- | --- |
| 内核配置 | `CONFIG_XIAOMI_MIUI=y`、`MIGT`、`MIHW`、`MILLET_*`、`PERF_CRITICAL_RT_TASK`、`SF_BINDER`、`BINDER_OPT`、`PACKAGE_RUNTIME_INFO`、`KPERFEVENTS`、`PERF_HUMANTASK`、`RTMM`、`BOOTUP_RECLAIM`、`MI_RECLAIM`、`TASK_DELAY_ACCT`、`MIUI_ZRAM_MEMORY_TRACKING`、`BINDER_PRIO` 等 | 不启用上述任何一项；启用 `CONFIG_REKERNEL=y` 与 `CONFIG_REKERNEL_NETWORK=y` |
| 用户态辅助进程 | `CONFIG_STATIC_USERMODEHELPER_PATH="/system/bin/micd"` | 不设置 |
| 显示 DTS | 构建时用 `sed` 打开原厂面板 DTS 中被注释的 `mi,mdss-dsi-pan-enable-smart-fps`、`smart-fps-max_framerate`、亮度 `51 xx FF` 命令并追加刷新率档位 | **不打这些 MIUI 面板补丁**，保留原厂 DTS 行为 |
| 产物 | 面向 MIUI/HyperOS vendor 的 AnyKernel3 | 面向 AOSP ROM 的 AnyKernel3 |

对应到 6.18 主线移植，本仓库为 dagu 的 AOSP 目标做了如下落实：

- **构建与配置隔离**：新增 `TARGET_OS=aosp`（`scripts/build-dagu-aosp.sh`），只使用 AOSP 配置片段 `config/dagu-6.18.32-aosp.fragment`；不构建任何 HyperOS 用户态组件（`elish618_composer3`、`elish618_audio`、`miface`、`MSLG`、Mi 服务、FPC/QTEE 模块等）。
- **HyperOS 专用补丁剔除**：AOSP 构建跳过 `patches/0067-thermal-elish-mi-thermal-message.patch`（仅 `xiaomi,elish` 生效的 HyperOS `thermal_message` sysfs 兼容层）；其余主线/硬件补丁（UFS、USB、ath11k、tcpm、f2fs、qcom-pon 等）与 AOSP 兼容并保留。
- **与上游 v6（`2271b63`）合并的衔接**：上游新增的 `0071-power-elish-smb5-icl-fcc-and-chargepump-fixes.patch`（电荷泵寄存器/OCP 修正，对共用该驱动的 dagu 同样生效且阈值更保守）、`0072-qcom-scm-elish-allow-all-stock-signed-tas.patch`（仅 elish 的 FPC/Card/Goodix TAS 放行，dagu 不使用）、`0073-mm-elish-zram-swap-tables-16m.patch`（按 `xiaomi,elish` 匹配，对 dagu 无副作用）、`0074-power-elish-pps-closed-loop-voltage-ramp.patch`（PPS 闭环调压，适用于 dagu 双泵拓扑）均在 dagu AOSP 构建中按原编号应用；dagu 自己的 DTB Makefile 补丁相应改为 `0080-arm64-dts-qcom-add-xiaomi-dagu-dtb.patch`，避免与上游 `0071` 编号冲突。
- **模块签名**：4.19 AOSP 内核不强制签名；dagu AOSP 配置关闭 `CONFIG_MODULE_SIG`，允许随包 `.ko` 与 ROM `vendor_dlkm` 模块直接加载（elish HyperOS 线的强制签名不适用于这里）。
- **SELinux / Android 基础接口**：启用 `SECURITY_SELINUX`、`ANDROID_BINDER_IPC/BINDERFS`、`ASHMEM`、`DM_VERITY`、`F2FS/EROFS`、`BPF LSM`、39-bit VA、cgroup v1 控制器等 AOSP 必需项；不注入 `androidboot.selinux=permissive` 等硬编码（如需可经 Action 的 `cmdline` 参数追加）。
- **启动镜像**：使用 AOSP 的 boot v3/v4 + `vendor_boot` 流程，不再套用 elish 的 HyperOS Magisk/overlay.d/miface 打包逻辑。`scripts/pack-dagu-boot.py` 可直接重打包 AOSP ROM 的 `boot.img`（保留其 ramdisk/os_version）并替换内核，或在提供 `vendor_boot.img` 时替换 DTB。

## 3. 新增与修改的文件

| 文件 | 作用 |
| --- | --- |
| `src/kernel/arch/arm64/boot/dts/qcom/sm8250-xiaomi-dagu.dts` | dagu 顶层设备树（`xiaomi,dagu`）与面板 compatible |
| `src/kernel/arch/arm64/boot/dts/qcom/sm8250-xiaomi-dagu-common.dtsi` | 板级公共树：电源/PMIC、双 BQ27Z561、双电荷泵、双 KTZ8866、双 DSI C-PHY 面板、USB/UFS/PCIe/蓝牙、Hall/按键、IDT P9418 等 |
| `src/kernel/arch/arm64/boot/dts/qcom/sm8250-xiaomi-dagu-audio.dtsi` | WCD938x + 4× CS35L41 + `qcom,sm8250-sndcard` 声卡 |
| `src/kernel/arch/arm64/boot/dts/qcom/sm8250-xiaomi-dagu-touch.dtsi` | SPI4 Himax 触控节点（待驱动） |
| `src/kernel/arch/arm64/boot/dts/qcom/sm8250-xiaomi-dagu-gpu.dtsi` | A650 GPU/总线带宽 OPP 表（与 elish 相同的 K81A DDR 配置） |
| `src/kernel/arch/arm64/boot/dts/qcom/sm8250-xiaomi-dagu-refgen.dtsi` | 双 DSI 共享 refgen 稳压器 |
| `src/kernel/drivers/gpu/drm/panel/panel-novatek-nt36523.c` | 新增 `xiaomi,dagu-nt36523` / `dagu_csot_desc`（148×236 mm） |
| `src/kernel/drivers/video/backlight/ktz8866.c` | 支持双 KTZ8866 亮度同步（`kinetic,secondary`）及下游 `ktz,ktz8866a/b` compatible |
| `src/kernel/drivers/input/touchscreen/himax-dagu.c` | dagu Himax HX83121 SPI 触控驱动（复用并适配公开 dagu 主线移植，见 `docs/REFERENCES.md` 第 9 节） |
| `src/kernel/drivers/input/touchscreen/Kconfig` / `Makefile` | 新增 `TOUCHSCREEN_HIMAX_DAGU` 并接入构建 |
| `src/dual_fuel_gauge/elish_dual_fg.c` | 机型号匹配增加 `xiaomi,dagu` |
| `patches/0080-arm64-dts-qcom-add-xiaomi-dagu-dtb.patch` | 在 `arch/arm64/boot/dts/qcom/Makefile` 注册 `sm8250-xiaomi-dagu.dtb` |
| `config/dagu-6.18.32-aosp.fragment` | dagu AOSP 内核配置片段（不含 HyperOS/MIUI 专用项，不内置实机固件） |
| `config/dagu-6.18.32-ksu.fragment` | 可选 KernelSU 配置片段 |
| `scripts/build-dagu-aosp.sh` | 独立/CI 可用的 6.18.32 AOSP 内核构建脚本 |
| `scripts/pack-dagu-boot.py` | 纯 Python 的 boot v3/v4 重打包 / vendor_boot v3 DTB 替换工具 |
| `.github/workflows/build-dagu-aosp.yml` | GitHub Actions 工作流，产出 `boot.img` 等制品 |
| `.github/workflows/build-dagu-aosp-anykernel.yml` | GitHub Actions 工作流，产出 AnyKernel3 刷机包（boot 内核 + vendor_boot DTB） |
| `scripts/pack-dagu-ak3.sh` | 基于固定 commit 的 osm0sis/AnyKernel3 生成 dagu 专用 AK3 zip |

## 4. 构建方式

### 4.1 GitHub Actions（推荐）

1. 推送到 `dev`（或手动 `workflow_dispatch`）；
2. 在 Actions 页面运行 **Build Dagu AOSP Kernel 6.18**，可选输入：
   - `base_boot_url`：AOSP ROM 的 `boot.img` 直链。提供后输出保留该 ROM ramdisk 的 `boot.img`；不提供则输出独立内核 `boot.img`（空 ramdisk）。
   - `base_vendor_boot_url`：AOSP ROM 的 `vendor_boot.img`（v3）直链，用于替换其中的 DTB 并输出 `vendor_boot.img`。
   - `ksu`：是否集成 KernelSU v3.3.2。
   - `cmdline`：追加内核命令行（如 `androidboot.selinux=permissive`）。
3. 下载 artifact `dagu-aosp-6.18.32-*`，校验 `SHA256SUMS.txt` 后 `fastboot boot boot.img` 或刷入。

### 4.2 AnyKernel3 工作流（已运行 AOSP 安卓 15、内置 root 的 dagu 推荐）

对于当前已运行 AOSP 安卓 15 的 dagu，推荐使用 **Build Dagu AOSP AnyKernel3 (6.18)** 工作流（`.github/workflows/build-dagu-aosp-anykernel.yml`）：

- 产物 `AnyKernel3_dagu_aosp_6.18.32_<KernelSU|NoKernelSU>_<时间>.zip` 可直接在 Recovery（或支持 AK3 的内核管理器）中刷入；
- 包内 `Image`（未压缩 raw Image）写入 **boot** 分区内核，`dtb` 由 AnyKernel3 自动识别 `vendor_boot` 分区并替换其中的 DTB，**保留 AOSP ROM 原有 boot ramdisk / vendor_boot ramdisk / 根补丁**；
- 需要 `root` 时请在触发时打开 `ksu`（集成 KernelSU v3.3.2）。注意：**BakaSU 是基于 KernelSU 的内核态 root 方案，刷入新的 6.18 内核后原 4.19 内核里的 BakaSU 不会保留**，如需 root 请使用 `ksu=true` 构建的 zip；
- 外置模块 `ashmem_linux.ko`、`elish_dual_fg.ko` 与内核模块 tarball 仍随 artifact 单独提供，需按 ROM 的模块目录/`vendor_dlkm` 方式放置（AK3 不自动写入模块，避免只读 vendor 分区写入失败）。

### 4.3 本地 / 容器

```bash
# 依赖：clang/ld.lld 或 aarch64-linux-gnu-gcc、make、bc、bison、flex、libssl-dev、
#       libelf-dev、device-tree-compiler、python3、xz-utils、cpio、rsync
DAGU_BASE_BOOT=/path/to/aosp-boot.img \
DAGU_BASE_VBOOT=/path/to/aosp-vendor_boot.img \
./scripts/build-dagu-aosp.sh
# 产物位于 dist/dagu-aosp/
```

常用变量：`DAGU_KSU=1`、`DAGU_CMDLINE="..."`、`DAGU_WORK_DIR`（默认 `build/dagu-aosp`）、`JOBS`、`DAGU_USE_GCC=1`、`DAGU_CCACHE=1`。也可分阶段执行：`./scripts/build-dagu-aosp.sh fetch patch config dtb kernel pack`（工作流即按这些阶段逐步运行，便于定位失败点，并先编译 DTB 以快速发现 DTS 错误）。

## 5. 产物说明

- `boot.img`：Boot Header v3（基于 `base_boot_url` 时沿用原镜像版本 v3/v4、ramdisk 与 os_version）。
- `vendor_boot.img`：仅在提供 `base_vendor_boot_url` 时生成（v3，替换 DTB，保留 vendor ramdisk）。
- `Image.gz` / `Image.gz-dtb` / `sm8250-xiaomi-dagu.dtb`：内核与设备树。
- `modules-<krel>.tar.gz`：内核模块；`ashmem_linux.ko`、`elish_dual_fg.ko` 为外置模块。**AOSP 启动需要把模块放入 ROM 的 vendor_dlkm 或 vendor_boot vendor_ramdisk 的 `/lib/modules` 并更新 `modules.load`**；仅替换 boot.img 时请确保这些模块可被加载。
- `config-6.18.32-dagu-aosp`、`kernelrelease.txt`、`SHA256SUMS.txt`。

## 6. 尚未移植 / 待实机验证

以下项目在 4.19 dagu 参考树中存在，但主线 6.18 / 本仓库尚未完成驱动移植或未验证，列出供后续补齐：

1. ~~Himax SPI 触控~~：已移植（`himax-dagu.c`，见第 1 节硬件表与 `docs/REFERENCES.md`），待真机实测触摸坐标/多点/休眠唤醒。
2. **AW8697 线性马达**：4.19 `drivers/input/misc` 下的 out-of-tree 驱动未移植；DTS 节点暂为 `disabled`。
3. **Nanosic WN8031F Pogo 键盘（I2C2）** 及其霍尔/电源管理：未移植。
4. **相机传感器**：dagu 使用 S5KJN1 / OV02B1B / IMX596；当前只启用 CAMCC/CCI/CAMSS 控制器，传感器、EEPROM、AF 驱动需按主线 `CAMSS`+CCF 框架重写。
5. **热管理 ADC 标定**：dagu 原厂 ADC 通道（`batt_therm`、`sc8551a_therm`、`quiet_therm`、`lcd_therm` 等）与 elish 不同，尚未迁移到 dagu DTS；当前依赖 TSENS/PMIC/充电芯片自身保护。
6. **USB 超速 / DP 输出 / PS5169 redriver**：当前仅启用 USB2.0 高速 OTG；原厂 USB0 超速 + QMP DP 与 I2C17 PS5169 待接入。
7. **OTG 供电、Pogo 键盘主机模式、IDT P9418 反向充电守护（安全专项）** 未启用。
8. **固件路径**：DTS 按 `qcom/sm8250/xiaomi/dagu/{adsp,cdsp,slpi,venus}.mbn`、`a650_zap.mbn` 命名；AOSP ROM 的 `/vendor/firmware_mnt/image` 若使用其它前缀，请同步修改 `sm8250-xiaomi-dagu-common.dtsi`。CI 默认将 `firmware_class.path=/vendor/firmware_mnt/image` 写入 cmdline，不内置专有固件。
9. **实机验证**：显示初始化/背光/RTC/充电/功耗/120 Hz/双电芯电量等均需真机 `fastboot boot` 复测。
