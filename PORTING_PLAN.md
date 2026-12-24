# HarmonyOS 7.0 (`QXS-W20 207.0.0.130`) → OnePlus Pad 3 Pro (SM8850) 移植分析与脚本架构方案

> **目标**：基于现有已跑通的 OnePlus Pad 3 Pro OpenHarmony 7.0.0.39（Linux 6.12.69 SM8850 内核 + 自研 SM8850 全套 HAL/VDI + Mesa Turnip/Zink），将华为 MatePad Edge（`QXS-W20`）最新商用 **HarmonyOS `207.0.0.130(SP12C00E130R6P5)`** 移植至一加平板 3 Pro，最终沉淀为 `Hm2Qcom` 一键移植打包脚本。
>
> **边界与约束**：
> - `SELINUX=permissive`（`enforcing=0` + `/system/etc/selinux/config` 设为 `permissive`）；
> - 不需要适配：**手电筒、蓝牙音箱（A2DP/HFP）、温控闭环、手写笔**；
> - **不改动 UFS GPT 分区表、不扩容 `super`**，保持纯 `fastboot flash` 一键刷入、无损回退。

---

## 1. 固件包下载与精确体积拆解

通过 `haucet online search QXS-W20` 获取到最新完整 Recovery 固件 **`QXS-W20 207.0.0.130(SP12C00E130R6P5)`**（全部已下载至 `downloads/QXS-W20_207.0.0.130/` 并通过 SHA-256 校验）：

| 包文件 | 原始体积 | 内含目标分区与实际格式 | 移植处理策略 | 移植后体积估算 |
| :--- | ---: | :--- | :--- | ---: |
| `update_full_base.zip` → `system.img` | **4.61 GiB** | EROFS (`LZ4_0PADDING`) | 保留主体 + 最小化补丁，重打包 EROFS(LZ4) | **~4.62 GiB** |
| `update_full_base.zip` → `sys_prod.img` | **11.54 GiB** | **未压缩 ext4**（含 **2.77 GiB 纯空闲块** + **4.6 GiB 麒麟 NPU `ai_model`** + 1.2 GiB `anco_hmos.img` + 1.0 GiB `HwAIEngine`） | 剔除 2.77 GiB 空闲块 + 4.6 GiB 麒麟专属 `ai_model`（可选剔除 `anco_hmos.img`/`HwAIEngine`），转 **EROFS(LZ4)** 或紧凑 ext4 | **~2.5 ~ 3.8 GiB**（即便全留仅去空块转 EROFS 也 < 7 GiB） |
| `update_full_preload_*.zip` → `preload.img` | **2.84 GiB** | EROFS（99.9% 为 16 个可卸载第三方商业 App，元数据仅 68 KiB） | 清空 `preload/app/*` 与 `install_list.json`，打成极简空包 | **< 1 MiB** |
| `update_full_base.zip` → `vendor.img` | 443 MiB | 麒麟 X90 专属 vendor | **替换为 Pad 3 Pro OH7 `vendor.img`** + 注入 QXS SELinux CIL/配置与必需适配文件 | **~420 MiB** |
| `update_full_base.zip` → `chip_prod.img` | 400 MiB | 麒麟 X90 专属 chip_prod | **替换为 Pad 3 Pro 精简 `chip_prod.img`**（合并 `hdf_default.hcb` / `hdf_devhost.cfg` / 参数） | **~5 ~ 20 MiB** |
| Pad 3 Pro `vendor_dlkm_a.img` | 145 MiB | SM8850 原厂 GKI 6.12 内核模块 | 原样保留 | **145 MiB** |
| `cust.img` / `version.img` / `patch.img` / `anco_hmos.img` | 6.1M / 32K / 10.3M / 28K | EROFS (`LZ4_0PADDING`) | `cust`/`version`/`anco_hmos` 原样打入 `super`；`patch03` 的 `overlay` 可选直接合入或作为 `patch_hw` 挂载 | **~17 MiB** |
| **合计（`super.img` 总占用）** | — | 实机 `super` 物理大小 **`15.48 GiB`** (`16,626,221,056 B`) | **无需扩容 `super`！剩余 6 ~ 7 GiB 富余空间** | **~7.8 ~ 9.0 GiB** |

> **关键结论**：无需改动 UFS GPT 扩容 `super`！`sys_prod.img` 之所以高达 11.54 GiB 是因为华为把它做成了带 2.77 GiB 空块的未压缩 ext4，且塞了 4.6 GiB 麒麟 NPU (`K6011`) 专属 `ai_model`。仅去空块 + 剔除麒麟 `ai_model` + 转 EROFS(LZ4)，整套 `super.img` 仅 **~8.5 GiB**，离 15.48 GiB 上限还有近 7 GiB 空间。

---

## 2. 核心可行性评估：HDI / ABI 100% 精确对齐

对比解包后的 `QXS-W20 7.0.0.130`（`const.product.software.version=OpenHarmony OpenHarmony-7.0.0.130`）与我们现有的 `OnePlus Pad 3 Pro OH 7.0.0.39`：

| 子系统 | QXS-W20 7.0.0.130 (`system` 侧 Proxy) | Pad 3 Pro OH 7.0.0.39 (`vendor` 侧 Service/VDI) | 兼容结论 |
| :--- | :--- | :--- | :--- |
| **Display Composer** | `1.5` (`libdisplay_composer_proxy_1.0..1.5`) | `1.5` (`libdisplay_composer_service_1.5` + `libdisplay_composer_vendor.z.so`) | ✅ **100% 一致**（支持 144Hz DFPS + 外接 DP） |
| **Display Allocator / Mapper / Metadata** | `1.4` / `1.3` / `1.1` | `1.4` / `1.3` / `1.1` (`libdisplay_buffer_vdi_impl.z.so`) | ✅ **100% 一致** |
| **GPU（Vulkan + OpenGL ES）** | 自带 `libEGL_mesa.so` + **`libgallium-25.0.1.so`（已内建 Zink！）** + `libvulkan.so` 扫描 `/vendor/etc/vulkan/icd.d/*.json` | Mesa 27.0 Turnip Adreno 840 (`libvulkan_freedreno.so`) + Zink GLES | ✅ **100% 一致**（需关 DDGR，切 `GpuApitype=1`） |
| **Audio（6 扬声器 + 双麦全双工）** | `6.1` (`libaudio_manager_service_6.1` / `6.0..6.1`) | `6.1` (`sm8850_audio_{render,capture}_adapter` + `sm8850_spf_bus`) | ✅ **100% 一致** |
| **Sensor（11 颗真实传感器 + 霍尔）** | `3.1` (`libsensor_proxy_3.0..3.1`) | `3.1` (`libsensor_interface_service_3.1` + `sm8850_sensor_vdi`) | ✅ **100% 一致** |
| **Wi-Fi（WCN786x Peach v2）** | `wlan 1.3` + `wpa 2.0` + `chip 2.0` | `wlan 1.3` + `wpa 2.0` + `chip 2.0` + `pad3pro_pd_mapper`/`wowlan` | ✅ **100% 一致** |
| **Bluetooth（开关/扫描）** | `hci 1.0` (`libbt_vendor.z.so`) | `hci 1.0` (`libbt_vendor.z.so` + `pad3pro_bt_prewarm`) | ✅ **100% 一致** |
| **Video Codec（VPU40 硬解/硬编）** | `4.0` (`libcodec_proxy_4.0`) | `4.0` (`libcodec_component_manager_service_4.0` + `libOMX_Core.z.so`) | ✅ **100% 一致** |
| **Camera（后 13M + 前 8M）** | `1.0..1.6`（`libcamera_service.z.so` 实际链接 `1.0..1.6`） | `1.0..1.6` (`libcamera_host_vdi_impl_1.0.z.so`) | ✅ **100% 一致** |
| **Power / Battery / S3 深睡** | `power 1.3`（`libpowermgrservice.z.so` 链接 `1.3`）+ `battery 2.0` | `power 1.3` + `battery 2.0` + `pad3pro_chg_type` | ✅ **100% 一致** |
| **HUKS 密钥库（无麒麟 TEE）** | `1.2` (`libhuks_hdi_service_1.2.z.so`, passthrough) | `1.2`（纯软件每机随机 RKC 引擎，仅依赖 `libc.so` + `libhilog.so`） | ✅ **100% 一致**（直接顶替麒麟 TEE 后端） |
| **Input / USB** | `input 1.0` / `usb_*` | `input 1.0` + `pad3pro_tp_bridge` + ConfigFS `hdc` | ✅ **100% 一致** |

---

## 3. 移植关键技术点与必踩坑排查清单（8 大关口）

按启动链路从底层到上层梳理每个必须处理的关键点：

### 关口 1：Kernel 与 First-Stage Ramdisk（绕过华为 HVB/RVT，保留高通 GKI 模块加载）
- **内核（`boot.img`）**：
  - 复用现有 SM8850 Linux `6.12.69`（已含 `CONFIG_EROFS_FS=y`、`CONFIG_EROFS_FS_ZIP=y`、`CONFIG_ACCESS_TOKENID=y`、`CONFIG_ANDROID_BINDER_IPC/FS=y`、`CONFIG_SECURITY_SELINUX=y`、`CONFIG_F2FS_FS=y`、`CONFIG_EXT4_FS=y`、`CONFIG_DM_LINEAR=y`、`CONFIG_PSTORE_RAM=y`）。
  - cmdline 保持：`ohos.boot.hardware=pad3pro default_boot_device=soc/1d84000.ufshc hardware=pad3pro ohos.boot.sn=4C74D434 firmware_class.path=/vendor/firmware enforcing=0`。
  - **潜在内核补充（按首启实测决定）**：商用鸿蒙存在 `/dev/xpm`、`/proc/sys/kernel/xpm/xpm_mode`、`/dev/code_sign`、`/proc/sys/fs/verity/require_signatures`、`hmdfs` 等节点调用。首阶段先通过 `system` 侧配置关闭（见关口 5）；若 `appspawn`/`local_code_sign` 在缺少 `/dev/xpm` 或 `/dev/code_sign` 时拒绝拉起应用，可在 `kernel_qcom_sm8850` 中补最小兼容 stub 驱动（不破坏 GKI KABI）。
- **Ramdisk（`init_boot.img`）**：
  - **绝不使用 QXS-W20 原版 `init_early`**（强制校 HVB/RVT 且无高通 UFS/DWC3 GKI `.ko` 加载与 Android LP `super` 解析）。
  - **复用并扩展 Pad 3 Pro OH7 `init_boot.img`（`super_lp_init.c`）**：
    1. 在 ramdisk 根目录下补齐全部挂载点：`/vendor`、`/sys_prod`、`/chip_prod`、`/cust`、`/version`、`/preload`、`/patch_hw`、`/anco_hmos`、`/vendor/dlkm`、`/log`、`/metadata`、`/config`、`/data`、`/misc`；
    2. `fstab.required` 同时支持 `erofs` 与 `ext4`（因为 QXS `system` 是 `erofs`，Pad 3 Pro `vendor` 是 `ext4`，`sys_prod`/`cust`/`version`/`preload`/`patch_hw`/`anco_hmos` 为 `erofs`），在 `switch_root` 到 QXS `/system/bin/init` 前全部挂载就位；
    3. 核查 `super_lp_init.c` 中是否会自动映射所有 `super` 内的逻辑分区（已确认：`ParseAndMapSuper` 遍历全部 LP 分区表并自动建 `/dev/block/mapper/<baseName>` 软链，**零改 C 代码即可支持新增的 `cust`/`version`/`preload`/`patch_hw`/`anco_hmos`**！只需更新 `fstab.required` 和 `fstab.pad3pro`）。

### 关口 2：Second-Stage `init` 与 `fstab.pad3pro`
- QXS-W20 `/system/etc/init.cfg` 在 `pre-init` 阶段调用：
  - `mount_fstab_sp /vendor/etc/fstab.${ohos.boot.hardware}`
  - 导入 `/vendor/etc/init.${ohos.boot.hardware}.cfg` 和 `/vendor/etc/init.${ohos.boot.hardware}.usb.cfg`
- 因此在 `vendor/etc/fstab.pad3pro` 中需将：
  - `/usr`、`/sys_prod`、`/cust`、`/version`、`/preload`、`/patch_hw`、`/anco_hmos` 指向 `/dev/block/mapper/*`（`erofs`, `ro`, 去掉 `hvb` 标志）；
  - `/vendor`、`/chip_prod`、`/vendor/dlkm` 指向 `/dev/block/mapper/*`（`ext4`, `ro`）；
  - `/data` 指向 `/dev/block/by-name/userdata`（`f2fs`，**去掉 `hmfs` 与 `fscrypt=...` 加密参数**）；
  - `/vendor/firmware_mnt`、`/vendor/dsp`、`/vendor/bt_firmware`、`/vendor/soccp_firmware`、`/mnt/vendor/persist` 保持 Pad 3 Pro 现有挂载；
  - `/log` 用 `tmpfs` 或 `mkdir /data/log` 绑定，避免因无物理 `log` 分区报错。

### 关口 3：SELinux `permissive` + Split Policy 兼容（极易踩坑！）
- QXS-W20 `/system/etc/selinux/config` 默认是 `SELINUX=enforcing` → 脚本必须强制改为 **`SELINUX=permissive`**。
- **关键坑点**：QXS-W20 使用 **Split SELinux CIL**（`system/etc/selinux/system*.cil` + `vendor/etc/selinux/prebuild_sepolicy` + `vendor/etc/selinux/vendor*.cil`）。若直接用 Pad 3 Pro OH7 的 `vendor/etc/selinux/`，`init` 合并编译策略时会因 CIL 版本/哈希不匹配失败。
- **解法**：将 QXS-W20 原版 `vendor/etc/selinux/` 整套移植进 Pad 3 Pro `vendor/etc/selinux/`（再追加 Pad 3 Pro 自定义 binary 的 `file_contexts` 条目），配合 `SELINUX=permissive` + `enforcing=0`，策略加载 100% 通过且零拦截。

### 关口 4：Bring-up 救命通道——强开 Root/Shell USB `hdc`
- 商用版 QXS-W20 在多处锁死了调试通道：
  - `system/etc/param/ohos.para`：`const.secure=1`、`const.debuggable=0`
  - `system/etc/param/hdc.para`：`persist.hdc.mode.usb="disable"`
  - `sys_prod/etc/param/hw_defaults.para`、`variant/hw_oem/QXS-W20/...`、`variant/region_comm/china/...`：**三处均设了 `const.usb.port.user_hdc.disable=true`！**
  - `system/etc/init/hdcd.cfg`：`const.secure=1` 时强制 `const.hdc.secure=1`（需要主机密钥授权弹窗，黑屏阶段无法点确认！）
- **解法**：移植脚本统一覆写上述参数：
  - `const.secure=0`、`const.debuggable=1`、`const.hdc.secure=0`、`const.security.developermode.state=true`
  - `const.usb.port.user_hdc.disable=false`、`persist.hdc.mode.usb=enable`、`persist.hdc.auth_bypass=1`、`persist.hdc.control=true`
  - 保留 `init.pad3pro.usb.cfg` + `pad3pro_diag.sh` UDC 保活（`a600000.dwc3`），确保就算桌面未起也能 `hdc shell` 直接抓 `hilog` 和 `dmesg`！

### 关口 5：去除麒麟 TEE / HMDFS / 强制签名校验依赖
1. **TEE (`teecd`)**：删除 `/system/etc/init/teecd.cfg`（及 `tlogcat.cfg`），避免找不到 `/dev/tc_ns_client` 无限重启。
2. **HUKS**：保留 Pad 3 Pro OH7 的纯软件 RKC `/vendor/lib64/passthrough/libhuks_hdi_service_1.2.z.so`（+ `libhuks_engine_core_standard.z.so`）并确保 `/system/bin/hks_compatibility_bin` 存在；如 `huks_service` 启动异常，检查 `huks_service.cfg` 权限与 `/data/data/huks_service` 目录。
3. **HMDFS / 存储挂载**：
   - 将 `system/etc/param/distributed_file.para` 改为 `const.distributed_file_property.enabled=false`，复用已验证的 `LocalMount` 路径；
   - 关闭 `/data` 的 `fscrypt` / `fbex` 加密路径（避免 `storage_daemon` 访问 `/dev/fbex_cmd` 失败阻塞用户 100 解锁）。
4. **XPM / CodeSign / fs-verity**：
   - 注释或移除 `system/etc/init/key_enable.cfg` 中的 `write /proc/sys/fs/verity/require_signatures 1` 与 `xpm_mode 5`（防止内核无对应 sysctl 报 init 错误）；
   - 首启实测 `appspawn` / `bundle_framework` 对 `/dev/xpm` 与 `/dev/code_sign` 的容错性：若其仅打 warning 后放行则零改动；若硬阻塞则按需通过极简内核 stub 模块或系统参数旁路。

### 关口 6：GPU（Adreno 840 Turnip + Mesa Zink）与显示 / 144Hz HGM 适配
1. **Vulkan ICD 与 Musl Namespace**：
   - QXS-W20 的 `ld-musl-namespace-aarch64-New.ini` 把 GPU 驱动放在 `passthrough` 命名空间（`/vendor/lib64/passthrough/`）。
   - 将 Pad 3 Pro 的 `libvulkan_freedreno.so` 放入 `/vendor/lib64/passthrough/libvulkan_freedreno.so`（同时在 `/vendor/lib64/` 建软链），并写 `/vendor/etc/vulkan/icd.d/freedreno_icd.aarch64.json` 指向它。
   - 检查 `/system/etc/vulkan/igraphics/vulkan/implicit_layer.d/VkLayer_iGraphics.json`：若该华为隐式层在 Turnip 上导致 `vkCreateInstance` 异常，直接移除该 JSON。
2. **OpenGL ES（Mesa Zink）**：
   - QXS-W20 `/system/lib64/` **已经内置了 `libEGL_mesa.so` 和 `libgallium-25.0.1.so`（带 Zink）**！
   - 在 `/vendor/lib64/passthrough/`（与 `/vendor/lib64/`）放置 `libEGL_impl.so -> /system/lib64/libEGL_mesa.so`、`libGLESv1_impl.so`、`libGLESv2_impl.so`、`libGLESv3_impl.so -> libGLESv2_impl.so`。
3. **关闭 DDGR，切换标准 Skia-Vulkan**：
   - QXS-W20 默认 `persist.sys.graphic.GpuApitype=2`（华为麒麟 DDGR）、`persist.rosen.disableddgr.enabled=0`；
   - 脚本强制覆写为 **`persist.sys.graphic.GpuApitype=1`**、**`persist.rosen.disableddgr.enabled=1`**、**`const.graphic.gl_to_vk_support=true`**，直接走已验证的 Turnip Skia-Vulkan 渲染通路。
4. **面板参数与 144Hz 刷新率**：
   - `sys_prod/etc/window/resources/display_manager_config.xml`：适配 Pad 3 Pro `3392×2400` 屏幕（`dpi=320`，`pcModeDpi=280`，保留 `externalScreenDefaultMode=mirror`、`supportRotateWithSensor=true`）。
   - `sys_prod/etc/graphic/hgm_policy_config.xml`：QXS 原版开了 OLED `<Ltpo name="switch" value="1"/>`（`maxTE=240`），需替换为 Pad 3 Pro IPS LCD 专用的 `switch=0`、`maxTE=360`/`maxTE144=432`、支持 `60/90/120/144Hz`（并补齐 `padmode`/`pcmode` 的 `refresh_rate_4settings` 节）。

### 关口 7：Vendor / Chip_Prod 混合构建与 HDF Host 对齐
- **主体采用 Pad 3 Pro OH7 `vendor.img`**（包含所有已验证的 SM8850 自研 HAL/VDI、固件、WCN786x 驱动模块配置、`pad3pro_*` 守护进程、`hexagonrpcd`）。
- **需核对并对齐的差异项**：
  1. `vendor/etc/hdfconfig/hdf_default.hcb` & `chip_prod/etc/hdfconfig/hdf_default.hcb` & `vendor/etc/init/hdf_devhost.cfg`：
     - 确保 Pad 3 Pro 实际拥有的 Host（`composer_host`、`allocator_host`、`power_host`、`audio_host`、`blue_host`、`camera_host`、`sensor_host`、`codec_host`、`wifi_host`、`wpa_host`、`hostapd_host`、`vibrator_host` 等）的 `-i <hostId>` 与 `hdf_default.hcb` 完全一致；
     - 去掉麒麟专属 Host（`nearlink_host`、`off_find_host`、`wiseplay_host`、`riladapter_host`、`hinetmanager`、`thp_host` 等），避免无限崩溃拉起拖慢开机。
  2. `vendor/etc/init.pad3pro.cfg`：
     - 保持 Pad 3 Pro 所有硬件初始化（`binderfs`、`pad3pro_modload`、`pad3pro_tp_bridge -r 270`、`pad3pro_pd_mapper`、`hexagonrpcd`、`pad3pro_wowlan`、`pad3pro_bt_prewarm`、`pad3pro_chg_type`、`pad3pro_rtc_sync`、`pad3pro_mark_boot_ok`、`s2idle` 等）；
     - 同时确保 `/vendor/etc/selinux/` 来自 QXS-W20。
  3. **多屏 Display Composer 补丁**：QXS-W20 `system` 侧与 Pad 3 Pro `vendor` 侧的 `libdisplay_composer_service_1.5.z.so`（已含我们修复的多屏 `vBlankCbs_` map 补丁！）直接放在 `vendor` 生效，**内屏 144Hz + 外接 DP Alt Mode 开箱保留**。

### 关口 8：双模式（平板 / PC 模式）与设备标识参数
- QXS-W20（MatePad Edge）本身就是双模式平板，支持 `tablet` + 2in1 桌面。
- 保留 `const.product.devicetype=tablet`、`const.pcsceneboard.tablet_style=1`、`const.bms.supportAppTypes=default,tablet,phone,2in1`；
- 按需微调 `const.settings.processor_info_display`（如 `Snapdragon 8 Elite Gen 5`）、`const.product.name=OnePlus Pad 3 Pro`、`const.product.model=OPD2513`（注意：部分华为应用商店/云服务可能依赖 `const.product.model=QXS-W20` / `const.product.brand=HUAWEI`，可作为脚本可选项 `--brand huawei|oneplus`！默认保留华为机型伪装保证应用市场与系统服务兼容）。

---

## 4. `Hm2Qcom` 移植工具与目录架构设计

目标是在 `/home/vink/device_qcom_ohos_oneplus/Hm2Qcom`（独立 Git 仓）中打造一套**幂等、模块化、声明式配置驱动、一键产出 `boot.img` + `init_boot.img` + `super.img`** 的移植工具链：

```text
Hm2Qcom/
├── .gitignore                  # 忽略 downloads/、work/、out/、*.img、*.zip 等大产物
├── PORTING_PLAN.md             # 本文档：分析与架构设计
├── config/
│   ├── qxs_w20_7.0.0.130.json  # 目标固件版本、下载地址、SHA256、裁剪清单
│   └── pad3pro_overlay.json    # 一加平板3Pro 硬件参数、分区大小、参数覆写表
├── overlays/                   # 版本受控的最小化覆盖文件（文本配置）
│   ├── ramdisk/                # fstab.required（支持 erofs+ext4 全分区）
│   ├── vendor/                 # init.pad3pro.cfg、init.pad3pro.usb.cfg、fstab.pad3pro、vulkan icd json
│   ├── sys_prod/               # hgm_policy_config.xml、display_manager_config.xml、参数补丁
│   └── system/                 # selinux/config (permissive)、distributed_file.para、hdc 调试覆写
├── scripts/
│   ├── 01_fetch_hmos.py        # 调用 haucet/aria2c 自动查包、断点续传、SHA-256 校验
│   ├── 02_unpack_hmos.sh       # 调用 haucet unpack/erofs/ext4 解包 QXS 固件与 Pad3Pro OH7 基线镜像
│   ├── 03_patch_partitions.py  # 幂等应用 overlays + 裁剪 sys_prod/preload + 合并 Pad3Pro vendor/HAL + SELinux/HDC/GPU 补丁
│   ├── 04_repack_super.sh      # 调用 haucet erofs repack + mksuper.py + img2simg + mkbootimg 生成刷机三件套
│   └── hm2qcom.sh              # 一键总入口（支持 --step / --keep-ai / --keep-anco / --brand / --flash-dry-run）
├── downloads/                  # [gitignored] 原始固件 zip
├── work/                       # [gitignored] 解包与暂存工作树
└── out/                        # [gitignored] 最终刷机产物 (boot.img, init_boot.img, super.img, SHA256SUMS)
```

---

## 5. 分阶段实机 Bring-up 验证计划（待你确认后执行）

1. **阶段 1（脚本骨架 + 首版能进 `hdc shell` 的最小可启动包）**：
   - 先用本地已有的 `/mnt/c/temp/pad3pro_flash/`（最新 OH7 `boot.img`、`init_boot.img`、`super.img`）提取 Pad 3 Pro `vendor`/`vendor_dlkm`/`chip_prod`/`ramdisk` 作为高通侧基线（零需重编远端 OH7，数分钟即可出包！）；
   - 产出首版 HMOS `init_boot.img` + `super.img`（复用现有 `boot.img`）；
   - 刷机（仅在你明确指令后执行）验证：UFS 挂载 → `dm-linear` 全部逻辑分区挂载 → `/system/bin/init` 启动 → SELinux `permissive` → `hdc shell` 连上并导出完整 `dmesg` + `hilog`。
2. **阶段 2（点亮开机动画 + 商用桌面 SceneBoard + 触控 + 144Hz）**：
   - 校验 `composer_host` / `allocator_host` / `render_service` 加载 Turnip Vulkan + Zink GLES；
   - 排查 `storage_daemon` / `huks_service` / `appspawn` / `foundation` 启动链路，解决任何 `xpm`/`code_sign`/权限阻塞直到进入桌面。
3. **阶段 3（全功能回归：Wi-Fi / 音频全双工 / 传感器 / 双摄 / 硬编解码 / S3 深睡 / DP Alt Mode）**：
   - 逐项核验既有高通硬件能力在商用鸿蒙 7.0 上正常运作，并将所有修复固化回 `Hm2Qcom/overlays/` 与 `Hm2Qcom/scripts/`。
