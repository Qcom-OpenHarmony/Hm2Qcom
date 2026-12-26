# Hm2Qcom

Reproducible porting toolkit for running commercial **HarmonyOS 7.0 (`QXS-W20 207.0.0.130`)** on Qualcomm Snapdragon tablets.

## Supported Devices

| Device | Model | SoC / GPU | Kernel | Display | Status & Guide |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **OnePlus Pad 3 Pro** | `OPD2513` | SM8850 / Adreno 840 | GKI 6.12 | 3392×2400 @ 144Hz | Primary target (root scripts below) |
| **OnePlus Pad Pro** | `OPD2404` | SM8650 / Adreno 750 | Linux 6.1.141 | 3000×2120 @ 144Hz | Full cold-boot port — see [`devices/opd2404/README.md`](devices/opd2404/README.md) |

## Features
- **One-command offline build**: `./scripts/hm2qcom.sh` fetches, unpacks, patches, and repacks `boot.img`, `init_boot.img`, and sparse `super.img` (Android LP v10.2, fits inside stock 15.48 GiB `super` without repartitioning).
- **Full `sys_prod` preserved by default** (EROFS LZ4) with `OnePlus Pad 3 Pro` / `OPD2513` / `Snapdragon 8 Elite Gen 5` branding and cloned `hw_oem/OPD2513` cust layer (resolves `/sys_prod/variant/region_comm/china` and `/system/variant/tablet/{base,china}` for native 6×10 tablet desktop layout).
- **Zero kernel rebuild required** on SM8850 GKI 6.12:
  - `libcode_sign_utils.z.so` (9 sites): cleanly handles absent Huawei `fs/code_sign` / `/dev/code_sign` so all ~209 preinstalled apps install normally.
  - `libuserauthservice.z.so` (6 sites): cleanly handles absent Kirin TEE so `useriam` reaches `bootevent.useriam.fwkready=true` with 0 enrolled credentials (no "reboot requires password" lockscreen stall).
  - `libbms.z.so` (`CheckShellInstall`): enables `bm install` from shell.
  - `librender_service_base.z.so` (`CommitTransaction` `TF_ASYNC` → `TF_SYNC`): supplies binder sender PID on Linux binder.
  - `librender_service.z.so` (`PhysicalScreenInit`): classifies internal DSI panel properly.
  - `libEGL_mesa.so` (2 sites) + `/system/etc/drirc`: exposes native 10-bit `RGBA_1010102` EGL configs via Zink + Turnip (unblocks wide-gamut GLES apps such as HiNote `PenKit` `InfiniteEngine`).
  - Pure-SW RKC `libhuks_engine_core_standard.z.so` + fast-negative `tee_unavailable` responder.
- **Adreno 840 Turnip Vulkan NV12/YUV support**: patches in `patches/turnip_ohos_nv12.patch` + `patches/turnip_tu_ohos.cc` add `VkExternalFormatOHOS` (`VK_FORMAT_UNDEFINED` + `externalFormat`) in `tu_GetNativeBufferPropertiesOHOS`, `vk_ycbcr_conversion.c`, `vk_image.c`, and multi-plane layout re-initialization in `tu_image_bind` for NV12/NV21/I420/YV12/P010 video surfaces.
- **Native 3392×2400 @ 120Hz/144Hz IPS LCD display** + `pad3pro_tp_bridge -r 270` touch + Wi-Fi + USB/TCP root HDC (`SELINUX=permissive`).

## Usage

### Build images
```bash
./scripts/hm2qcom.sh --skip-fetch --skip-unpack   # incremental rebuild from cached work/
./scripts/hm2qcom.sh                              # full end-to-end download + unpack + patch + repack
```

### Stage to Windows & flash via fastboot
```bash
./scripts/flash_hm2qcom.sh --copy-only            # stage to C:\temp\pad3pro_hm2qcom\ only
./scripts/flash_hm2qcom.sh --wipe                 # wipe userdata and flash boot_a, init_boot_a, super
./scripts/flash_hm2qcom.sh                        # dirty-flash update (keeps /data)
```
