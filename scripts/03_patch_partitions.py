#!/usr/bin/env python3
"""
03_patch_partitions.py - Idempotently stage and patch QXS-W20 HMOS 7.0.0.130 + Pad 3 Pro SM8850 partitions.

Uses hardlink staging (cp -al) for large trees (system, sys_prod, preload) and always unlinks
before writing modified files so work/qxs_fs/ remains pristine.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

from device_profile import DEFAULT_DEVICE_ID, load_device_profile, load_merged_config

# Verified common binary patches for QXS-W20 207.0.0.130(SP12) system libraries.
COMMON_SYSTEM_BINARY_PATCHES = (
    (
        "lib64/libbms.z.so",
        "925176f764cf32ca09f67c6cca2cbde0006c5b5da225ca131eedec8bc700898c",
        # VA 0x4040b8 (FOFF 0x4030b8) in BaseBundleInstaller::CheckShellInstall:
        # NOP `TBZ W0, #0, loc_404104` after IsRdDevice() to allow bm/shell install.
        ((0x4030B8, "60020036", "1f2003d5"),),
    ),
    (
        "lib64/libhapverify.z.so",
        "09884505f5263a8eeb9fb82c80c670fa744d6e4e4d9b9427af647fa57a867662",
        # VA 0x3258c (FOFF 0x3158c) in TrustedRootCa::FindMatchedRoot:
        # Change `B.NE loc_325b0` (21010054) to unconditional `B loc_325b0` (09000014)
        # so the built-in OpenHarmony Application Root CA in /system/etc/security/trusted_root_ca.json
        # is not skipped when devMode == 2 (commercial mode without devices_security_interface_service).
        # Allows pre-installed OpenHarmony-CA-signed system HAPs (e.g. PaeoniaOSDeviceServices)
        # to pass BMS PKCS7 verification cleanly.
        ((0x3158C, "21010054", "09000014"),),
    ),
    (
        "lib64/libcode_sign_utils.z.so",
        "122de03cb505c81e225fe5b435b0f44d93a5f2c806c68a54bffcd50b4b2cfade",
        # Bypass kernel fs/code_sign ioctls (0x40806685/0x408066C8) and /dev/code_sign
        # which are absent in SM8850 GKI 6.12 kernel -> return CS_SUCCESS (0).
        (
            (0x1BE94, "8f0000f0efad45f9", "00008052c0035fd6"),  # ProcessCodeSignBlock
            (0x1B408, "8f0000f0efad45f9", "00008052c0035fd6"),  # EnableCodeSignForFile.cfi
            (0x1C6B0, "8f0000d0efad45f9", "00008052c0035fd6"),  # EnforceCodeSignForFile(path).cfi
            (0x1B264, "8f0000f0efad45f9", "00008052c0035fd6"),  # EnforceCodeSignForFile(path,sig,len).cfi
            (0x1C338, "8f0000d0efad45f9", "00008052c0035fd6"),  # EnableKeyInProfile.cfi
            (0x1C468, "7f2303d5ff8300d1", "00008052c0035fd6"),  # RemoveKeyInProfile.cfi
            (0x1C4F4, "7f2303d5ffc300d1", "00008052c0035fd6"),  # EnableKeyForEnterpriseResign.cfi
            (0x1C584, "7f2303d5ffc300d1", "00008052c0035fd6"),  # RemoveKeyForEnterpriseResign.cfi
            (0x1C61C, "7f2303d5ffc300d1", "00008052c0035fd6"),  # RemoveKeyInProfileCertSn.cfi
        ),
    ),
    (
        "lib64/libsps_binary_security_service.z.so",
        "aa6ba5a994b7c6372f114d701038bc56a9b2d9982595cb2a754ab2764115617f",
        # VA 0x8f234 (FOFF 0x8e234) in BinarySecurity::FileUtils::IsSignEnforce(int fd, bool& isEnforce):
        # Return BSS_OK (0) with *isEnforce = true (`mov w8, #1; strb w8, [x1]; mov w0, #0; ret`).
        # Matches the libcode_sign_utils.z.so stub above (SM8850 GKI 6.12 lacks Huawei fsverity/code_sign
        # ioctls, so extracted HNP / HAP private binaries do not have FS_VERITY_FL set in FS_IOC_GETFLAGS).
        # Fixes HNP install failure (code 9568407 / BSS CheckIsSignEnforce ret=1006206083).
        ((0x8E234, "0f0300b0ef7d42f9ef011dcaef011eca", "280080522800003900008052c0035fd6"),),
    ),
    (
        "lib64/libnative_image.so",
        "9d2096b74eee15e6ace69100a7154cc28425cef9db696598be3e478f788439ed",
        # VA 0x1945c (FOFF 0x1845c) in OHOS::SurfaceImage::CreateEGLImage:
        # NOP `bl .eglTerminate` (650a0094 -> 1f2003d5) on eglCreateImageKHR failure.
        # SurfaceImage obtains eglDisplay via eglGetCurrentDisplay() (the process-wide shared
        # display); calling eglTerminate on it destroys Chromium/Electron's active EGLDisplay,
        # causing permanent EGL_NOT_INITIALIZED / white screen on any failed NativeImage import.
        ((0x1845C, "650a0094", "1f2003d5"),),
    ),
    (
        "lib64/librender_service_base.z.so",
        "993e96cb59ba717f44fcf02df801ef5ca63b7f0ea031d846abcf4357914e3408",
        # VA 0x44419c (FOFF 0x44319c) in RSClientToRenderConnectionProxy::CommitTransaction:
        # MOV W1, #1 (TF_ASYNC) -> MOV W1, #0 (TF_SYNC) so Linux binder supplies sender PID.
        ((0x44319C, "21008052", "01008052"),),
    ),
    (
        "lib64/librender_service.z.so",
        "3de4393920c28f72949f0501f4d869c86385142c853202ad42bf1418834ece7a",
        (
            # VA 0x63c3e8 (FOFF 0x63b3e8) in RSScreen::PhysicalScreenInit:
            # CMP W8, #10 (DISP_INTF_PANEL) -> CMP W8, #9 (DISP_INTF_MIPI) so Pad 3 Pro's
            # internal DSI panel is classified as BUILT_IN_TYPE instead of EXTERNAL_TYPE.
            (0x63B3E8, "1f290071", "1f250071"),
            # VA 0x7415dc..0x74160c (FOFF 0x7405dc..0x74060c) in RSRenderComposer::ContextRegisterPostTask:
            # ContextRegisterPostTask() runs synchronously inside RSRenderComposer's constructor
            # (via CreateAndInitComposer -> CompThread_0 -> future::wait), BEFORE std::make_shared
            # initializes enable_shared_from_this::__weak_this_. Capturing weak_from_this() in
            # lambda $_6 (off_793790) for the normal GrDirectContext permanently stores {0, 0},
            # so every SkiaImage/SkiaSurface destructor's PostSkImgToTargetThread/PostSkSurfaceToTargetThread
            # drops the detached raw SkImage*/SkSurface* without calling unref(), leaking all
            # CompThread_0 client-composed dmabufs (6.65 GB RAM + exhausting smmu_sde_unsec_cb
            # 4 GB IOVA under DMA_ATTR_DELAYED_UNMAP -> msm_gem_prime_import -22 EINVAL).
            # Switch normal-context registration from $_6 (weak_from_this) to $_5 (off_793730,
            # raw `this`, identical to the protected-context registration right above at 0x741518).
            (0x7405DC, "685640a9550100b4a9420091", "e80313aaf5031faa09000014"),
            (0x74060C, "29411e91", "29c11c91"),
        ),
    ),
    (
        "lib64/libuserauthservice.z.so",
        "88b635d44ca3de2e02779c6c6e9b310616b001576d75be3c9a819a7ec57a437e",
        # Bypass Kirin TEE dependency in UserAuthEngineImpl so useriam initializes cleanly
        # (bootevent.useriam.fwkready=true), reports 0 enrolled credentials instead of
        # GENERAL_ERROR (which caused lockscreen "reboot requires password"), and never aborts.
        (
            (0x728B4, "6f0a00b0effd45f9", "00008052c0035fd6"),  # UserAuthEngineImpl::Init -> 0
            (0x74F08, "4f0a00f0effd45f9", "00008052c0035fd6"),  # UserAuthEngineImpl::GetCredential -> 0 (empty)
            (0x75B9C, "4f0a00d0effd45f9", "00008052c0035fd6"),  # UserAuthEngineImpl::GetUserInfo -> 0 (empty)
            (0x784A0, "2f0a00f0effd45f9", "40018052c0035fd6"),  # UserAuthEngineImpl::GetEnrolledState -> 10 (NOT_ENROLLED)
            (0x97534, "f3060037", "1f2003d5"),                  # ReportFault: NOP tbnz w19, #0, abort_path
            (0x9760C, "73f90736", "cbffff17"),                  # ReportFault: b epilogue instead of tbz
        ),
    ),
    (
        "bin/nwebspawn",
        "6f9598d018f207c4db8f24b458904ae849e1f73a9cf7518a98edd76db690177f",
        # VA 0xdfbc (FOFF 0xcfbc) right before clone@plt in appspawn_server.c:
        # Replace free NOP with `and w2, w2, #0xcfffffff` to clear CLONE_NEWPID | CLONE_NEWUSER
        # (SM8850 GKI 6.12 has CONFIG_PID_NS/USER_NS disabled; fixes ArkWeb/Browser render process launch).
        ((0xCFBC, "1f2003d5", "42740212"),),
    ),
    (
        "lib64/libmemmgrservice.z.so",
        "95074fed8c9c0c16af0827b72673f7030eb59d7700e72b7a879ed0efc6939367",
        # VA 0x18f2e8 (FOFF 0x18e2e8) in MemMgrService::Init:
        # NOP `tbz w0, #0, 0x18f408` after ReclaimStrategyManager::Init() so missing Huawei
        # /dev/memcg/memory.zswapd_* nodes do not abort OnStart before publishing SA:1909
        # (eliminates system-wide 2.4-3.6s GetSaWrap SA:1909 stalls).
        ((0x18E2E8, "00090036", "1f2003d5"),),
    ),
    (
        "lib64/liberms.z.so",
        "aba5cbae71013a04ceb8d61fd70239071156e026a5ffddb5d7746e7a3dce39f8",
        # VA 0x140470 (FOFF 0x13f470) in KeyNegotiationService::CheckKeyNegotiation:
        # NOP `b.eq 0x1404ac` so sideloaded unencrypted AppGallery HAPs (e.g. QQ) are not
        # intercepted by cloud/TEE KeyNegotiationAbility ("正在验证应用").
        ((0x13F470, "e0010054", "1f2003d5"),),
    ),
    (
        "lib64/libactivation_lock_service.z.so",
        "f016050c7a4d4c5e32959a1596869d5f523aebfde2803a14ed079a994f671449",
        # VA 0x4a1c8 (FOFF 0x491c8) in Task::CheckBypass:
        # Return 1 (`mov w0, #1; ret`) so OOBE sceneId=1001 takes the built-in
        # NotifyLocalLockStatus(unlocked) bypass instead of failing with 1010004 (missing Kirin SocId).
        ((0x491C8, "2f0100f0efc141f9", "20008052c0035fd6"),),
    ),
    (
        "lib64/libgallium-25.0.1.so",
        "0a79b6d5e659b563a4f2af4778a4cd812c004653b5da74d6c2882c7ae812b6dc",
        # (1) Redirect build-host hardcoded Mesa SYSCONFDIR/drirc path (/usr1/hmos_for_system/.../etc/drirc)
        #     to /system/etc/drirc so Mesa Zink reads our driconf (disabling GL_EXT_blend_func_extended
        #     so HiShell uses its valid GLSL ES 3.20 2-pass text shader instead of the unported GLES2 DSB shader).
        # (2) VA 0xd26b48 (FOFF 0xd25b48) & VA 0xd26d2c (FOFF 0xd25d2c) in Zink kopper update_swapchain:
        #     Make KOPPER_OHOS (case 3) jump to 0xd26b44 instead of 0xd26b58 and check
        #     `caps.currentExtent.width > 0 && caps.currentExtent.height > 0` via `cmp/ccmp/csel`
        #     (rejecting both 0x0 and 0xFFFFFFFF). Without this, when an Electron/EGL app (e.g. QQ PC)
        #     resizes a NativeWindow (0x0 -> 1x1 -> 1831x1243), vkAcquireNextImageKHR returns
        #     VK_ERROR_OUT_OF_DATE_KHR and update_swapchain passes stale res->width0/height0 (1x1) back
        #     to vkCreateSwapchainKHR -> SET_BUFFER_GEOMETRY(1, 1), permanently trapping the window at 1x1.
        (
            (
                0x977DC,
                "2f757372312f686d6f735f666f725f73797374656d2f7372632f696e6372656d656e742f736f75726365636f64652f6f75742f67656e657269635f67656e657269635f61726d5f36346f6e6c792f67656e6572616c5f616c6c5f7461626c65745f7374616e646172645f6879627269642f746869726470617274792f6d65736133642f6574632f6472697263",
                "2f73797374656d2f6574632f6472697263000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000",
            ),
            (0xD25B48, "0a01090a5f0500313903881a1803891a", "1f01007124c9407a19c1991a38c1981a"),
            (0xD25D2C, "8bffff17", "86ffff17"),
        ),
    ),
    (
        "lib64/libEGL_mesa.so",
        "86246004af2a911150ab9a3a45486c56a03a287ce4d82aca3180187115ec8d85",
        # VA 0x2c450 (FOFF 0x2b450) in ohos_drawable_info (92 bytes in-place):
        # Stock ohos_drawable_info only returned surf->Width/Height cached once at ohos_create_surface.
        # Electron/Chromium apps (e.g. QQ PC post-login windows) create XComponent surfaces at 0x0
        # before SkiaOutputDeviceGL::Reshape sets the real size, causing vkCreateSwapchainKHR(0x0) ->
        # VK_ERROR_SURFACE_LOST_KHR -> permanent fallback to an offscreen dummy texture (white screen).
        # Query OH_NativeWindow_NativeWindowHandleOpt(surf->window, GET_BUFFER_GEOMETRY=1, &H, &W)
        # dynamically when surf->window != NULL (skipped for pbuffers) and clamp <= 0 to 1.
        (
            (
                0x2B450,
                "ff8300d1fd7b01a9fd430091880000f0088543f9080140f9e80700f95f0000b93f0000b9a83840b9680000b9a83c40b9880000b9880000f0088543f9e90740f9080140f91f0109eb81000054fd7b41a9ff830091c0035fd6c6170094",
                "f353bea9f57b01a93f0000b95f0000b9f30303aaf40304aaf50305aaa0a440f9a00000b421008052a2f00091a3e00091d4180094a82647291f01007108c59f1a3f01007129c59f1a680200b9890200b9f57b41a9f353c2a8c0035fd6",
            ),
        ),
    ),
    (
        "lib/virt_service/rgm_engine/isula/lib/liblxc.so.1",
        "e18bc05af408fd023efd38ddb95d4e715eff7a4efbdde8e913341fef94039f32",
        # Patch LXC cgroup2 magic check (0x63677270 CGROUP2_SUPER_MAGIC -> 0x0027e0eb CGROUP_SUPER_MAGIC)
        # so isula/LXC accepts Linux GKI 6.12 cgroup v1 hierarchy when booting AnCo (DroidTong) container.
        (
            (0xC7434, "094e8e52e96cac72", "691d9c52e904a072"),
            (0xC7544, "094e8e52e96cac72", "691d9c52e904a072"),
        ),
    ),
    (
        "bin/virt_service/rgm_engine/isula/bin/lxc-start",
        "1c0ba55159ba988c10ee5dc1588a1a6e8b42a2137df6cefab4037d0853436137",
        # Same cgroup2 -> cgroup1 magic check patch in lxc-start for AnCo container boot.
        ((0xC1D40, "094e8e52e96cac72", "691d9c52e904a072"),),
    ),
    (
        "lib64/libaudio_process_service.z.so",
        "24f6e1e48760234172f4c063728946304cdb6ba6f70219d40a567dd7b6a8e588",
        # VA 0x680c8 (FOFF 0x670c8) in HpaeRendererStreamImpl::HpaeRendererStreamImpl:
        # Replace `tbnz w9, #1, loc_6828c` (290e0837) with unconditional `b loc_6828c` (71000014)
        # so ALL FAST audio renderer streams use 2.5 ms spanSize (120 frames @ 48 kHz)
        # without requiring Huawei's UltraFast bundle whitelist.
        ((0x670C8, "290e0837", "71000014"),),
    ),
    (
        "lib64/libdtd_native_collector.z.so",
        "fbeb643806fefe9d9be187d3ae4848ded6d972676cf7a804beb005b559c76d66",
        # VA 0xf028 (FOFF 0xe028) in CollectRootParam::CollectRootParam:
        # Branch directly to clean epilogue (0xf2cc: `b 0xf2cc`) after vtable + empty unordered_map
        # initialization so CollectRootParam leaves its parameter check map empty and CollectParam::DoCollect
        # reports safe (1) instead of flagging const.secure=0 / const.debuggable=1 as "rootPackage: risk"
        # (which caused softbus_server to disable CoAP/LNN auto-network and broke Huawei Share discovery).
        ((0xE028, "e89301f8", "a9000014"),),
    ),
    (
        "lib64/updateext/libdupdate_engine_service.z.so",
        "3e8efe93130b66c4872a3c72f32c8b7ec5f5cf09ba0486a5df6987b1053f7a76",
        # Block incompatible QXS-W20 system firmware OTA checks (manual, auto/idle, OOBE, CloudRom)
        # while keeping updater_sa enabled for PluginCheckNewVersion (e.g. HwFde_Image / Fusion Dev Engine):
        # (1) VA 0x21a5fc (FOFF 0x2195fc) UpdateServiceImplFirmware::IsAllowCheckNewVersion -> return false (0).
        # (2) VA 0x7a19d8 (FOFF 0x7a09d8) FirmwareEventManager::DoAutoUpgrade -> immediate ret.
        # (3) VA 0x5ab120 (FOFF 0x5aa120) FirmwareIUpdateAdapter::GetUrl -> return empty std::string via [x8].
        (
            (0x2195FC, "4f3c00b0ef9543f9", "00008052c0035fd6"),
            (0x7A09D8, "0f1000d0", "c0035fd6"),
            (0x5AA120, "cf1f0090ef9543f9ef011dca", "1f7d00a91f0900f9c0035fd6"),
        ),
    ),
    # Allow io_uring syscalls (425 io_uring_setup, 426 io_uring_enter, 427 io_uring_register)
    # in app seccomp BPF filters, matching stock libapp_allow_iouring_filter.z.so (raising the
    # BPF_JGE upper bound from 425/426 to 428 for both arm32 and aarch64 tables).
    # Fixes SIGSYS(SYS_SECCOMP) syscall=426 crashes in libuv-based tools (cmake, node, etc.)
    # inside HiShell on GKI 6.12 (stock libapp_custom_filter.z.so allowed 425 while trapping 426!).
    (
        "lib64/seccomp/libapp_filter.z.so",
        "7fef26f6c4507f95b11b4c641f0ba05cde49fc2320b58453fd29610717a04e3d",
        (
            (0xA00, "35000706a9010000", "35000706ac010000"),
            (0xC88, "35000403a9010000", "35000403ac010000"),
        ),
    ),
    (
        "lib64/seccomp/libapp_custom_filter.z.so",
        "651a4cbcdd4559ff4375813f41dcae2be054fa5ec329fb634ac2cdd447aeaccc",
        (
            (0xA28, "35000706aa010000", "35000706ac010000"),
            (0xCD0, "35000403aa010000", "35000403ac010000"),
        ),
    ),
    (
        "lib64/seccomp/libapp_privilege_filter.z.so",
        "626383b00820deb0aed256a8f4252cb6e73351abbc01f43f95412f3353d09e88",
        (
            (0xA00, "35000706a9010000", "35000706ac010000"),
            (0xC78, "35000403a9010000", "35000403ac010000"),
        ),
    ),
    (
        "lib64/seccomp/libapp_atomic_filter.z.so",
        "df2eef989fcbbede2bfca567f42fa9fbea9cec0e1f8dde6e372d859412e73edc",
        (
            (0xA10, "35000706a9010000", "35000706ac010000"),
            (0xDD8, "35000403a9010000", "35000403ac010000"),
        ),
    ),
    (
        "lib64/platformsdk/libace_compatible.z.so",
        "a2e6757571aa1d77a24819135bc8d84f177a107dbb8d2c3796a030db650d3032",
        # VA 0x14129f0 (FOFF 0x14119f0) in IsDirExist (called only by ResourceAdapterImplV2's
        # 4 init/ctor paths at 0x1412584, 0x391a14c, 0x391a420, 0x391a884):
        # Stock appspawn grants apps CAP_DAC_OVERRIDE|CAP_FOWNER (0x0a) and relies on SELinux
        # Enforcing to deny opendir("/") inside app sandboxes. Under SELinux permissive
        # (enforcing=0), CAP_DAC_OVERRIDE bypasses "/" mode 0711 so IsDirExist("/") returns
        # true for Stage-model compressed HAPs whose codePath is "" (packagePath="/", e.g.
        # CeliaKeyboard and pad_sceneboard). That leaves ResourceAdapterImplV2::packagePathStr_
        # set to "/", forcing GetRawfile() down the unpacked-dir FindRawFile()/realpath() path
        # (error 9001005 -> empty source -> blank white IME floating statusBar2 / missing $rawfile
        # SVG icons) instead of returning "resource://RAWFILE/...".
        # After closedir@plt, reject realpath == "/" (0x002f) via `ldrh w8, [sp]; cmp w8, #0x2f;
        # b 0x14129bc` (where `cset w0, ne` returns false for "/" and true for any real subdir).
        ((0x14119F0, "a00f00f9b318b294a00f40f9efffff17", "b418b294e80340791fbd0071f0ffff17"),),
    ),
)

# Feature-gated QXS-W20 system binary patches, enabled per device in devices/<id>/device.json
# or via --enable-feature / --disable-feature.
FEATURE_SYSTEM_BINARY_PATCHES = {
    "skia_input_attachment": (
        (
            "lib64/libskia_canvaskit.z.so",
            "f046f4575e6f2f798a92c2412e85eead7f857c2e09cfbb20fd72a314a4656251",
            # VA 0x6e30ac (FOFF 0x6e20ac) in GrVkCaps::applyDriverCorrectnessWorkarounds:
            # NOP `and x8, x8, #0xffffffffffffff7f` for kQualcomm_VkVendor (0x5143) so
            # fInputAttachmentSupport (bit 7) stays enabled on Mesa Turnip (matching Maleoon/Mali).
            # Prevents falling back to Skia's dstCopy (vkCmdCopyImage) path whose bottom-left Y-flip
            # sampled unwritten scratch memory in the bottom half of 1024x256, corrupting the
            # DynamicBrightnessBlender clock date/lunar row on both lockscreen and home screen.
            ((0x6E20AC, "08f97892", "1f2003d5"),),
        ),
    ),
    "mesa_rgb10": (
        (
            "lib64/libEGL_mesa.so",
            "86246004af2a911150ab9a3a45486c56a03a287ce4d82aca3180187115ec8d85",
            # Device-gated (verified on OPD2404 / SM8650; opt-in on other devices):
            # (1) Replace skipped BGRA_8888 visual entry[3] ({20, 54}) with RGBA_1010102 ({34, 112})
            #     so 10-bit wide-gamut GLES apps (e.g. HiNote PenKit InfiniteEngine) succeed via Zink + Turnip.
            # (2) Redirect hardcoded /usr1/.../etc/drirc path -> /system/etc/drirc.
            (
                (0x144B0, "1400000036000000", "2200000070000000"),
                (
                    0xEF76,
                    "2f757372312f686d6f735f666f725f73797374656d2f7372632f696e6372656d656e742f736f75726365636f64652f6f75742f67656e657269635f67656e657269635f61726d5f36346f6e6c792f67656e6572616c5f616c6c5f7461626c65745f7374616e646172645f6879627269642f746869726470617274792f6d65736133642f6574632f6472697263",
                    "2f73797374656d2f6574632f6472697263000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000",
                ),
            ),
        ),
    ),
    "gravity_rotation_agent": (
        (
            "lib64/platformsdk/libscreen_session_manager.z.so",
            "5043ff4ca89eb35c3b49de17a16e30c6b14c0e4a10c6d1d8b50082096acefc27",
            # Redirect dlopen of Kirin MSDP libmotion_agent.z.so -> our gravity-driven
            # libopd_rot_ag.z.so (subscribes to ADSP SENSOR_TYPE_GRAVITY=257 via libsensor_agent.z.so;
            # leaves original libmotion_agent.z.so untouched for other callers).
            (
                (
                    0x9CACF,
                    "2f73797374656d2f6c696236342f706c6174666f726d73646b2f6c69626d6f74696f6e5f6167656e742e7a2e736f",
                    "2f73797374656d2f6c696236342f706c6174666f726d73646b2f6c69626f70645f726f745f61672e7a2e736f0000",
                ),
            ),
        ),
    ),
    "bt_keyboard_type_fix": (
        (
            "lib64/libmmi-server.z.so",
            "4cb82194a4714bb8530f3adb3f656cf7f21630ac1f4fffc3b5bd44d60a2f900a",
            # Kernel-dependent (upstream Linux / GKI hid-generic merges Keyboard + ConsumerControl
            # into a single evdev node):
            # VA 0x19f768 (FOFF 0x19e768) in OHOS::MMI::InputDeviceManager::GetDeviceSupportKey:
            # Replace `cbz w8, loc_19f78c` (28010034) with unconditional `b loc_19f78c` (09000014)
            # so Bluetooth keyboards reporting KEY_HOMEPAGE (172 -> KEYCODE_HOME) are not prematurely
            # misclassified as KEYBOARD_TYPE_REMOTECONTROL (5) before the KEYCODE_Q check, which caused
            # CeliaKeyboard to see isAlphaKeyboardExist=false (soft keyboard constantly popping up and
            # physical Bluetooth keyboards unable to invoke Chinese IME).
            # Note: behavior varies by kernel HID input splitting; consider enabling/disabling
            # `bt_keyboard_type_fix` if soft keyboard or external BT keyboard IME behaves abnormally.
            ((0x19E768, "28010034", "09000014"),),
        ),
    ),
}

# Verified device-specific vendor library binary patches (keyed by device id).
DEVICE_VENDOR_BINARY_PATCHES = {
    "opd2513": (
        (
            "lib64/libdisplay_composer_vendor.z.so",
            "c823d686b3f41efc6dcb7353af003f2d8a46d6535d73fe713653090be02f3140",
            (
                # VA 0x15c40 (FOFF 0x14c40) in DrmConnector::SetBrightness:
                # Commercial HMOS passes 16-bit backlight levels (0..65535); replace min(level, maxBr)
                # with `lsr w3, w20, #4; nop` to map 0..65535 -> 0..4095 exact while keeping 0..255 scaling.
                (0x14C40, "1f01146b0331941a", "837e04531f2003d5"),
                # VA 0x36c20 (FOFF 0x35c20) in HdiSession::HandleHotplug(int):
                # Unlock HdiSession::mMutex ([sp,#8]) around DoHotPlugCallback (OnHotPlug Binder IPC
                # into render_service) and re-lock afterward to eliminate the AB-BA deadlock that caused
                # 15s render_service SERVICE_BLOCK sysfreeze whenever a DisplayPort cable was plugged in.
                (
                    0x35C20,
                    "a2a28452fc03002a08000012600080526100805202a0a172a3feff90639c3791c4feff9084ec1591e50318aa86118052e703132ae80300b9",
                    "fc03002ab42a40f9b40300b4e00740f988050094880a41a981030012e003132a00013fd6940240f974ffffb5e00740f97c05009412000014",
                ),
            ),
        ),
    ),
}


def unlink_and_write(path: Path, content: str, mode: int = 0o644) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists() or path.is_symlink():
        path.unlink()
    path.write_text(content, encoding="utf-8")
    os.chmod(path, mode)


def unlink_and_copy(src: Path, dst: Path, mode: int | None = None) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    shutil.copy2(src, dst)
    if mode is not None:
        os.chmod(dst, mode)


def patch_para_file(path: Path, updates: dict[str, str]) -> None:
    if not path.is_file():
        return
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    seen = set()
    out = []
    for line in lines:
        stripped = line.strip()
        if not stripped or stripped.startswith("#") or "=" not in stripped:
            out.append(line)
            continue
        key = stripped.split("=", 1)[0].strip()
        if key in updates:
            out.append(f"{key}={updates[key]}")
            seen.add(key)
        else:
            out.append(line)
    for k, v in updates.items():
        if k not in seen:
            out.append(f"{k}={v}")
    unlink_and_write(path, "\n".join(out) + "\n")


def patch_musl_namespace(path: Path, extra_libs: list[str]) -> None:
    if not path.is_file():
        return
    text = path.read_text(encoding="utf-8", errors="replace")
    targets = (
        "namespace.passthrough.inherit.default.shared.libs",
        "namespace.vendor.inherit.default.shared.libs",
    )
    out = []
    for line in text.splitlines():
        replaced = False
        for t in targets:
            if line.strip().startswith(t + " =") or line.strip().startswith(t + "="):
                prefix, val = line.split("=", 1)
                libs = [x.strip() for x in val.strip().split(":") if x.strip()]
                for lib in extra_libs:
                    if lib not in libs:
                        libs.append(lib)
                out.append(f"{prefix}= {':'.join(libs)}")
                replaced = True
                break
        if not replaced:
            out.append(line)
    unlink_and_write(path, "\n".join(out) + "\n")


def hardlink_stage(src: Path, dst: Path) -> None:
    if dst.exists():
        shutil.rmtree(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    subprocess.check_call(["cp", "-al", str(src), str(dst)])


def resolve_overlay(root: Path, profile: dict, rel: str, *, fallback_root: bool = True) -> Path | None:
    dev_overlays = root / profile.get("overlays_dir", "overlays")
    cand = dev_overlays / rel
    if cand.is_file():
        return cand
    if fallback_root:
        fb = root / "overlays" / rel
        if fb.is_file():
            return fb
    return None


def resolve_overlay_dir(root: Path, profile: dict, rel: str, *, fallback_root: bool = True) -> Path | None:
    dev_overlays = root / profile.get("overlays_dir", "overlays")
    cand = dev_overlays / rel
    if cand.is_dir():
        return cand
    if fallback_root:
        fb = root / "overlays" / rel
        if fb.is_dir():
            return fb
    return None


def resolve_src(root: Path, profile: dict, rel: str, *, fallback_root: bool = True) -> Path | None:
    dev_src = root / profile.get("src_dir", "src")
    cand = dev_src / rel
    if cand.is_file():
        return cand
    if fallback_root:
        fb = root / "src" / rel
        if fb.is_file():
            return fb
    return None


def resolve_private_overlay_root(
    root: Path,
    profile: dict,
    private_patches_dir: Path | None,
) -> Path | None:
    """Resolve SOC-scoped overlay root inside optional Hm2Qcom_private_patches repo."""
    if private_patches_dir is None or not private_patches_dir.is_dir():
        return None
    soc_str = str(profile.get("soc", "")).lower()
    soc_candidates: list[str] = []
    if profile.get("soc_id"):
        soc_candidates.append(str(profile["soc_id"]).lower())
    m = re.search(r"(sm\d{4}[a-z0-9_]*)", soc_str)
    if m:
        soc_candidates.append(m.group(1))
    soc_candidates.append("common")
    for key in soc_candidates:
        cand = private_patches_dir / "overlays" / key
        if cand.is_dir():
            return cand
    return None


def stage_system(
    root: Path,
    cfg: dict,
    profile: dict,
    brand_mode: str,
    priv_overlay_root: Path | None = None,
) -> None:
    print("=== [1/5] Staging & patching system (EROFS workspace) ===")
    features = profile.get("features", {})
    overlays_dir = root / profile.get("overlays_dir", "overlays")
    work_subdir = profile.get("work_subdir", "pad3pro_baseline")
    src_ws = root / "work/qxs_fs/system"
    dst_ws = root / "staging/system"
    hardlink_stage(src_ws, dst_ws)

    sys_root = dst_ws / "system"
    sys_dir = sys_root / "system"

    # 1. SELinux permissive
    selinux_cfg = sys_dir / "etc/selinux/config"
    if selinux_cfg.is_file():
        txt = re.sub(r"(?m)^SELINUX=.*$", "SELINUX=permissive", selinux_cfg.read_text(encoding="utf-8"))
        unlink_and_write(selinux_cfg, txt)

    # 2. Disable HMDFS so Linux 6.12 GKI uses LocalMount
    patch_para_file(sys_dir / "etc/param/distributed_file.para", {
        "const.distributed_file_property.enabled": "false",
    })

    # 3. ohos.para (tablet + debuggable + device identity)
    tgt = cfg["target"]
    ohos_updates = {
        "const.secure": "0",
        "const.debuggable": "1",
        "const.build.characteristics": "tablet",
        "const.product.devicetype": "tablet",
        "const.hdc.secure": "0",
        "const.security.developermode.state": "true",
        "const.cust.devmodel": "QXS-W20",
        "const.cust.vendor": "all",
        "const.cust.region": "cn",
    }
    if brand_mode == "oneplus":
        ohos_updates.update({
            "const.product.brand": tgt["brand"],
            "const.product.manufacturer": tgt["manufacturer"],
            "const.product.name": f"\"{tgt['name']}\"",
            "const.product.model": tgt["model"],
            "const.software.model": tgt["model"],
            "const.build.product": tgt["hardware"],
            "const.product.hardwareversion": tgt["model"],
        })
    patch_para_file(sys_dir / "etc/param/ohos.para", ohos_updates)

    # 4. Enable USB/TCP HDC unconditionally in hdc.para & hdcd.cfg
    patch_para_file(sys_dir / "etc/param/hdc.para", {
        "persist.hdc.mode.usb": "\"enable\"",
        "persist.hdc.mode.tcp": "\"enable\"",
        "const.hdc.secure": "0",
        "persist.hdc.auth_bypass": "1",
    })
    hdcd_cfg_p = sys_dir / "etc/init/hdcd.cfg"
    if hdcd_cfg_p.is_file():
        txt = hdcd_cfg_p.read_text(encoding="utf-8")
        txt = txt.replace("\"setparam const.hdc.secure 1\"", "\"setparam const.hdc.secure 0\"")
        txt = txt.replace("\"uid\" : \"shell\",", "\"uid\" : \"root\",")
        txt = txt.replace(
            "\"gid\" : [ \"shell\", \"log\", \"readproc\", \"file_manager\", \"netsys_socket\" ]",
            "\"gid\" : [ \"root\", \"shell\", \"log\", \"readproc\", \"file_manager\", \"netsys_socket\" ]",
        )
        unlink_and_write(hdcd_cfg_p, txt)

    # 5. Disable Kirin-only TEE/HDI & NearLink daemons (teecd/tlogcat/key_enable/nearlink_service).
    #    Keep display_engine_service enabled so powermgr/aps_manager do not spam NF SA:65962.
    #    Keep msdp_musl.cfg enabled with msdp.json trimmed to SA 2902 (devicestatus / DragManager)
    #    so desktop icon drag-and-drop works without loading Kirin-HDI-dependent SAs (2901/2907/etc.).
    for disable_cfg in (
        "teecd.cfg",
        "tlogcat.cfg",
        "key_enable.cfg",
        "nearlink_service.cfg",
    ):
        p = sys_dir / "etc/init" / disable_cfg
        if p.is_file():
            unlink_and_write(p, "{\n    \"jobs\" : [],\n    \"services\" : []\n}\n")

    # 5a. Trim msdp.json to SA 2902 (libdevicestatus_service.z.so) only (DragManager / InteractionManager)
    msdp_prof = sys_dir / "profile/msdp.json"
    if msdp_prof.is_file():
        unlink_and_write(
            msdp_prof,
            json.dumps(
                {
                    "process": "msdp",
                    "systemability": [
                        {
                            "name": 2902,
                            "libpath": "libdevicestatus_service.z.so",
                            "run-on-create": True,
                            "distributed": False,
                            "dump_level": 1,
                            "min_hdi_proxy_version": [],
                        }
                    ],
                },
                indent=4,
            ) + "\n",
        )

    # 5a2. Disable Huawei Kirin-only NearLink (星闪) so nearlink_service stops crash-looping
    #      every 10s (which woke 9 system daemons and disrupted FcmSwitch/Bluetooth).
    patch_para_file(sys_dir / "etc/param/nearlink.para", {
        "persist.nearlink.switch_enable": "0",
    })
    patch_para_file(sys_dir / "etc/param/fusion_connectivity_ext.para", {
        "persist.fusionconnectivity.airplane_enable_nearlink": "0",
    })
    patch_para_file(sys_dir / "etc/param/syscap.para", {
        "const.SystemCapability.Communication.NearLink.Base": "false",
        "const.SystemCapability.Communication.NearLink.Core": "false",
    })

    # 5a3. Point tablet variant battery_config.json charger.type.path to pad3pro_chg_type's node
    #      instead of nonexistent Kirin /sys/class/hw_power/power_ui/icon_type.
    var_bat_cfg = sys_dir / "variant/tablet/base/etc/battery/battery_config.json"
    if var_bat_cfg.is_file():
        btxt = var_bat_cfg.read_text(encoding="utf-8")
        btxt = btxt.replace(
            "/sys/class/hw_power/power_ui/icon_type",
            "/data/service/el0/battery/charger_type",
        )
        unlink_and_write(var_bat_cfg, btxt)

    # 5b. Resolve QXS-W20/all/cn directly in baselayer.cfg because libhmos_cust_init.z.so
    #     evaluates it before ohos.para is loaded (activates /system/variant/tablet/{base,china},
    #     /sys_prod/variant/hw_oem/QXS-W20 -> /sys_prod/variant/region_comm/china 6x10 tablet grid).
    baselayer_p = sys_dir / "etc/cust/baselayer.cfg"
    if baselayer_p.is_file():
        btxt = baselayer_p.read_text(encoding="utf-8")
        btxt = btxt.replace("${const.cust.devmodel:-factory}", "QXS-W20")
        btxt = btxt.replace("${const.cust.devmodel}", "QXS-W20")
        btxt = btxt.replace("${const.cust.vendor}", "all")
        btxt = btxt.replace("${const.cust.region}", "cn")
        unlink_and_write(baselayer_p, btxt)

    # 5c. Keep USB HDC enabled across tablet variant hw_defaults.para layers
    for vpara in (
        "variant/tablet/base/etc/param/hw_defaults.para",
        "variant/tablet/china/etc/param/hw_defaults.para",
    ):
        patch_para_file(sys_dir / vpara, {
            "const.usb.port.user_hdc.disable": "false",
        })

    # 5d. Enable Turnip Vulkan backend for ArkWeb/Browser (default GLES/EGL renders white page)
    patch_para_file(sys_dir / "etc/param/web.para", {
        "web.ohos.vulkan": "true",
    })

    # 6. Clean up huks_service.cfg (remove missing hks_compatibility_bin exec)
    huks_cfg_p = sys_dir / "etc/init/huks_service.cfg"
    if huks_cfg_p.is_file():
        txt = huks_cfg_p.read_text(encoding="utf-8")
        txt = txt.replace("\"exec /system/bin/hks_compatibility_bin\",\r\n", "")
        txt = txt.replace("\"exec /system/bin/hks_compatibility_bin\",\n", "")
        unlink_and_write(huks_cfg_p, txt)

    # 7. Graphics: disable DDGR, force Skia Vulkan (Turnip) & disable Kirin iGraphics implicit Vulkan layer
    patch_para_file(sys_dir / "etc/param/graphic.para", {
        "persist.rosen.disableddgr.enabled": "1",
        "persist.sys.graphic.GpuApitype": "1",
        "const.graphic.gl_to_vk_support": "true",
    })
    igraphics_layer = sys_dir / "etc/vulkan/igraphics/vulkan/implicit_layer.d/VkLayer_iGraphics.json"
    if igraphics_layer.is_file():
        igraphics_layer.unlink()

    # 8. Inject baseline pure-SW RKC HUKS engine into chipset-sdk-sp + /system/lib64 symlink
    huks_src = root / "work" / work_subdir / "libhuks_engine_core_standard.z.so"
    huks_dst = sys_dir / "lib64/chipset-sdk-sp/libhuks_engine_core_standard.z.so"
    unlink_and_copy(huks_src, huks_dst, mode=0o644)
    huks_link = sys_dir / "lib64/libhuks_engine_core_standard.z.so"
    if huks_link.exists() or huks_link.is_symlink():
        huks_link.unlink()
    os.symlink("chipset-sdk-sp/libhuks_engine_core_standard.z.so", huks_link)

    # Update fs_config & file_contexts for newly added HUKS engine library
    fs_cfg = dst_ws / "config/system_fs_config"
    fc_cfg = dst_ws / "config/system_file_contexts"
    fs_txt = fs_cfg.read_text(encoding="utf-8")
    if "/system/lib64/chipset-sdk-sp/libhuks_engine_core_standard.z.so" not in fs_txt:
        fs_txt += (
            "/system/lib64/chipset-sdk-sp/libhuks_engine_core_standard.z.so 0 0 0644\n"
            "/system/lib64/libhuks_engine_core_standard.z.so 0 0 0644\n"
        )
        unlink_and_write(fs_cfg, fs_txt)
    fc_txt = fc_cfg.read_text(encoding="utf-8")
    if "libhuks_engine_core_standard" not in fc_txt:
        fc_txt += (
            "/system/lib64/chipset-sdk-sp/libhuks_engine_core_standard\\.z\\.so u:object_r:system_lib_file:s0\n"
            "/system/lib64/libhuks_engine_core_standard\\.z\\.so u:object_r:system_lib_file:s0\n"
        )
        unlink_and_write(fc_cfg, fc_txt)

    # 9. Patch musl linker namespaces so passthrough/vendor can load Mesa Zink & HUKS engine
    extra_ns_libs = [
        "libgallium-25.0.1.so",
        "libEGL_mesa.so",
        "libhuks_engine_core_standard.z.so",
    ]
    for ini in (sys_dir / "etc").glob("ld-musl-namespace-aarch64*.ini"):
        patch_musl_namespace(ini, extra_ns_libs)

    # 10. Reachable DNS & Mesa drirc (device/feature-gated options)
    unlink_and_write(
        sys_dir / "etc/resolv.conf",
        "nameserver 223.5.5.5\nnameserver 223.6.6.6\nnameserver 119.29.29.29\n",
    )
    drirc_options = []
    if features.get("drirc_disable_blend_func_extended", True):
        drirc_options.append('            <option name="disable_blend_func_extended" value="true" />')
    # Explicitly emit allow_rgb10_configs because Mesa Gallium defaults it to true;
    # source-built libEGL_mesa.so includes PIXEL_FMT_RGBA_1010102 in its visual table.
    rgb10_val = "true" if features.get("mesa_rgb10", False) else "false"
    drirc_options.append(f'            <option name="allow_rgb10_configs" value="{rgb10_val}" />')
    drirc_body = "\n".join(drirc_options) + ("\n" if drirc_options else "")
    unlink_and_write(
        sys_dir / "etc/drirc",
        '<?xml version="1.0"?>\n'
        "<driconf>\n"
        "    <device>\n"
        '        <application name="Default">\n'
        f"{drirc_body}"
        "        </application>\n"
        "    </device>\n"
        "</driconf>\n",
        mode=0o644,
    )
    fs_txt = fs_cfg.read_text(encoding="utf-8")
    if "/system/etc/drirc" not in fs_txt:
        fs_txt += "/system/etc/drirc 0 0 0644\n"
        unlink_and_write(fs_cfg, fs_txt)
    fc_txt = fc_cfg.read_text(encoding="utf-8")
    if "/system/etc/drirc" not in fc_txt:
        fc_txt += "/system/etc/drirc u:object_r:system_etc_file:s0\n"
        unlink_and_write(fc_cfg, fc_txt)

    # 10a. Install gravity-driven rotation agent (libopd_rot_ag.z.so) when enabled
    if features.get("gravity_rotation_agent", False):
        rot_src = resolve_overlay(root, profile, "system/lib64/platformsdk/libopd_rot_ag.z.so")
        if rot_src is None:
            raise FileNotFoundError("Missing overlays/system/lib64/platformsdk/libopd_rot_ag.z.so")
        unlink_and_copy(rot_src, sys_dir / "lib64/platformsdk/libopd_rot_ag.z.so", mode=0o644)
        fs_txt = fs_cfg.read_text(encoding="utf-8")
        if "/system/lib64/platformsdk/libopd_rot_ag.z.so" not in fs_txt:
            fs_txt += "/system/lib64/platformsdk/libopd_rot_ag.z.so 0 0 0644\n"
            unlink_and_write(fs_cfg, fs_txt)
        fc_txt = fc_cfg.read_text(encoding="utf-8")
        if "libopd_rot_ag" not in fc_txt:
            fc_txt += "/system/lib64/platformsdk/libopd_rot_ag\\.z\\.so u:object_r:system_lib_file:s0\n"
            unlink_and_write(fc_cfg, fc_txt)

    # 10a2. Install source-built Mesa 25.0.1 system library overlays (EGL_NATIVE_BUFFER_OHOS 0x34E1
    #       dmabuf import, OHOS 0x0/resize swapchain fix, /system/etc/drirc, RGBA_1010102 visual).
    #       See patches/mesa3d_25.0.1_ohos_egl_native_buffer.patch.
    overlaid_system_libs: set[str] = set()
    for src_rel, dst_rel in (
        ("system/lib64/libEGL_mesa.so", "lib64/libEGL_mesa.so"),
        ("system/lib64/libgallium-25.0.1.so", "lib64/libgallium-25.0.1.so"),
    ):
        ovl_src = resolve_overlay(root, profile, src_rel)
        if ovl_src is not None:
            unlink_and_copy(ovl_src, sys_dir / dst_rel, mode=0o644)
            overlaid_system_libs.add(dst_rel)
            sha = hashlib.sha256(ovl_src.read_bytes()).hexdigest()[:12]
            print(f"  [system-overlay] /system/{dst_rel} ({ovl_src.stat().st_size} B, sha256={sha})")

    # 10b. Verified binary patches (common + device/feature-gated), grouped by rel_path so
    #      common and feature-gated patches targeting the same ELF compose cleanly.
    #      Any target replaced by a source-built overlay above is skipped.
    active_system_patches = list(COMMON_SYSTEM_BINARY_PATCHES)
    for feat_name, feat_patches in FEATURE_SYSTEM_BINARY_PATCHES.items():
        if features.get(feat_name, False):
            active_system_patches.extend(feat_patches)
            print(f"  [feature] Enabled system binary patch group: {feat_name}")
        else:
            print(f"  [feature] Skipped system binary patch group: {feat_name} (disabled for {profile['id']})")
    grouped_system_patches: dict[str, tuple[str, list[tuple[int, str, str]]]] = {}
    for rel_path, expected_sha, patches in active_system_patches:
        if rel_path in overlaid_system_libs:
            continue
        if rel_path in grouped_system_patches:
            prev_sha, prev_patches = grouped_system_patches[rel_path]
            if prev_sha != expected_sha:
                raise RuntimeError(
                    f"Conflicting expected SHA-256 for {rel_path}: {prev_sha} vs {expected_sha}"
                )
            prev_patches.extend(patches)
        else:
            grouped_system_patches[rel_path] = (expected_sha, list(patches))
    for rel_path, (expected_sha, patches) in grouped_system_patches.items():
        target = sys_dir / rel_path
        if not target.is_file():
            raise FileNotFoundError(f"Missing binary patch target: {target}")
        raw = bytearray(target.read_bytes())
        actual_sha = hashlib.sha256(raw).hexdigest()
        if actual_sha != expected_sha:
            raise RuntimeError(
                f"SHA-256 mismatch for {rel_path}: expected {expected_sha}, got {actual_sha}"
            )
        for off, old_hex, new_hex in patches:
            old_b = bytes.fromhex(old_hex)
            new_b = bytes.fromhex(new_hex)
            if bytes(raw[off:off + len(old_b)]) != old_b:
                raise RuntimeError(
                    f"Unexpected bytes in {rel_path} at {off:#x}: "
                    f"want {old_hex}, got {bytes(raw[off:off + len(old_b)]).hex()}"
                )
            raw[off:off + len(new_b)] = new_b
        # Break hardlink before writing patched ELF while preserving executable bits (e.g. bin/nwebspawn)
        orig_mode = target.lstat().st_mode & 0o777
        target.unlink()
        target.write_bytes(raw)
        os.chmod(target, orig_mode or 0o644)
        print(f"  [patch-elf] {rel_path} patched ({len(patches)} site(s), mode={oct(orig_mode)})")

    # 10c. Ensure execute-only files (e.g. /system/bin/vm_quit 0001) are readable for EROFS repacking
    # Break hardlinks before chmod so work/qxs_fs/ remains untouched; system_fs_config preserves real mode.
    for dirpath, _, filenames in os.walk(sys_root):
        for fn in filenames:
            p = Path(dirpath) / fn
            if p.is_symlink():
                continue
            st = p.lstat()
            if (st.st_mode & 0o400) == 0:
                # Copy via temp file after temporarily adding u+r, or read via python if owned by us
                os.chmod(p, st.st_mode | 0o400)
                data = p.read_bytes()
                os.chmod(p, st.st_mode)  # restore original hardlinked inode mode
                p.unlink()
                p.write_bytes(data)
                os.chmod(p, st.st_mode | 0o400)
                print(f"  [fix-mode] Made staged copy readable: {p.relative_to(sys_root)}")

    # 10d. Gunyah pVM virtualization stack (StratoVirt Gunyah + EDK2 Gunyah UEFI + OETool ISO symlink + vm_manager caps)
    if features.get("gunyah_vm", False):
        gunyah_overlays = (
            (
                "system/bin/virt_service/vm_engine/stratovirt/stratovirt",
                "bin/virt_service/vm_engine/stratovirt/stratovirt",
                0o755,
            ),
            (
                "system/opt/virt_service/virtualized_hwf/stratovirt-uefi",
                "opt/virt_service/virtualized_hwf/stratovirt-uefi",
                0o644,
            ),
        )
        for src_rel, dst_rel, mode in gunyah_overlays:
            src_p = resolve_overlay(root, profile, src_rel)
            if src_p is not None:
                dst_p = sys_dir / dst_rel
                unlink_and_copy(src_p, dst_p, mode=mode)
                print(f"  [gunyah] Installed /system/{dst_rel} ({src_p.stat().st_size} B)")

        # Symlink oetool_gunyah.iso -> /sys_prod/opt/virt_service/oetool_gunyah.iso so system.img
        # stays within its preserved HVB image length while stratovirt opens the canonical /system path.
        # (stratovirt-uefi MUST remain a real file in /system because vm_manager::CheckBiosFilePath()
        # validates realpath + hwf_service:hwf_service 0660.)
        oetool_src = resolve_overlay(root, profile, "system/opt/virt_service/virtualized_hwf/oetool_gunyah.iso")
        if oetool_src is not None:
            dst_link = sys_dir / "opt/virt_service/virtualized_hwf/oetool_gunyah.iso"
            if dst_link.exists() or dst_link.is_symlink():
                dst_link.unlink()
            os.symlink("/sys_prod/opt/virt_service/oetool_gunyah.iso", dst_link)
            print("  [gunyah] Symlinked /system/opt/virt_service/virtualized_hwf/oetool_gunyah.iso -> /sys_prod/opt/virt_service/oetool_gunyah.iso")
            fs_txt = fs_cfg.read_text(encoding="utf-8")
            fc_txt = fc_cfg.read_text(encoding="utf-8")
            if "/system/opt/virt_service/virtualized_hwf/oetool_gunyah.iso " not in fs_txt:
                fs_txt += "/system/opt/virt_service/virtualized_hwf/oetool_gunyah.iso 0 0 0777\n"
                unlink_and_write(fs_cfg, fs_txt)
            if "/system/opt/virt_service/virtualized_hwf/oetool_gunyah\\.iso" not in fc_txt:
                fc_txt += "/system/opt/virt_service/virtualized_hwf/oetool_gunyah\\.iso u:object_r:ohsw_opt_file:s0\n"
                unlink_and_write(fc_cfg, fc_txt)

        # Install AF_VSOCK 32 MiB buffer shim for linux_fusion_service (eliminates Linux 6.12 host
        # 256 KiB vs Linux 6.6 guest 32 MiB credit deadlock during 482 MB openEuler.img streaming).
        vsock_shim_src = resolve_overlay(root, profile, "system/lib64/libvsock_buf_compat.z.so")
        if vsock_shim_src is not None:
            unlink_and_copy(vsock_shim_src, sys_dir / "lib64/libvsock_buf_compat.z.so", mode=0o644)
            fs_txt = fs_cfg.read_text(encoding="utf-8")
            if "/system/lib64/libvsock_buf_compat.z.so " not in fs_txt:
                fs_txt += "/system/lib64/libvsock_buf_compat.z.so 0 0 0644\n"
                unlink_and_write(fs_cfg, fs_txt)
            fc_txt = fc_cfg.read_text(encoding="utf-8")
            if "libvsock_buf_compat" not in fc_txt:
                fc_txt += "/system/lib64/libvsock_buf_compat\\.z\\.so u:object_r:system_lib_file:s0\n"
                unlink_and_write(fc_cfg, fc_txt)
            print(f"  [gunyah] Installed /system/lib64/libvsock_buf_compat.z.so ({vsock_shim_src.stat().st_size} B)")

        lf_cfg = sys_dir / "etc/init/linux_fusion_service.cfg"
        if lf_cfg.is_file():
            lfdata = json.loads(lf_cfg.read_text(encoding="utf-8"))
            for job in lfdata.get("jobs", []):
                if job.get("name") == "post-rgm-fs-data":
                    cmds = list(job.get("cmds", []))
                    for cmd in ("chmod 0666 /dev/vhost-vsock", "chmod 0666 /dev/vsock"):
                        if cmd not in cmds:
                            cmds.insert(0, cmd)
                    job["cmds"] = cmds
            if vsock_shim_src is not None:
                for svc in lfdata.get("services", []):
                    if svc.get("name") == "linux_fusion_service":
                        envs = [e for e in svc.get("env", []) if e.get("name") != "LD_PRELOAD"]
                        envs.append({
                            "name": "LD_PRELOAD",
                            "value": "/system/lib64/libvsock_buf_compat.z.so",
                        })
                        svc["env"] = envs
            unlink_and_write(lf_cfg, json.dumps(lfdata, indent=4, ensure_ascii=False) + "\n")
            print("  [gunyah] Patched /system/etc/init/linux_fusion_service.cfg with vsock perms & LD_PRELOAD shim")

    # Offload 27 MiB Kirin NPU .om model to /sys_prod via symlink so system.img stays comfortably
    # within its preserved HVB image length even with real stratovirt-uefi + ELF patches.
    offload_rel = "etc/arengine/aimodel/BodyPoseEstimation2D.om"
    offload_p = sys_dir / offload_rel
    if offload_p.is_file() and not offload_p.is_symlink():
        offload_p.unlink()
        os.symlink("/sys_prod/opt/system_offload/BodyPoseEstimation2D.om", offload_p)
        fs_txt = fs_cfg.read_text(encoding="utf-8")
        fs_new = re.sub(
            r"^(/system/etc/arengine/aimodel/BodyPoseEstimation2D\.om\s+\d+\s+\d+\s+)\d+",
            r"\g<1>0777",
            fs_txt,
            flags=re.MULTILINE,
        )
        if fs_new != fs_txt:
            unlink_and_write(fs_cfg, fs_new)
        print("  [hvb-budget] Symlinked /system/etc/arengine/aimodel/BodyPoseEstimation2D.om -> /sys_prod/opt/system_offload/")

    vm_mgr_cfg = sys_dir / "etc/init/vm_manager.cfg"
    if vm_mgr_cfg.is_file():
        vdata = json.loads(vm_mgr_cfg.read_text(encoding="utf-8"))
        for svc in vdata.get("services", []):
            if svc.get("name") == "vm_manager":
                caps = list(svc.get("caps", []))
                for cap in ("CAP_NET_ADMIN", "CAP_SYS_RESOURCE", "CAP_IPC_LOCK"):
                    if cap not in caps:
                        caps.append(cap)
                svc["caps"] = caps
        unlink_and_write(vm_mgr_cfg, json.dumps(vdata, indent=4, ensure_ascii=False) + "\n")
        print("  [gunyah] Patched /system/etc/init/vm_manager.cfg with Gunyah/TAP caps")

    # 10e. AnCo (DroidTong) container: disable Kirin hardware keymaster forwarding & expose QTI GPU/DMA-BUF devices
    p2p_cfg = sys_dir / "etc/param/param_to_prop.cfg"
    if p2p_cfg.is_file():
        p2p_txt = p2p_cfg.read_text(encoding="utf-8", errors="replace")
        p2p_new = p2p_txt.replace(
            "const.tee.hwkeymaster.enable=ro.tee.anco.hwkeymaster.enbale",
            "# const.tee.hwkeymaster.enable=ro.tee.anco.hwkeymaster.enbale",
        )
        if p2p_new != p2p_txt:
            unlink_and_write(p2p_cfg, p2p_new)
            print("  [anco] Disabled hwkeymaster prop forwarding in /system/etc/param/param_to_prop.cfg")

    sc_cfg = sys_dir / "etc/virt_service/rgm_engine/isula/etc/default/isulad/systemcontainer_config.json"
    if sc_cfg.is_file():
        sc_data = json.loads(sc_cfg.read_text(encoding="utf-8"))
        mounts = sc_data.setdefault("mounts", [])
        existing_dests = {m.get("destination") for m in mounts}
        for dev_path in ("/dev/kgsl-3d0", "/dev/dri"):
            if dev_path not in existing_dests:
                mounts.append({
                    "destination": dev_path,
                    "type": "bind",
                    "source": dev_path,
                    "options": ["rbind", "rprivate"],
                })
        devices = sc_data.setdefault("linux", {}).setdefault("resources", {}).setdefault("devices", [])
        existing_majors = {(d.get("type"), d.get("major")) for d in devices}
        for maj in (477, 226, 249):  # kgsl-3d0, dri, dma_heap
            if ("c", maj) not in existing_majors:
                devices.append({
                    "allow": True,
                    "type": "c",
                    "major": maj,
                    "minor": -1,
                    "access": "rwm",
                })
        unlink_and_write(sc_cfg, json.dumps(sc_data, indent=4, ensure_ascii=False) + "\n")
        print("  [anco] Patched systemcontainer_config.json with /dev/kgsl-3d0, /dev/dri, and dma_heap cgroup access")

    # 10f. Keep updater_sa enabled on-demand for Plugin updates (HwFde_Image / Fusion Dev Engine)
    #      while QXS-W20 system firmware OTA is blocked in libdupdate_engine_service.z.so above.
    #      Preload libupdate_pki_compat.z.so so optional user-supplied PKI files in
    #      /data/service/el1/public/update/pki/ satisfy GetPluginInfo without Kirin factory HDI.
    pki_shim_src = resolve_overlay(root, profile, "system/lib64/libupdate_pki_compat.z.so")
    if pki_shim_src is not None:
        unlink_and_copy(pki_shim_src, sys_dir / "lib64/libupdate_pki_compat.z.so", mode=0o644)
        fs_txt = fs_cfg.read_text(encoding="utf-8")
        if "/system/lib64/libupdate_pki_compat.z.so " not in fs_txt:
            fs_txt += "/system/lib64/libupdate_pki_compat.z.so 0 0 0644\n"
            unlink_and_write(fs_cfg, fs_txt)
        fc_txt = fc_cfg.read_text(encoding="utf-8")
        if "libupdate_pki_compat" not in fc_txt:
            fc_txt += "/system/lib64/libupdate_pki_compat\\.z\\.so u:object_r:system_lib_file:s0\n"
            unlink_and_write(fc_cfg, fc_txt)
        print(f"  [ota] Installed /system/lib64/libupdate_pki_compat.z.so ({pki_shim_src.stat().st_size} B)")
    updater_cfg = sys_dir / "etc/init/updater_sa.cfg"
    if updater_cfg.is_file():
        udata = json.loads(updater_cfg.read_text(encoding="utf-8"))
        for job in udata.get("jobs", []):
            if job.get("name") == "boot":
                cmds = list(job.get("cmds", []))
                pki_mkdir = "mkdir /data/service/el1/public/update/pki 0750 update update"
                if pki_mkdir not in cmds:
                    cmds.append(pki_mkdir)
                job["cmds"] = cmds
        if pki_shim_src is not None:
            for svc in udata.get("services", []):
                if svc.get("name") == "updater_sa":
                    envs = [e for e in svc.get("env", []) if e.get("name") != "LD_PRELOAD"]
                    envs.append({
                        "name": "LD_PRELOAD",
                        "value": "/system/lib64/libupdate_pki_compat.z.so",
                    })
                    svc["env"] = envs
        unlink_and_write(updater_cfg, json.dumps(udata, indent=4, ensure_ascii=False) + "\n")
        print("  [ota] Configured updater_sa on-demand with PKI compat shim (firmware OTA blocked in ELF)")

    # 10g. Clear Kirin 1000ms KeyFrame drag-resize throttle list in overload_aware_plugin.json
    #      so desktop apps (AppGallery, Music, Books, WPS, Bilibili, etc.) reflow live like Settings.
    oa_cfg = sys_dir / "etc/overload_aware_plugin/overload_aware_plugin.json"
    if oa_cfg.is_file():
        oadata = json.loads(oa_cfg.read_text(encoding="utf-8"))
        if "overload_aware" in oadata and isinstance(oadata["overload_aware"], dict):
            oadata["overload_aware"]["keyframe_conf"] = []
            unlink_and_write(oa_cfg, json.dumps(oadata, indent=2, ensure_ascii=False) + "\n")
            print("  [resize] Cleared keyframe_conf in /system/etc/overload_aware_plugin/overload_aware_plugin.json")

    # 10h. Optional private system overlays from Hm2Qcom_private_patches
    #      (e.g. /system/app/PaeoniaOSDeviceServices/PaeoniaOSDeviceServices.hap + BMS registration).
    if priv_overlay_root is not None:
        priv_sys_app = priv_overlay_root / "system/app"
        if priv_sys_app.is_dir():
            fs_txt = fs_cfg.read_text(encoding="utf-8")
            fc_txt = fc_cfg.read_text(encoding="utf-8")
            for bundle_dir in sorted(p for p in priv_sys_app.iterdir() if p.is_dir()):
                bname = bundle_dir.name
                dst_bdir = sys_dir / "app" / bname
                dst_bdir.mkdir(parents=True, exist_ok=True)
                bdir_rel = f"/system/app/{bname}"
                if f"{bdir_rel} " not in fs_txt:
                    fs_txt += f"{bdir_rel} 0 0 0755\n"
                if f"{bdir_rel} " not in fc_txt:
                    fc_txt += f"{re.escape(bdir_rel)} u:object_r:system_file:s0\n"
                for src_f in sorted(bundle_dir.iterdir()):
                    if not src_f.is_file():
                        continue
                    unlink_and_copy(src_f, dst_bdir / src_f.name, mode=0o644)
                    f_rel = f"{bdir_rel}/{src_f.name}"
                    if f"{f_rel} " not in fs_txt:
                        fs_txt += f"{f_rel} 0 0 0644\n"
                    if f"{re.escape(f_rel)} " not in fc_txt:
                        fc_txt += f"{re.escape(f_rel)} u:object_r:system_file:s0\n"
                    sha = hashlib.sha256(src_f.read_bytes()).hexdigest()[:12]
                    print(f"  [private-system] {f_rel} ({src_f.stat().st_size} B, sha256={sha})")
            unlink_and_write(fs_cfg, fs_txt)
            unlink_and_write(fc_cfg, fc_txt)

        priv_reg = priv_overlay_root / "system/etc/app/paeonia_device_services_registration.json"
        if priv_reg.is_file():
            reg = json.loads(priv_reg.read_text(encoding="utf-8"))
            sys_inst = sys_dir / "etc/app/install_list.json"
            if sys_inst.is_file() and reg.get("install_list_entries"):
                idata = json.loads(sys_inst.read_text(encoding="utf-8"))
                ilist = idata.setdefault("install_list", [])
                existing_dirs = {item.get("app_dir") for item in ilist if isinstance(item, dict)}
                added = 0
                for entry in reg["install_list_entries"]:
                    if entry.get("app_dir") not in existing_dirs:
                        ilist.append(entry)
                        existing_dirs.add(entry.get("app_dir"))
                        added += 1
                if added:
                    unlink_and_write(sys_inst, json.dumps(idata, indent=2, ensure_ascii=False) + "\n")
                    print(f"  [private-system] Registered {added} app(s) in /system/etc/app/install_list.json")

            cap_path = sys_dir / "variant/tablet/base/etc/app/install_list_capability.json"
            if cap_path.is_file() and reg.get("capability_entries"):
                cdata = json.loads(cap_path.read_text(encoding="utf-8"))
                clist = cdata.setdefault("install_list", [])
                existing_bundles = {item.get("bundleName") for item in clist if isinstance(item, dict)}
                added = 0
                for entry in reg["capability_entries"]:
                    if entry.get("bundleName") not in existing_bundles:
                        clist.append(entry)
                        existing_bundles.add(entry.get("bundleName"))
                        added += 1
                if added:
                    unlink_and_write(cap_path, json.dumps(cdata, indent=2, ensure_ascii=False) + "\n")
                    print(
                        f"  [private-system] Registered {added} capability entry(ies) in "
                        "/system/variant/tablet/base/etc/app/install_list_capability.json"
                    )

    # 11. Rewrite system_fs_options paths to absolute staging paths for haucet erofs repack
    opts_p = dst_ws / "config/system_fs_options"
    if opts_p.is_file():
        txt = opts_p.read_text(encoding="utf-8")
        txt = re.sub(r"(--fs-config-file=)\S+", rf"\g<1>{dst_ws / 'config/system_fs_config'}", txt)
        txt = re.sub(r"(--file-contexts=)\S+", rf"\g<1>{dst_ws / 'config/system_file_contexts'}", txt)
        txt = re.sub(r"(\S+_repack\.img\s+)\S+", rf"\g<1>{dst_ws / 'system'}", txt)
        unlink_and_write(opts_p, txt)

    print("  [OK] system staged & patched")


def stage_sys_prod(root: Path, cfg: dict, profile: dict, brand_mode: str, strip_ai_model: bool) -> None:
    print("=== [2/5] Staging & patching sys_prod (preserving all content by default) ===")
    features = profile.get("features", {})
    src_ws = root / "work/qxs_fs/sys_prod"
    dst_ws = root / "staging/sys_prod"
    hardlink_stage(src_ws, dst_ws)

    sp_dir = dst_ws / "sys_prod"
    lost = sp_dir / "lost+found"
    if lost.is_dir():
        shutil.rmtree(lost)

    if strip_ai_model:
        ai_dir = sp_dir / "variant/region_comm/china/ai_model"
        if ai_dir.is_dir():
            print("  [--strip-ai-model] Removing Kirin NPU ai_model (4.6 GiB)")
            shutil.rmtree(ai_dir)

    tgt = cfg["target"]
    base_updates = {
        "const.usb.port.user_hdc.disable": "false",
        "persist.sys.graphic.GpuApitype": "1",
        "const.graphic.gl_to_vk_support": "true",
        "persist.rosen.disableddgr.enabled": "1",
        "const.hiwrite.enable_stylus_settings": "false",
        "const.desktop.is_support_scale_with_dpi": "true",
        "const.product.devicetype": "tablet",
        "const.bms.supportAppTypes": "default,tablet,phone,2in1",
        # Disable Kirin-only NearLink & Huawei Wi-Fi vendor ioctls (prevents crash-loops & ENOTSUPP spam)
        "const.nearlink.enable": "false",
        "const.nearlink.support.exact_find": "false",
        "const.nearlink.support.full_scenario_range": "false",
        "const.wifi.hw_nearlink_tribandsupport": "false",
        "const.wifi.hw_multilink_enable": "false",
        "const.wifi.hw_fastsleeplevel": "0",
        "const.wifi.hw_mss_enable": "false",
        "const.wifi.hw_witas_enable": "0",
        # Qualcomm WLAN lacks Huawei CHBA (chba0); disable SoftBus HML so Wi-Fi Direct uses p2p0
        "persist.sys.softbus.connect.hml": "false",
        "persist.sys.softbus.connect.hml_two": "false",
        "const.settings.processor_info_display": tgt["processor"],
    }
    if brand_mode == "oneplus":
        base_updates.update({
            "const.product.brand": tgt["brand"],
            "const.product.manufacturer": tgt["manufacturer"],
            "const.product.name": tgt["name"],
            "const.product.model": tgt["model"],
            "const.software.model": tgt["model"],
            "const.build.product": tgt["hardware"],
            "const.product.hardwareversion": tgt["model"],
        })

    # Clone hw_oem/QXS-W20 -> hw_oem/<model> (e.g. OPD2513) so HarmonyOS cust layer
    # resolves /sys_prod/variant/hw_oem/OPD2513 -> /sys_prod/variant/region_comm/china
    # and /system/variant/tablet/{base,china} (6x10 tablet desktop grid & default workspace).
    oem_model = tgt["model"] if brand_mode == "oneplus" else "QXS-W20"
    if oem_model != "QXS-W20":
        for oem_base in ("variant/hw_oem", "anco_spec/hw_product/hw_oem"):
            src_oem = sp_dir / oem_base / "QXS-W20"
            dst_oem = sp_dir / oem_base / oem_model
            if src_oem.is_dir():
                hardlink_stage(src_oem, dst_oem)
                print(f"  [hw_oem] Cloned {oem_base}/QXS-W20 -> {oem_base}/{oem_model}")

    para_targets = [
        "etc/param/hw_defaults.para",
        "variant/hw_oem/factory/etc/param/hw_defaults.para",
        "variant/hw_oem/QXS-W20/etc/param/hw_defaults.para",
        "variant/region_comm/china/etc/param/hw_defaults.para",
    ]
    if oem_model != "QXS-W20":
        para_targets.append(f"variant/hw_oem/{oem_model}/etc/param/hw_defaults.para")
    for para_rel in para_targets:
        patch_para_file(sp_dir / para_rel, base_updates)

    # Point sys_prod battery_config.json charger.type.path to pad3pro_chg_type's node
    # so BatteryService reports ChargeType (WIRED_NORMAL/QUICK/SUPER_QUICK) and SceneBoard switches icons.
    sp_bat_cfg = sp_dir / "etc/battery/battery_config.json"
    if sp_bat_cfg.is_file():
        btxt = sp_bat_cfg.read_text(encoding="utf-8")
        btxt = btxt.replace(
            "/sys/class/hw_power/power_ui/icon_type",
            "/data/service/el0/battery/charger_type",
        )
        unlink_and_write(sp_bat_cfg, btxt)

    # Clear Kirin 1000ms KeyFrame drag-resize throttle list in sys_prod overload_aware_plugin.json too
    sp_oa_cfg = sp_dir / "etc/overload_aware_plugin/overload_aware_plugin.json"
    if sp_oa_cfg.is_file():
        oadata = json.loads(sp_oa_cfg.read_text(encoding="utf-8"))
        if "overload_aware" in oadata and isinstance(oadata["overload_aware"], dict):
            oadata["overload_aware"]["keyframe_conf"] = []
            unlink_and_write(sp_oa_cfg, json.dumps(oadata, indent=2, ensure_ascii=False) + "\n")
            print("  [resize] Cleared keyframe_conf in /sys_prod/etc/overload_aware_plugin/overload_aware_plugin.json")

    # Replace HGM & display_manager_config from device overlay (falling back to root overlay)
    hgm_src = resolve_overlay(root, profile, "sys_prod/hgm_policy_config.xml")
    if hgm_src is not None:
        unlink_and_copy(hgm_src, sp_dir / "etc/graphic/hgm_policy_config.xml", mode=0o644)
    dm_src = resolve_overlay(root, profile, "sys_prod/display_manager_config.xml")
    if dm_src is not None:
        unlink_and_copy(dm_src, sp_dir / "etc/window/resources/display_manager_config.xml", mode=0o644)

    # Install Gunyah clean-install OETool ISO into /sys_prod/opt/virt_service/oetool_gunyah.iso
    if features.get("gunyah_vm", False):
        oetool_src = resolve_overlay(root, profile, "system/opt/virt_service/virtualized_hwf/oetool_gunyah.iso")
        if oetool_src is not None:
            dst_iso = sp_dir / "opt/virt_service/oetool_gunyah.iso"
            unlink_and_copy(oetool_src, dst_iso, mode=0o644)
            print(f"  [gunyah] Installed /sys_prod/opt/virt_service/oetool_gunyah.iso ({oetool_src.stat().st_size} B)")

    # Mirror offloaded Kirin NPU .om model from system into /sys_prod/opt/system_offload/
    om_src = root / "work/qxs_fs/system/system/system/etc/arengine/aimodel/BodyPoseEstimation2D.om"
    if om_src.is_file():
        unlink_and_copy(om_src, sp_dir / "opt/system_offload/BodyPoseEstimation2D.om", mode=0o644)
        print(f"  [hvb-budget] Installed /sys_prod/opt/system_offload/BodyPoseEstimation2D.om ({om_src.stat().st_size} B)")

    # Prepare file_contexts with /sys_prod prefix for mkfs.erofs --mount-point=/sys_prod
    raw_fc = dst_ws / "config/sys_prod_file_contexts"
    prefixed_fc = dst_ws / "config/sys_prod_erofs_file_contexts"
    fc_lines = []
    oem_extra_fc = []
    for line in raw_fc.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            continue
        p, ctx = parts
        if p == "/":
            full_p = "/sys_prod"
        elif p.startswith("/"):
            full_p = f"/sys_prod{p}"
        else:
            full_p = f"/sys_prod/{p}"
        fc_lines.append(f"{full_p} {ctx}")
        if oem_model != "QXS-W20" and "/hw_oem/QXS-W20" in full_p:
            oem_extra_fc.append(f"{full_p.replace('/hw_oem/QXS-W20', f'/hw_oem/{re.escape(oem_model)}')} {ctx}")
    fc_lines.extend(oem_extra_fc)
    fc_lines.append("/sys_prod/opt/virt_service(/.*)? u:object_r:ohsw_opt_file:s0")
    fc_lines.append("/sys_prod/opt/system_offload(/.*)? u:object_r:system_etc_file:s0")
    unlink_and_write(prefixed_fc, "\n".join(fc_lines) + "\n")
    print("  [OK] sys_prod staged & patched")


def stage_preload(root: Path, keep_preload: bool) -> None:
    print("=== [3/5] Staging preload ===")
    src_ws = root / "work/qxs_preload/partitions/preload"
    dst_ws = root / "staging/preload"
    hardlink_stage(src_ws, dst_ws)

    if not keep_preload:
        app_dir = dst_ws / "preload/app"
        if app_dir.is_dir():
            for child in list(app_dir.iterdir()):
                if child.is_dir():
                    shutil.rmtree(child)
                else:
                    child.unlink()
        inst_list = dst_ws / "preload/QXS-W20/all/cn/etc/app/install_list.json"
        if inst_list.is_file():
            unlink_and_write(inst_list, "{\n  \"install_list\": []\n}\n")
        print("  [OK] preload trimmed to lightweight stub (bloatware APPs removed)")
    else:
        print("  [OK] preload kept intact (--keep-preload)")

    opts_p = dst_ws / "config/preload_fs_options"
    if opts_p.is_file():
        txt = opts_p.read_text(encoding="utf-8")
        txt = re.sub(r"(--fs-config-file=)\S+", rf"\g<1>{dst_ws / 'config/preload_fs_config'}", txt)
        txt = re.sub(r"(--file-contexts=)\S+", rf"\g<1>{dst_ws / 'config/preload_file_contexts'}", txt)
        txt = re.sub(r"(\S+_repack\.img\s+)\S+", rf"\g<1>{dst_ws / 'preload'}", txt)
        unlink_and_write(opts_p, txt)


def stage_vendor(
    root: Path,
    cfg: dict,
    profile: dict,
    brand_mode: str,
    priv_overlay_root: Path | None = None,
) -> None:
    device_id = profile["id"]
    features = profile.get("features", {})
    work_subdir = profile.get("work_subdir", "pad3pro_baseline")
    work_base = root / "work" / work_subdir
    print(f"=== [4/5] Staging & patching {device_id} OH baseline vendor.img ===")
    p3p_vendor = work_base / "vendor.img"
    qxs_selinux = root / "work/qxs_fs/vendor/vendor/etc/selinux"
    dst_dir = root / "staging/vendor"
    dst_dir.mkdir(parents=True, exist_ok=True)
    dst_img = dst_dir / "vendor_hm.img"
    shutil.copy2(p3p_vendor, dst_img)

    # Expand +32 MiB for QXS SELinux CIL policies + passthrough GPU copies, plus space for anco_spec/vendor if present
    anco_spec_dir = resolve_overlay_dir(root, profile, "vendor/anco_spec/vendor", fallback_root=(device_id == "opd2513"))
    anco_spec_bytes = 0
    if anco_spec_dir is not None and anco_spec_dir.is_dir():
        for dp, _, fns in os.walk(anco_spec_dir):
            for fn in fns:
                fp = Path(dp) / fn
                if not fp.is_symlink():
                    anco_spec_bytes += fp.stat().st_size
    extra_mib = 32 + ((anco_spec_bytes + 24 * 1024 * 1024) // (1024 * 1024) if anco_spec_bytes else 0)
    cur = dst_img.stat().st_size
    new_sz = ((cur + extra_mib * 1024 * 1024 + 4095) // 4096) * 4096
    os.truncate(dst_img, new_sz)
    subprocess.run(["e2fsck", "-fy", str(dst_img)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.check_call(["resize2fs", str(dst_img)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    # Extract Pad 3 Pro GPU binaries from vendor.img so we can also place them in /vendor/lib64/passthrough/
    tmp_gpu = dst_dir / "tmp_gpu"
    tmp_gpu.mkdir(exist_ok=True)
    for fn in ("libvulkan_freedreno.so", "libGLESv1_impl.so", "libGLESv2_impl.so"):
        subprocess.run(
            ["debugfs", "-R", f"dump lib64/{fn} {tmp_gpu / fn}", str(dst_img)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )

    # Prefer rebuilt NV12/YUV-capable Turnip ICD if present in work/<work_subdir>/
    custom_turnip = work_base / "libvulkan_freedreno.so"
    if custom_turnip.is_file():
        shutil.copy2(custom_turnip, tmp_gpu / "libvulkan_freedreno.so")
        t_sha = hashlib.sha256(custom_turnip.read_bytes()).hexdigest()[:12]
        print(f"  [turnip] Using custom libvulkan_freedreno.so ({custom_turnip.stat().st_size} B, sha256={t_sha})")

    # Generate product_<hw>.para
    tgt = cfg["target"]
    hw = tgt["hardware"]
    prod_para = dst_dir / f"product_{hw}.para"
    if brand_mode == "oneplus":
        para_txt = (
            f"const.product.brand={tgt['brand']}\n"
            f"const.product.manufacturer={tgt['manufacturer']}\n"
            f"const.product.name={tgt['name']}\n"
            f"const.build.product={tgt['hardware']}\n"
            f"const.product.model={tgt['model']}\n"
            f"const.software.model={tgt['model']}\n"
            f"const.settings.processor_info_display={tgt['processor']}\n"
        )
    else:
        para_txt = (
            "const.product.brand=HUAWEI\n"
            "const.product.manufacturer=HUAWEI\n"
            "const.product.name=HUAWEI MatePad Edge\n"
            "const.build.product=QXS\n"
            "const.product.model=QXS-W20\n"
            "const.software.model=QXS-W20\n"
            "const.product.hardwareversion=SP1QXSM\n"
            f"const.settings.processor_info_display={tgt['processor']}\n"
        )
    # Compile fast-negative TEE responder (tee_unavailable) & WoWLAN daemon (pad3pro_wowlan)
    zig = shutil.which("zig")
    musl_gcc = shutil.which("aarch64-linux-musl-gcc")

    def build_static_aarch64(src_path: Path, out_path: Path, werror: bool = True) -> None:
        flags = ["-Os", "-static", "-s", "-Wall", "-Wextra"]
        if werror:
            flags.append("-Werror")
        if zig:
            subprocess.check_call([zig, "cc", "-target", "aarch64-linux-musl", *flags, "-o", str(out_path), str(src_path)])
        elif musl_gcc:
            subprocess.check_call([musl_gcc, *flags, "-o", str(out_path), str(src_path)])
        else:
            raise RuntimeError(f"Need zig or aarch64-linux-musl-gcc to build {src_path.name}")
        print(f"  [build] {out_path.name} ({out_path.stat().st_size} B)")

    tee_bin = dst_dir / "tee_unavailable"
    tee_src = resolve_src(root, profile, "tee_unavailable.c")
    if tee_src is not None:
        build_static_aarch64(tee_src, tee_bin, werror=True)

    wowlan_bin = dst_dir / f"{hw}_wowlan"
    wowlan_src = resolve_src(root, profile, f"{hw}_wowlan.c", fallback_root=(hw == "pad3pro"))
    if wowlan_src is not None:
        build_static_aarch64(wowlan_src, wowlan_bin, werror=False)

    tablet_sw_bin = dst_dir / f"{hw}_tablet_sw"
    tablet_sw_src = (
        resolve_src(root, profile, f"{hw}_tablet_sw.c", fallback_root=(hw == "pad3pro"))
        if features.get("tablet_sw", False)
        else None
    )
    if tablet_sw_src is not None:
        build_static_aarch64(tablet_sw_src, tablet_sw_bin, werror=True)

    adsp_boot_bin = dst_dir / f"{hw}_adsp_boot"
    adsp_boot_src = resolve_src(root, profile, f"{hw}_adsp_boot.c", fallback_root=(hw == "pad3pro"))
    if adsp_boot_src is not None:
        build_static_aarch64(adsp_boot_src, adsp_boot_bin, werror=True)

    tp_bridge_bin = dst_dir / f"{hw}_tp_bridge"
    tp_bridge_src = resolve_src(root, profile, f"{hw}_tp_bridge.c", fallback_root=(hw == "pad3pro"))
    if tp_bridge_src is not None:
        build_static_aarch64(tp_bridge_src, tp_bridge_bin, werror=True)

    # Compile QTI SnapAlloc -> OHOS BufferHandle converter (libgralloc_priv.z.so) for AnCo SurfaceDelegator
    gralloc_priv_so = dst_dir / "libgralloc_priv.z.so"
    gralloc_priv_src = resolve_src(root, profile, "libgralloc_priv.c")
    if gralloc_priv_src is not None:
        so_flags = ["-shared", "-fPIC", "-Os", "-s", "-Wall", "-Wextra", "-Werror"]
        if musl_gcc:
            subprocess.check_call([musl_gcc, *so_flags, "-o", str(gralloc_priv_so), str(gralloc_priv_src)])
        elif zig:
            subprocess.check_call([zig, "cc", "-target", "aarch64-linux-musl", *so_flags, "-o", str(gralloc_priv_so), str(gralloc_priv_src)])
        else:
            raise RuntimeError("Need aarch64-linux-musl-gcc or zig to build libgralloc_priv.z.so")
        print(f"  [build] {gralloc_priv_so.name} ({gralloc_priv_so.stat().st_size} B)")

    # Deterministic 64-hex UDID derived from device serial
    udid = hashlib.sha256(f"{hw}:{tgt['serial']}".encode()).hexdigest().upper()
    para_txt += (
        f"const.product.udid={udid}\n"
        "const.cust.devmodel=QXS-W20\n"
        "const.cust.vendor=all\n"
        "const.cust.region=cn\n"
        "const.product.devicetype=tablet\n"
        "const.build.characteristics=tablet\n"
        "const.bms.supportAppTypes=default,tablet,phone,2in1\n"
        "const.distributed_file_property.enabled=false\n"
        "const.usb.port.user_hdc.disable=false\n"
        "const.hdc.secure=0\n"
        "persist.hdc.auth_bypass=1\n"
        "persist.sys.graphic.GpuApitype=1\n"
        "persist.rosen.disableddgr.enabled=1\n"
        "const.graphic.gl_to_vk_support=true\n"
    )
    unlink_and_write(prod_para, para_txt)

    huks_engine_src = work_base / "libhuks_engine_core_standard.z.so"
    cmds: list[str] = []

    def add_vendor_file(src_p: Path | None, dst_rel: str, mode: str = "0100644", gid: int | None = None) -> None:
        if src_p is None or not src_p.is_file():
            return
        cmds.extend([
            f"rm {dst_rel}",
            f"write {src_p} {dst_rel}",
            f"set_inode_field {dst_rel} mode {mode}",
        ])
        if gid is not None:
            cmds.extend([
                f"set_inode_field {dst_rel} uid 0",
                f"set_inode_field {dst_rel} gid {gid}",
            ])

    # Board configs (device overlay first; shared configs fall back to root overlays/)
    add_vendor_file(resolve_overlay(root, profile, f"vendor/fstab.{hw}", fallback_root=(hw == "pad3pro")), f"etc/fstab.{hw}")
    add_vendor_file(resolve_overlay(root, profile, f"vendor/init.{hw}.cfg", fallback_root=(hw == "pad3pro")), f"etc/init.{hw}.cfg")
    add_vendor_file(resolve_overlay(root, profile, f"vendor/init.{hw}.usb.cfg", fallback_root=(hw == "pad3pro")), f"etc/init.{hw}.usb.cfg")
    add_vendor_file(resolve_overlay(root, profile, "vendor/tee_unavailable.cfg"), "etc/init/tee_unavailable.cfg")
    add_vendor_file(tee_bin if tee_src else None, "bin/tee_unavailable", mode="0100755", gid=2000)
    add_vendor_file(wowlan_bin if wowlan_src else None, f"bin/{hw}_wowlan", mode="0100755", gid=2000)
    add_vendor_file(tablet_sw_bin if tablet_sw_src else None, f"bin/{hw}_tablet_sw", mode="0100755", gid=2000)
    add_vendor_file(adsp_boot_bin if adsp_boot_src else None, f"bin/{hw}_adsp_boot", mode="0100755", gid=2000)
    add_vendor_file(tp_bridge_bin if tp_bridge_src else None, f"bin/{hw}_tp_bridge", mode="0100755", gid=2000)
    add_vendor_file(resolve_overlay(root, profile, "vendor/bin/hm2qcom_boot_hw.sh"), "bin/hm2qcom_boot_hw.sh", mode="0100755", gid=2000)
    add_vendor_file(resolve_overlay(root, profile, "vendor/bin/hm2qcom_perf_tune.sh"), "bin/hm2qcom_perf_tune.sh", mode="0100755", gid=2000)
    add_vendor_file(prod_para, f"etc/param/product_{hw}.para")

    # Optional device-specific NT36536 low-latency FAE firmware (strictly gated by feature flag;
    # OPD2513 PID=0x5F9A only — never apply across different NT36536 PIDs!)
    if features.get("nt36536_tp_tuning", False):
        tp_fw_ovl = resolve_overlay(root, profile, "vendor/firmware/tp/25926/FW_NT36536_HUAXING_FAE.img")
        if tp_fw_ovl is not None:
            cmds.extend(["mkdir firmware/tp", "mkdir firmware/tp/25926"])
            add_vendor_file(tp_fw_ovl, "firmware/tp/25926/FW_NT36536_HUAXING_FAE.img")

    # Battery split config exposing charge_scene.charger_type -> /data/service/el0/battery/charger_type
    bat_cfg_ovl = resolve_overlay(root, profile, "vendor/battery_config.json")
    if bat_cfg_ovl is not None:
        cmds.append("mkdir etc/battery")
        add_vendor_file(bat_cfg_ovl, "etc/battery/battery_config.json")

    # Pure-SW HUKS core engine + QTI AnCo gralloc_priv converter + Vulkan ICD JSON + passthrough GPU drivers
    add_vendor_file(huks_engine_src, "lib64/passthrough/libhuks_engine_core_standard.z.so")
    if gralloc_priv_src is not None:
        add_vendor_file(gralloc_priv_so, "lib64/passthrough/libgralloc_priv.z.so")
    vk_icd_ovl = resolve_overlay(root, profile, "vendor/freedreno_icd.aarch64.json")
    if vk_icd_ovl is not None:
        cmds.extend(["mkdir etc/vulkan", "mkdir etc/vulkan/icd.d"])
        add_vendor_file(vk_icd_ovl, "etc/vulkan/icd.d/freedreno_icd.aarch64.json")

    cmds.extend([
        # Passthrough GPU drivers (matching QXS musl passthrough namespace)
        "rm lib64/libvulkan_freedreno.so",
        f"write {tmp_gpu / 'libvulkan_freedreno.so'} lib64/libvulkan_freedreno.so",
        "set_inode_field lib64/libvulkan_freedreno.so mode 0100644",
        "rm lib64/passthrough/libvulkan_freedreno.so",
        f"write {tmp_gpu / 'libvulkan_freedreno.so'} lib64/passthrough/libvulkan_freedreno.so",
        "set_inode_field lib64/passthrough/libvulkan_freedreno.so mode 0100644",
        "rm lib64/passthrough/libEGL_impl.so",
        "symlink lib64/passthrough/libEGL_impl.so /system/lib64/libEGL_mesa.so",
        "rm lib64/passthrough/libGLESv1_impl.so",
        f"write {tmp_gpu / 'libGLESv1_impl.so'} lib64/passthrough/libGLESv1_impl.so",
        "set_inode_field lib64/passthrough/libGLESv1_impl.so mode 0100644",
        "rm lib64/passthrough/libGLESv2_impl.so",
        f"write {tmp_gpu / 'libGLESv2_impl.so'} lib64/passthrough/libGLESv2_impl.so",
        "set_inode_field lib64/passthrough/libGLESv2_impl.so mode 0100644",
        "rm lib64/passthrough/libGLESv3_impl.so",
        "symlink lib64/passthrough/libGLESv3_impl.so libGLESv2_impl.so",
        # OMX symlink in /vendor/lib64/
        "rm lib64/libOMX_Core.z.so",
        "symlink lib64/libOMX_Core.z.so chipset-sdk/libOMX_Core.z.so",
    ])

    # Prefer rebuilt V4L2 OMX core if present in work/<work_subdir>/
    custom_omx = work_base / "libOMX_Core.z.so"
    if custom_omx.is_file():
        cmds.extend([
            "rm lib64/chipset-sdk/libOMX_Core.z.so",
            f"write {custom_omx} lib64/chipset-sdk/libOMX_Core.z.so",
            "set_inode_field lib64/chipset-sdk/libOMX_Core.z.so mode 0100644",
            "set_inode_field lib64/chipset-sdk/libOMX_Core.z.so uid 0",
            "set_inode_field lib64/chipset-sdk/libOMX_Core.z.so gid 0",
        ])
        o_sha = hashlib.sha256(custom_omx.read_bytes()).hexdigest()[:12]
        print(f"  [omx] Using custom libOMX_Core.z.so ({custom_omx.stat().st_size} B, sha256={o_sha})")

    # Device-scoped vendor HAL library overlays (never fall back to another device's vendor .so)
    overlaid_vendor_libs: set[str] = set()
    vendor_lib_overlays = (
        ("vendor/lib64/libdisplay_composer_vendor.z.so", "lib64/libdisplay_composer_vendor.z.so"),
        ("vendor/lib64/passthrough/libdisplay_buffer_vendor.z.so", "lib64/passthrough/libdisplay_buffer_vendor.z.so"),
        ("vendor/lib64/libsm8850_sensor_vdi_impl.z.so", "lib64/libhdi_sensor_impl.z.so"),
        ("vendor/lib64/libsm8850_sensor_vdi_impl.z.so", "lib64/libsm8850_sensor_vdi_impl.z.so"),
        ("vendor/lib64/libbt_vendor.z.so", "lib64/chipset-sdk/libbt_vendor.z.so"),
        ("vendor/lib64/libchip_controller_chip_interface_service_2.0.z.so", "lib64/libchip_controller_chip_interface_service_2.0.z.so"),
        ("vendor/lib64/libaudio_render_adapter.z.so", "lib64/libaudio_render_adapter.z.so"),
        ("vendor/lib64/libaudio_primary_impl_vendor.z.so", "lib64/libaudio_primary_impl_vendor.z.so"),
        ("vendor/etc/audio/audio_policy_config.xml", "etc/audio/audio_policy_config.xml"),
    )
    for src_rel, dst_rel in vendor_lib_overlays:
        src_p = resolve_overlay(root, profile, src_rel, fallback_root=False)
        if src_p is not None:
            cmds.extend([
                f"rm {dst_rel}",
                f"write {src_p} {dst_rel}",
                f"set_inode_field {dst_rel} mode 0100644",
                f"set_inode_field {dst_rel} uid 0",
                f"set_inode_field {dst_rel} gid 0",
            ])
            overlaid_vendor_libs.add(dst_rel)
            sha = hashlib.sha256(src_p.read_bytes()).hexdigest()[:12]
            print(f"  [vendor-overlay] {dst_rel} ({src_p.stat().st_size} B, sha256={sha})")

    # Replace OHOS7 A2DP audio HDI libraries with QXS-W20's pure-IPC versions so a2dp_host
    # matches QXS libbtframework.z.so Cross-DSO CFI hashes and exposes bluetooth_audio_session_service.
    qxs_v = root / "work/qxs_fs/vendor/vendor"
    qxs_vlib = qxs_v / "lib64"
    for a2dp_rel in (
        "lib64/libhdi_audio_bluetooth.z.so",
        "lib64/libaudio_bluetooth_hdi_adapter_server.z.so",
        "lib64/libhdi_audio_a2dp_server.z.so",
        "lib64/libbluetooth_a2dp_stub_2.0.z.so",
        "lib64/libbluetooth_audio_session.z.so",
        "lib64/libbluetooth_audio_session_service_2.0.z.so",
        "lib64/libbluetooth_a2dp_hdi_driver.z.so",
        "lib64/passthrough/libaudio_bluetooth_hdi_proxy_server.z.so",
    ):
        src_a2dp = qxs_v / a2dp_rel
        if src_a2dp.is_file():
            cmds.extend([
                f"rm {a2dp_rel}",
                f"write {src_a2dp} {a2dp_rel}",
                f"set_inode_field {a2dp_rel} mode 0100644",
                f"set_inode_field {a2dp_rel} uid 0",
                f"set_inode_field {a2dp_rel} gid 0",
            ])
            print(f"  [qxs-a2dp] Installed {a2dp_rel} ({src_a2dp.stat().st_size} B)")

    a2dp_cfg_src = qxs_v / "etc/hdfconfig/a2dp_adapter_config.json"
    if a2dp_cfg_src.is_file():
        cmds.extend([
            "rm etc/hdfconfig/a2dp_adapter_config.json",
            f"write {a2dp_cfg_src} etc/hdfconfig/a2dp_adapter_config.json",
            "set_inode_field etc/hdfconfig/a2dp_adapter_config.json mode 0100644",
            "set_inode_field etc/hdfconfig/a2dp_adapter_config.json uid 0",
            "set_inode_field etc/hdfconfig/a2dp_adapter_config.json gid 0",
        ])
        print(f"  [qxs-a2dp] Installed etc/hdfconfig/a2dp_adapter_config.json ({a2dp_cfg_src.stat().st_size} B)")

    # Splice QXS bluetooth_audio_session_service into vendor/etc/hdfconfig/hdf_default.hcb
    # (and chip_prod/etc/hdfconfig/hdf_default.hcb below) so a2dp_host launches both services.
    qxs_hcb_p = root / "work/qxs_fs/chip_prod/chip_prod/etc/hdfconfig/hdf_default.hcb"
    hcb_tmp = dst_dir / "hdf_default.hcb"
    subprocess.run(
        ["debugfs", "-R", f"dump etc/hdfconfig/hdf_default.hcb {hcb_tmp}", str(dst_img)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    if hcb_tmp.is_file() and qxs_hcb_p.is_file():
        patched_hcb = patch_hdf_hcb_add_a2dp_session(hcb_tmp.read_bytes(), qxs_hcb_p.read_bytes())
        hcb_tmp.write_bytes(patched_hcb)
        cmds.extend([
            "rm etc/hdfconfig/hdf_default.hcb",
            f"write {hcb_tmp} etc/hdfconfig/hdf_default.hcb",
            "set_inode_field etc/hdfconfig/hdf_default.hcb mode 0100644",
            "set_inode_field etc/hdfconfig/hdf_default.hcb uid 0",
            "set_inode_field etc/hdfconfig/hdf_default.hcb gid 0",
        ])
        print(f"  [qxs-a2dp] Patched vendor etc/hdfconfig/hdf_default.hcb ({len(patched_hcb)} B)")

        # Also patch chip_prod.img's etc/hdfconfig/hdf_default.hcb into staging/chip_prod/chip_prod_hm.img
        cp_src = work_base / "chip_prod.img"
        if cp_src.is_file():
            cp_dir = root / "staging/chip_prod"
            cp_dir.mkdir(parents=True, exist_ok=True)
            cp_dst = cp_dir / "chip_prod_hm.img"
            shutil.copy2(cp_src, cp_dst)
            cp_hcb_tmp = cp_dir / "hdf_default.hcb"
            subprocess.run(
                ["debugfs", "-R", f"dump etc/hdfconfig/hdf_default.hcb {cp_hcb_tmp}", str(cp_dst)],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            if cp_hcb_tmp.is_file():
                cp_patched = patch_hdf_hcb_add_a2dp_session(cp_hcb_tmp.read_bytes(), qxs_hcb_p.read_bytes())
                cp_hcb_tmp.write_bytes(cp_patched)
                cp_cmd_file = cp_dir / "debugfs.cmds"
                cp_cmd_file.write_text(
                    "rm etc/hdfconfig/hdf_default.hcb\n"
                    f"write {cp_hcb_tmp} etc/hdfconfig/hdf_default.hcb\n"
                    "set_inode_field etc/hdfconfig/hdf_default.hcb mode 0100644\n"
                    "set_inode_field etc/hdfconfig/hdf_default.hcb uid 0\n"
                    "set_inode_field etc/hdfconfig/hdf_default.hcb gid 0\n",
                    encoding="utf-8",
                )
                subprocess.check_call(
                    ["debugfs", "-w", "-f", str(cp_cmd_file), str(cp_dst)],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                )
                subprocess.run(["e2fsck", "-fy", str(cp_dst)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                print(f"  [qxs-a2dp] Patched chip_prod_hm.img etc/hdfconfig/hdf_default.hcb ({len(cp_patched)} B)")

    # Disable mount sandbox for blue_host in vendor/etc/init/hdf_devhost.cfg so libbt_vendor.z.so
    # can access /vendor/bt_firmware/image/ outside the chipset sandbox.
    hdf_cfg_tmp = dst_dir / "hdf_devhost.cfg"
    subprocess.run(
        ["debugfs", "-R", f"dump etc/init/hdf_devhost.cfg {hdf_cfg_tmp}", str(dst_img)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    if hdf_cfg_tmp.is_file():
        hdf_data = json.loads(hdf_cfg_tmp.read_text(encoding="utf-8"))
        changed_hdf = False
        for svc in hdf_data.get("services", []):
            if svc.get("name") == "blue_host" and svc.get("sandbox") != 0:
                svc["sandbox"] = 0
                changed_hdf = True
            elif svc.get("name") == "audio_host":
                caps = list(svc.get("caps", []))
                if "SYS_NICE" not in caps:
                    caps.append("SYS_NICE")
                    svc["caps"] = caps
                    changed_hdf = True
        if changed_hdf:
            unlink_and_write(hdf_cfg_tmp, json.dumps(hdf_data, indent=4) + "\n")
            cmds.extend([
                "rm etc/init/hdf_devhost.cfg",
                f"write {hdf_cfg_tmp} etc/init/hdf_devhost.cfg",
                "set_inode_field etc/init/hdf_devhost.cfg mode 0100644",
                "set_inode_field etc/init/hdf_devhost.cfg uid 0",
                "set_inode_field etc/init/hdf_devhost.cfg gid 0",
            ])
            print("  [hdf] Patched vendor/etc/init/hdf_devhost.cfg (blue_host sandbox=0, audio_host caps+=SYS_NICE)")

    # Overlay QXS-W20 split SELinux CIL policy + prebuild_sepolicy into vendor/etc/selinux
    # Also apply verified device-specific vendor ELF patches for any target not replaced by a rebuilt overlay.
    tmp_vpatch = dst_dir / "tmp_vpatch"
    tmp_vpatch.mkdir(exist_ok=True)
    for rel_path, expected_sha, patches in DEVICE_VENDOR_BINARY_PATCHES.get(device_id, ()):
        if rel_path in overlaid_vendor_libs:
            continue
        out_f = tmp_vpatch / Path(rel_path).name
        subprocess.run(
            ["debugfs", "-R", f"dump {rel_path} {out_f}", str(dst_img)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        if not out_f.is_file():
            raise FileNotFoundError(f"Missing vendor patch target: {rel_path}")
        raw = bytearray(out_f.read_bytes())
        actual_sha = hashlib.sha256(raw).hexdigest()
        if actual_sha != expected_sha:
            raise RuntimeError(
                f"SHA-256 mismatch for vendor {rel_path}: expected {expected_sha}, got {actual_sha}"
            )
        for off, old_hex, new_hex in patches:
            old_b = bytes.fromhex(old_hex)
            new_b = bytes.fromhex(new_hex)
            if bytes(raw[off:off + len(old_b)]) != old_b:
                raise RuntimeError(
                    f"Unexpected bytes in vendor {rel_path} at {off:#x}: "
                    f"want {old_hex}, got {bytes(raw[off:off + len(old_b)]).hex()}"
                )
            raw[off:off + len(new_b)] = new_b
        out_f.write_bytes(raw)
        cmds.extend([
            f"rm {rel_path}",
            f"write {out_f} {rel_path}",
            f"set_inode_field {rel_path} mode 0100644",
            f"set_inode_field {rel_path} uid 0",
            f"set_inode_field {rel_path} gid 0",
        ])
        print(f"  [patch-vendor-elf] {rel_path} patched ({len(patches)} site(s))")

    if qxs_selinux.is_dir():
        cmds.append("mkdir etc/selinux")
        for dirpath, dirnames, filenames in os.walk(qxs_selinux):
            dirnames.sort()
            filenames.sort()
            rel_d = Path(dirpath).relative_to(qxs_selinux)
            if str(rel_d) != ".":
                cmds.append(f"mkdir etc/selinux/{rel_d.as_posix()}")
            for fn in filenames:
                src_f = Path(dirpath) / fn
                rel_f = (rel_d / fn).as_posix() if str(rel_d) != "." else fn
                cmds.append(f"rm etc/selinux/{rel_f}")
                cmds.append(f"write {src_f} etc/selinux/{rel_f}")
                cmds.append(f"set_inode_field etc/selinux/{rel_f} mode 0100644")
                cmds.append(f"set_inode_field etc/selinux/{rel_f} uid 0")
                cmds.append(f"set_inode_field etc/selinux/{rel_f} gid 0")

    # Optional private vendor overlays from Hm2Qcom_private_patches
    # (generic recursive copy preserving hidden root-only libexec permissions).
    if priv_overlay_root is not None:
        priv_vnd = priv_overlay_root / "vendor"
        if priv_vnd.is_dir():
            for dirpath, dirnames, filenames in os.walk(priv_vnd):
                dirnames.sort()
                filenames.sort()
                rel_d = Path(dirpath).relative_to(priv_vnd)
                rel_d_str = rel_d.as_posix()
                if rel_d_str != ".":
                    cmds.append(f"mkdir {rel_d_str}")
                    # Lock nested libexec/<subdir> directories to 0700 root:root.
                    if rel_d_str.startswith("libexec/"):
                        cmds.extend([
                            f"set_inode_field {rel_d_str} mode 040700",
                            f"set_inode_field {rel_d_str} uid 0",
                            f"set_inode_field {rel_d_str} gid 0",
                        ])
                    else:
                        cmds.extend([
                            f"set_inode_field {rel_d_str} mode 040755",
                            f"set_inode_field {rel_d_str} uid 0",
                            f"set_inode_field {rel_d_str} gid 0",
                        ])
                for fn in filenames:
                    src_f = Path(dirpath) / fn
                    rel_f = (rel_d / fn).as_posix() if rel_d_str != "." else fn
                    if rel_f.startswith("libexec/"):
                        f_mode, f_gid = "0100700", 0
                    elif rel_f.startswith("bin/"):
                        f_mode, f_gid = "0100755", 2000
                    else:
                        f_mode, f_gid = "0100644", 0
                    add_vendor_file(src_f, rel_f, mode=f_mode, gid=f_gid)
                    sha = hashlib.sha256(src_f.read_bytes()).hexdigest()[:12]
                    print(f"  [private-vendor] /vendor/{rel_f} ({src_f.stat().st_size} B, sha256={sha})")

    # Install AnCo (DroidTong) /vendor/anco_spec/vendor overlay (Adreno 840 EGL/GLES/Vulkan + QTI SnapAlloc)
    if anco_spec_dir is not None and anco_spec_dir.is_dir():
        cmds.extend(["mkdir anco_spec", "mkdir anco_spec/vendor"])
        anco_file_count = 0
        for dirpath, dirnames, filenames in os.walk(anco_spec_dir):
            dirnames.sort()
            filenames.sort()
            rel_d = Path(dirpath).relative_to(anco_spec_dir)
            if str(rel_d) != ".":
                cmds.append(f"mkdir anco_spec/vendor/{rel_d.as_posix()}")
            for fn in filenames:
                src_f = Path(dirpath) / fn
                rel_f = (rel_d / fn).as_posix() if str(rel_d) != "." else fn
                dst_rel = f"anco_spec/vendor/{rel_f}"
                cmds.append(f"rm {dst_rel}")
                if src_f.is_symlink():
                    cmds.append(f"symlink {dst_rel} {os.readlink(src_f)}")
                else:
                    is_bin = rel_f.startswith("bin/")
                    mode = "0100755" if is_bin else "0100644"
                    gid = 2000 if is_bin else 0
                    cmds.append(f"write {src_f} {dst_rel}")
                    cmds.append(f"set_inode_field {dst_rel} mode {mode}")
                    cmds.append(f"set_inode_field {dst_rel} uid 0")
                    cmds.append(f"set_inode_field {dst_rel} gid {gid}")
                anco_file_count += 1
        print(f"  [anco] Queued {anco_file_count} files into /vendor/anco_spec/vendor/ ({anco_spec_bytes / (1024*1024):.1f} MiB)")

    cmd_file = dst_dir / "vendor_debugfs.cmd"
    unlink_and_write(cmd_file, "\n".join(cmds) + "\n")
    subprocess.run(["debugfs", "-w", "-f", str(cmd_file), str(dst_img)],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["e2fsck", "-fy", str(dst_img)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    shutil.rmtree(tmp_gpu, ignore_errors=True)
    shutil.rmtree(tmp_vpatch, ignore_errors=True)
    print(f"  [OK] vendor_hm.img staged ({dst_img.stat().st_size / (1024*1024):.1f} MiB)")


def patch_hdf_hcb_add_a2dp_session(orig: bytes, qxs_hcb: bytes) -> bytes:
    """Splice QXS-W20's a2dp_interface_device (bluetooth_audio_session_service) node
    into audio_bluetooth (a2dp_host) of an HCB binary if not already present."""
    if b"bluetooth_audio_session_service\x00" in orig:
        return orig
    import struct
    pos_aid = qxs_hcb.index(b"a2dp_interface_device\x00")
    assert qxs_hcb[pos_aid - 1] == 0x01
    aid_sz = struct.unpack_from("<I", qxs_hcb, pos_aid + len(b"a2dp_interface_device\x00"))[0]
    aid_chunk = qxs_hcb[pos_aid - 1 : pos_aid + len(b"a2dp_interface_device\x00") + 4 + aid_sz]

    def skip_val(buf: bytes, p: int) -> int:
        vt = buf[p]
        if vt == 0x10:
            return p + 2
        if vt == 0x11:
            return p + 3
        if vt == 0x12:
            return p + 5
        if vt == 0x13:
            return p + 9
        if vt == 0x14:
            return buf.index(0, p + 1) + 1
        if vt in (0x15, 0x03):
            return p + 5
        if vt == 0x04:
            cnt = struct.unpack_from("<H", buf, p + 1)[0]
            q = p + 3
            for _ in range(cnt):
                q = skip_val(buf, q)
            return q
        raise ValueError(f"Unexpected HCB value type {vt:#x} at {p:#x}")

    def find_ancestors(buf: bytes, off: int, end: int, path: list):
        while off < end:
            op = buf[off]
            if op == 0x01:
                nul = buf.index(0, off + 1)
                name = buf[off + 1 : nul].decode("utf-8", "replace")
                sz_off = nul + 1
                sz = struct.unpack_from("<I", buf, sz_off)[0]
                body_start = sz_off + 4
                body_end = body_start + sz
                new_path = path + [(name, sz_off, body_end)]
                if name == "audio_bluetooth":
                    return new_path
                res = find_ancestors(buf, body_start, body_end, new_path)
                if res:
                    return res
                off = body_end
            elif op == 0x02:
                nul = buf.index(0, off + 1)
                off = skip_val(buf, nul + 1)
            else:
                raise ValueError(f"Unexpected HCB opcode {op:#x} at {off:#x}")
        return None

    total_sz = struct.unpack_from("<I", orig, 0x10)[0]
    assert total_sz == len(orig) - 0x14
    anc = find_ancestors(orig, 0x14, len(orig), [])
    if not anc:
        return orig
    out = bytearray(orig)
    insert_at = anc[-1][2]
    delta = len(aid_chunk)
    struct.pack_into("<I", out, 0x10, total_sz + delta)
    for _, sz_off, _ in anc:
        old_sz = struct.unpack_from("<I", out, sz_off)[0]
        struct.pack_into("<I", out, sz_off, old_sz + delta)
    out[insert_at:insert_at] = aid_chunk
    return bytes(out)


def stage_ramdisk(root: Path, profile: dict) -> None:
    work_subdir = profile.get("work_subdir", "pad3pro_baseline")
    print(f"=== [5/5] Staging {profile['id']} ramdisk (hm2qcom_early_init + HMOS mountpoints) ===")
    rd_lz4 = root / "work" / work_subdir / "ramdisk.lz4"
    rd_dir = root / "staging/ramdisk_tree"
    if rd_dir.exists():
        shutil.rmtree(rd_dir)
    rd_dir.mkdir(parents=True)

    p1 = subprocess.Popen(["lz4", "-dc", str(rd_lz4)], stdout=subprocess.PIPE)
    p2 = subprocess.Popen(["cpio", "-id", "--quiet"], cwd=str(rd_dir), stdin=p1.stdout)
    p1.stdout.close()
    rc2 = p2.wait()
    rc1 = p1.wait()
    if rc1 != 0 or rc2 != 0:
        raise RuntimeError(f"Failed unpacking {work_subdir}/ramdisk.lz4 (lz4={rc1}, cpio={rc2})")

    # Compile static aarch64 hm2qcom_early_init (native erofs + ext4 + Android LP super)
    early_src = resolve_src(root, profile, "hm2qcom_early_init.c")
    if early_src is None:
        raise FileNotFoundError("Missing hm2qcom_early_init.c in device or root src/")
    early_dst = rd_dir / "bin/init_early"
    zig = shutil.which("zig")
    musl_gcc = shutil.which("aarch64-linux-musl-gcc")
    if zig:
        subprocess.check_call([
            zig, "cc", "-target", "aarch64-linux-musl", "-Os", "-static", "-s",
            "-Wall", "-Wextra", "-o", str(early_dst), str(early_src),
        ])
    elif musl_gcc:
        subprocess.check_call([
            musl_gcc, "-Os", "-static", "-s", "-Wall", "-Wextra",
            "-o", str(early_dst), str(early_src),
        ])
    else:
        raise RuntimeError("Need zig or aarch64-linux-musl-gcc to build hm2qcom_early_init")
    os.chmod(early_dst, 0o755)
    print(f"  [build] hm2qcom_early_init -> bin/init_early ({early_dst.stat().st_size} B)")

    # Create all HMOS mountpoint directories
    for mp in (
        "vendor", "sys_prod", "chip_prod", "vendor_dlkm",
        "cust", "version", "preload", "patch_hw", "anco_hmos",
        "log", "metadata", "config", "data", "misc",
    ):
        (rd_dir / mp).mkdir(parents=True, exist_ok=True)

    # Install updated fstab.required (erofs + ext4)
    fstab_req = resolve_overlay(root, profile, "ramdisk/fstab.required")
    if fstab_req is not None:
        unlink_and_copy(fstab_req, rd_dir / "etc/fstab.required", mode=0o644)

    # Sync patched musl namespace configs from staged system
    for ini in (root / "staging/system/system/system/etc").glob("ld-musl-namespace-aarch64*.ini"):
        unlink_and_copy(ini, rd_dir / "etc" / ini.name, mode=0o644)

    print("  [OK] ramdisk_tree staged")


def main() -> int:
    ap = argparse.ArgumentParser(description="Stage & patch HMOS 7.0.0.130 for oh-driver target devices")
    ap.add_argument("--root", required=True)
    ap.add_argument("--config", help="Optional firmware config JSON override (defaults to device profile)")
    ap.add_argument("--device", default=DEFAULT_DEVICE_ID, help=f"Target device ID (default: {DEFAULT_DEVICE_ID})")
    ap.add_argument("--device-profile", help="Explicit path to device.json profile")
    ap.add_argument("--brand", choices=["oneplus", "huawei"], help="Device branding override")
    ap.add_argument("--enable-feature", action="append", default=[], help="Enable optional feature flag (repeatable)")
    ap.add_argument("--disable-feature", action="append", default=[], help="Disable optional feature flag (repeatable)")
    ap.add_argument("--strip-ai-model", action="store_true", help="Optionally remove 4.6 GiB Kirin ai_model")
    ap.add_argument("--keep-preload", action="store_true", help="Keep 2.84 GiB preload 3rd-party APPs")
    ap.add_argument("--private-patches-dir", help="Path to Hm2Qcom_private_patches repo (default: ../Hm2Qcom_private_patches)")
    ap.add_argument("--no-private-patches", action="store_true", help="Disable optional private overlays")
    args = ap.parse_args()

    root = Path(args.root).resolve()
    priv_dir: Path | None = None
    if not args.no_private_patches:
        raw_priv = args.private_patches_dir or os.environ.get("PRIVATE_PATCHES_DIR", "")
        if raw_priv:
            cand = Path(raw_priv).resolve()
            if not cand.is_dir():
                raise SystemExit(f"[ERROR] --private-patches-dir does not exist: {cand}")
            priv_dir = cand
        else:
            for cand in (root.parent / "Hm2Qcom_private_patches", root / "private_patches"):
                if cand.is_dir():
                    priv_dir = cand.resolve()
                    break
    profile = load_device_profile(
        root,
        device_id=args.device,
        profile_path=Path(args.device_profile) if args.device_profile else None,
        enable_features=args.enable_feature,
        disable_features=args.disable_feature,
    )
    if profile["port_mode"] != "oh-driver":
        raise SystemExit(
            f"[ERROR] Device '{profile['id']}' uses port_mode='{profile['port_mode']}'; "
            f"use scripts/hm2qcom.sh --device {profile['id']} (dispatches to {profile.get('builder_script')})."
        )
    cfg = load_merged_config(root, profile, Path(args.config) if args.config else None)
    brand_mode = args.brand or profile.get("default_brand", "huawei")
    priv_overlay_root = resolve_private_overlay_root(root, profile, priv_dir)
    feat_summary = ", ".join(f"{k}={'on' if v else 'off'}" for k, v in sorted(profile.get("features", {}).items()))
    print(f"=== Target device: {profile['id']} ({profile.get('name')}) | mode={profile['port_mode']} | brand={brand_mode} ===")
    print(f"=== Features: {feat_summary} ===")
    if priv_overlay_root is not None:
        print(f"=== Private overlays: {priv_overlay_root} ===")
    else:
        print("=== Private overlays: none (public-only build; clone Hm2Qcom_private_patches to enable code_decrypt) ===")

    stage_system(root, cfg, profile, brand_mode, priv_overlay_root)
    stage_sys_prod(root, cfg, profile, brand_mode, args.strip_ai_model)
    stage_preload(root, args.keep_preload)
    stage_vendor(root, cfg, profile, brand_mode, priv_overlay_root)
    stage_ramdisk(root, profile)
    print("=== All partitions staged & patched cleanly ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
