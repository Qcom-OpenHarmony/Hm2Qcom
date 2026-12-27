#!/usr/bin/env python3
"""Build patched Commercial HarmonyOS 7.0 (QXS-W20 207.0.0.130) EROFS partitions for OnePlus Pad Pro (OPD2404 / SM8650).

Builds one partition at a time (system, sys_prod, preload, vendor, chip_prod)
into --out-dir/<part>.img, verifies each image with fsck.erofs, and removes its
temporary staging tree immediately to keep build disk usage low.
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

DEVICE_DIR = Path(__file__).resolve().parent.parent
REPO_ROOT = DEVICE_DIR.parent.parent
ROOT = Path(os.environ.get("OPD2404_ASSETS_ROOT", str(REPO_ROOT)))
QXS = Path(os.environ.get("OPD2404_QXS_DIR", str(REPO_ROOT / "work/qxs")))
UTILS = Path(os.environ.get("OPD2404_UTILS_DIR", "/"))
WORK = Path(os.environ.get("OPD2404_WORK_DIR", str(REPO_ROOT / "work/opd2404-work")))
OUT = Path(os.environ.get("OPD2404_OUT_DIR", str(REPO_ROOT / "out/opd2404")))
DEVICE_SERIAL = os.environ.get("OPD2404_SERIAL", "OPD2404")

# All 10 verified QXS-W20 207.0.0.130(SP12) system binary patches:
# Includes librender_service.z.so PhysicalScreenInit() BUILT_IN_TYPE fix: QXS RS checks
# capability_.type == 10 at VA 0x63c3e8 BEFORE calling ScreenCapabilityInit() at VA 0x63c444,
# so screen[0] otherwise always falls into EXTERNAL_TYPE and blocks HGM 120/144Hz.
SYSTEM_BINARY_PATCHES = (
    (
        "lib64/librender_service.z.so",
        "3de4393920c28f72949f0501f4d869c86385142c853202ad42bf1418834ece7a",
        ((0x63B3EC, "21010054", "1f2003d5"),),
    ),
    (
        "lib64/libbms.z.so",
        "925176f764cf32ca09f67c6cca2cbde0006c5b5da225ca131eedec8bc700898c",
        ((0x4030B8, "60020036", "1f2003d5"),),
    ),
    (
        "lib64/libcode_sign_utils.z.so",
        "122de03cb505c81e225fe5b435b0f44d93a5f2c806c68a54bffcd50b4b2cfade",
        (
            (0x1BE94, "8f0000f0efad45f9", "00008052c0035fd6"),
            (0x1B408, "8f0000f0efad45f9", "00008052c0035fd6"),
            (0x1C6B0, "8f0000d0efad45f9", "00008052c0035fd6"),
            (0x1B264, "8f0000f0efad45f9", "00008052c0035fd6"),
            (0x1C338, "8f0000d0efad45f9", "00008052c0035fd6"),
            (0x1C468, "7f2303d5ff8300d1", "00008052c0035fd6"),
            (0x1C4F4, "7f2303d5ffc300d1", "00008052c0035fd6"),
            (0x1C584, "7f2303d5ffc300d1", "00008052c0035fd6"),
            (0x1C61C, "7f2303d5ffc300d1", "00008052c0035fd6"),
        ),
    ),
    (
        "lib64/librender_service_base.z.so",
        "993e96cb59ba717f44fcf02df801ef5ca63b7f0ea031d846abcf4357914e3408",
        ((0x44319C, "21008052", "01008052"),),
    ),
    (
        "lib64/libuserauthservice.z.so",
        "88b635d44ca3de2e02779c6c6e9b310616b001576d75be3c9a819a7ec57a437e",
        (
            (0x728B4, "6f0a00b0effd45f9", "00008052c0035fd6"),
            (0x74F08, "4f0a00f0effd45f9", "00008052c0035fd6"),
            (0x75B9C, "4f0a00d0effd45f9", "00008052c0035fd6"),
            (0x784A0, "2f0a00f0effd45f9", "40018052c0035fd6"),
            (0x97534, "f3060037", "1f2003d5"),
            (0x9760C, "73f90736", "cbffff17"),
        ),
    ),
    (
        "bin/nwebspawn",
        "6f9598d018f207c4db8f24b458904ae849e1f73a9cf7518a98edd76db690177f",
        ((0xCFBC, "1f2003d5", "42740212"),),
    ),
    (
        "lib64/libmemmgrservice.z.so",
        "95074fed8c9c0c16af0827b72673f7030eb59d7700e72b7a879ed0efc6939367",
        ((0x18E2E8, "00090036", "1f2003d5"),),
    ),
    (
        "lib64/liberms.z.so",
        "aba5cbae71013a04ceb8d61fd70239071156e026a5ffddb5d7746e7a3dce39f8",
        ((0x13F470, "e0010054", "1f2003d5"),),
    ),
    (
        "lib64/libactivation_lock_service.z.so",
        "f016050c7a4d4c5e32959a1596869d5f523aebfde2803a14ed079a994f671449",
        ((0x491C8, "2f0100f0efc141f9", "20008052c0035fd6"),),
    ),
    (
        "lib64/libgallium-25.0.1.so",
        "0a79b6d5e659b563a4f2af4778a4cd812c004653b5da74d6c2882c7ae812b6dc",
        (
            (
                0x977DC,
                "2f757372312f686d6f735f666f725f73797374656d2f7372632f696e6372656d656e742f736f75726365636f64652f6f75742f67656e657269635f67656e657269635f61726d5f36346f6e6c792f67656e6572616c5f616c6c5f7461626c65745f7374616e646172645f6879627269642f746869726470617274792f6d65736133642f6574632f6472697263",
                "2f73797374656d2f6574632f6472697263000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000",
            ),
        ),
    ),
    # Patch libEGL_mesa.so: (1) fix hardcoded /usr1/.../etc/drirc -> /system/etc/drirc;
    # (2) replace skipped BGRA_8888 visual entry[3] ({20, 54}) with RGBA_1010102 ({34, 112})
    # so 10-bit wide-gamut GLES apps (e.g. HiNote PenKit InfiniteEngine) succeed via Zink + Turnip.
    (
        "lib64/libEGL_mesa.so",
        "86246004af2a911150ab9a3a45486c56a03a287ce4d82aca3180187115ec8d85",
        (
            (0x144B0, "1400000036000000", "2200000070000000"),
            (
                0xEF76,
                "2f757372312f686d6f735f666f725f73797374656d2f7372632f696e6372656d656e742f736f75726365636f64652f6f75742f67656e657269635f67656e657269635f61726d5f36346f6e6c792f67656e6572616c5f616c6c5f7461626c65745f7374616e646172645f6879627269642f746869726470617274792f6d65736133642f6574632f6472697263",
                "2f73797374656d2f6574632f6472697263000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000",
            ),
        ),
    ),
    # Patch libscreen_session_manager.z.so: redirect dlopen of Kirin MSDP libmotion_agent.z.so ->
    # our SM8650 gravity-driven libopd_rot_ag.z.so (leaves original libmotion_agent.z.so untouched).
    (
        "lib64/platformsdk/libscreen_session_manager.z.so",
        "5043ff4ca89eb35c3b49de17a16e30c6b14c0e4a10c6d1d8b50082096acefc27",
        (
            (
                0x9CACF,
                "2f73797374656d2f6c696236342f706c6174666f726d73646b2f6c69626d6f74696f6e5f6167656e742e7a2e736f",
                "2f73797374656d2f6c696236342f706c6174666f726d73646b2f6c69626f70645f726f745f61672e7a2e736f0000",
            ),
        ),
    ),
)

KEEP_HDF_HOSTS = {
    "composer_host",
    "allocator_host",
    "power_host",
    "input_user_host",
    "wifi_host",
    "wpa_host",
    "hostapd_host",
    "blue_host",
    "a2dp_host",
    "audio_host",
    "codec_host",
    "usb_host",
    "sensor_host",
    "vibrator_host",
    "storage_host",
    "ethernet_host",
}


def erofs_env() -> dict[str, str]:
    e = dict(os.environ)
    lib_dir = UTILS / "usr/lib/aarch64-linux-gnu"
    if lib_dir.is_dir():
        e["LD_LIBRARY_PATH"] = str(lib_dir)
    return e


def erofs_tool(name: str) -> str:
    cand = UTILS / "usr/bin" / name
    if cand.is_file():
        return str(cand)
    found = shutil.which(name)
    if found:
        return found
    raise FileNotFoundError(f"Missing required erofs-utils binary: {name}")


def unlink_write(path: Path, text: str, mode: int = 0o644) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists() or path.is_symlink():
        path.unlink()
    path.write_text(text, encoding="utf-8")
    os.chmod(path, mode)


def unlink_copy(src: Path, dst: Path, mode: int | None = None) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    shutil.copy2(src, dst)
    if mode is not None:
        os.chmod(dst, mode)


def unlink_symlink(target: str, link: Path) -> None:
    link.parent.mkdir(parents=True, exist_ok=True)
    if link.exists() or link.is_symlink():
        link.unlink()
    os.symlink(target, link)


def patch_para(path: Path, updates: dict[str, str]) -> None:
    if not path.is_file():
        return
    seen = set()
    out = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        s = line.strip()
        if not s or s.startswith("#") or "=" not in s:
            out.append(line)
            continue
        k = s.split("=", 1)[0].strip()
        if k in updates:
            out.append(f"{k}={updates[k]}")
            seen.add(k)
        else:
            out.append(line)
    for k, v in updates.items():
        if k not in seen:
            out.append(f"{k}={v}")
    unlink_write(path, "\n".join(out) + "\n")


def patch_musl_ns(path: Path, extra_libs: list[str]) -> None:
    if not path.is_file():
        return
    targets = (
        "namespace.passthrough.inherit.default.shared.libs",
        "namespace.vendor.inherit.default.shared.libs",
    )
    out = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        done = False
        for t in targets:
            if line.strip().startswith(t + " =") or line.strip().startswith(t + "="):
                prefix, val = line.split("=", 1)
                libs = [x.strip() for x in val.strip().split(":") if x.strip()]
                for lib in extra_libs:
                    if lib not in libs:
                        libs.append(lib)
                out.append(f"{prefix}= {':'.join(libs)}")
                done = True
                break
        if not done:
            out.append(line)
    unlink_write(path, "\n".join(out) + "\n")


def build_combined_file_contexts() -> Path:
    fc = WORK / "combined_file_contexts"
    parts = [
        (QXS / "system/system/etc/selinux/targeted/contexts/file_contexts").read_text(encoding="utf-8", errors="replace"),
        (QXS / "vendor/etc/selinux/targeted/contexts/file_contexts").read_text(encoding="utf-8", errors="replace"),
        "\n# OPD2404 additions\n"
        "/system/lib64/chipset-sdk-sp/libhuks_engine_core_standard\\.z\\.so u:object_r:system_lib_file:s0\n"
        "/system/lib64/libhuks_engine_core_standard\\.z\\.so u:object_r:system_lib_file:s0\n"
        "/system/lib64/platformsdk/libopd_rot_ag\\.z\\.so u:object_r:system_lib_file:s0\n"
        "/system/etc/drirc u:object_r:system_etc_file:s0\n"
        "/vendor/bin/opd2404_modload u:object_r:vendor_bin_file:s0\n"
        "/vendor/bin/opd2404_tp_bridge u:object_r:vendor_bin_file:s0\n"
        "/vendor/bin/opd_usb_watch\\.sh u:object_r:vendor_bin_file:s0\n"
        "/vendor/bin/opd2404_wowlan u:object_r:vendor_bin_file:s0\n"
        "/vendor/bin/tee_unavailable u:object_r:vendor_bin_file:s0\n"
        "/vendor/etc/init\\.opd2404\\.cfg u:object_r:vendor_etc_file:s0\n"
        "/vendor/etc/init\\.opd2404\\.usb\\.cfg u:object_r:vendor_etc_file:s0\n"
        "/vendor/etc/fstab\\.opd2404 u:object_r:vendor_etc_file:s0\n"
        "/vendor/etc/init/tee_unavailable\\.cfg u:object_r:vendor_etc_file:s0\n"
        "/vendor/etc/usecaseKvManager\\.xml u:object_r:vendor_etc_file:s0\n"
        "/vendor/etc/card-defs\\.xml u:object_r:vendor_etc_file:s0\n"
        "/vendor/etc/audio/sku_pineapple(/.*)? u:object_r:vendor_etc_file:s0\n"
        "/vendor/lib64/hw/audio\\.primary\\..*\\.so u:object_r:vendor_lib_file:s0\n"
        "/vendor/lib64/passthrough/libhuks_engine_core_standard\\.z\\.so u:object_r:vendor_lib_file:s0\n"
        "/vendor/lib64/passthrough/libvulkan_freedreno\\.so u:object_r:vendor_lib_file:s0\n"
        "/vendor/lib64/passthrough/indirect/libOMX_Core\\.z\\.so u:object_r:vendor_lib_file:s0\n"
        "/vendor/lib64/libOMX_Core\\.z\\.so u:object_r:vendor_lib_file:s0\n"
        "/vendor/lib64/libvulkan_freedreno\\.so u:object_r:vendor_lib_file:s0\n"
        "/vendor/bionic(/.*)? u:object_r:vendor_bin_file:s0\n"
        "/vendor/bionic/lib64(/.*)? u:object_r:vendor_lib_file:s0\n"
        "/vendor/odm(/.*)? u:object_r:vendor_etc_file:s0\n"
        "/vendor/etc/sensors(/.*)? u:object_r:vendor_etc_file:s0\n"
        "/vendor/firmware/aw882xx_acf\\.bin u:object_r:vendor_file:s0\n"
        "/vendor/firmware/vpu33_4v\\.mbn u:object_r:vendor_file:s0\n"
        "/odm(/.*)? u:object_r:vendor_file:s0\n"
        "/sys_prod/variant/hw_oem/OPD2404(/.*)? u:object_r:sys_prod_file:s0\n",
    ]
    fc.write_text("\n".join(parts) + "\n", encoding="utf-8")
    return fc


def pack_erofs(src_dir: Path, dst_img: Path, mount_point: str, fc: Path) -> None:
    if dst_img.exists():
        dst_img.unlink()
    cmd = ["sudo"]
    lib_dir = UTILS / "usr/lib/aarch64-linux-gnu"
    if lib_dir.is_dir():
        cmd.append(f"LD_LIBRARY_PATH={lib_dir}")
    cmd.extend([
        erofs_tool("mkfs.erofs"),
        "--quiet", "--all-root",
        f"--file-contexts={fc}",
        "-zlz4", "-b", "4096",
        "-T", "1717632000",
    ])
    if mount_point and mount_point != "/":
        cmd.append(f"--mount-point={mount_point}")
    cmd.extend([str(dst_img), str(src_dir)])
    subprocess.check_call(cmd)
    subprocess.check_call(["sudo", "chown", f"{os.getuid()}:{os.getgid()}", str(dst_img)])
    subprocess.check_call([erofs_tool("fsck.erofs"), str(dst_img)], env=erofs_env(), stdout=subprocess.DEVNULL)
    sz = dst_img.stat().st_size
    print(f"  [EROFS OK] {dst_img.name}: {sz / 1024 / 1024:.2f} MiB", flush=True)


def build_system(fc: Path) -> None:
    print("=== Building system.img (patched QXS-W20 HMOS 7.0) ===", flush=True)
    stg = WORK / "stg_system"
    if stg.exists():
        subprocess.check_call(["sudo", "rm", "-rf", str(stg)])
    subprocess.check_call(["sudo", "cp", "-al", str(QXS / "system"), str(stg)])
    subprocess.check_call(["sudo", "find", str(stg), "-type", "d", "-exec", "chmod", "u+rwx", "{}", "+"])
    sys_dir = stg / "system"

    # Ensure mountpoint directories exist in rootfs + /odm -> /vendor/odm for ADSP sensors & AudioReach
    for mp in ("vendor", "sys_prod", "chip_prod", "cust", "version", "preload",
               "patch_hw", "anco_hmos", "system_dlkm", "data", "log", "metadata",
               "config", "mnt", "storage", "misc", "tmp"):
        (stg / mp).mkdir(parents=True, exist_ok=True)
    odm_p = stg / "odm"
    if odm_p.is_dir() and not odm_p.is_symlink():
        shutil.rmtree(odm_p)
    unlink_symlink("/vendor/odm", odm_p)

    # 1. SELinux permissive
    sel = sys_dir / "etc/selinux/config"
    if sel.is_file():
        unlink_write(sel, re.sub(r"(?m)^SELINUX=.*$", "SELINUX=permissive", sel.read_text(encoding="utf-8")))

    # 2. Disable HMDFS -> LocalMount
    patch_para(sys_dir / "etc/param/distributed_file.para", {
        "const.distributed_file_property.enabled": "false",
    })

    # 3. ohos.para (tablet + debuggable + OPD2404 identity)
    patch_para(sys_dir / "etc/param/ohos.para", {
        "const.secure": "0",
        "const.debuggable": "1",
        "const.build.characteristics": "tablet",
        "const.product.devicetype": "tablet",
        "const.hdc.secure": "0",
        "const.security.developermode.state": "true",
        "const.cust.devmodel": "QXS-W20",
        "const.cust.vendor": "all",
        "const.cust.region": "cn",
        "const.product.brand": "OnePlus",
        "const.product.manufacturer": "OnePlus",
        "const.product.name": "\"OnePlus Pad Pro\"",
        "const.product.model": "OPD2404",
        "const.software.model": "OPD2404",
        "const.build.product": "opd2404",
        "const.product.hardwareversion": "OPD2404",
    })

    # 4. Unconditional root no-auth USB + TCP HDC
    patch_para(sys_dir / "etc/param/hdc.para", {
        "persist.hdc.mode.usb": "\"enable\"",
        "persist.hdc.mode.tcp": "\"enable\"",
        "const.hdc.secure": "0",
        "persist.hdc.auth_bypass": "1",
    })
    hdcd_cfg = sys_dir / "etc/init/hdcd.cfg"
    if hdcd_cfg.is_file():
        txt = hdcd_cfg.read_text(encoding="utf-8")
        txt = txt.replace("\"setparam const.hdc.secure 1\"", "\"setparam const.hdc.secure 0\"")
        txt = txt.replace("\"uid\" : \"shell\",", "\"uid\" : \"root\",")
        txt = txt.replace(
            "\"gid\" : [ \"shell\", \"log\", \"readproc\", \"file_manager\", \"netsys_socket\" ]",
            "\"gid\" : [ \"root\", \"shell\", \"log\", \"readproc\", \"file_manager\", \"netsys_socket\" ]",
        )
        unlink_write(hdcd_cfg, txt)

    # 5. Disable Kirin-only TEE/HDI/NearLink & unsafe QXS OTA daemons
    for dcfg in ("teecd.cfg", "tlogcat.cfg", "key_enable.cfg", "msdp_musl.cfg",
                 "nearlink_service.cfg", "updater_sa.cfg"):
        p = sys_dir / "etc/init" / dcfg
        if p.is_file():
            unlink_write(p, "{\n    \"jobs\" : [],\n    \"services\" : []\n}\n")

    # 5b. Restore read/exec bits for non-root service configs/tools stripped of original uid by --all-root
    # (Without this, softbus_server fails EACCES on 0400 softbus_*.json -> blocks distributeddata SA 1301
    # -> blocks fusion_connectivity & freezes sceneboard; virt_service 0400/0500 freezes rgm_manager.)
    for rel_dir in (
        "etc/communication",
        "etc/virt_service",
        "lib/virt_service",
        "bin/virt_service",
        "opt/virt_service",
        "bin/cups",
        "bin/uni_print_driver",
        "bin/update",
    ):
        d = sys_dir / rel_dir
        if d.is_dir():
            for root_p, dirs, files in os.walk(d):
                for fn in files:
                    fp = Path(root_p) / fn
                    if fp.is_symlink():
                        continue
                    st = fp.lstat().st_mode & 0o777
                    new_m = st | 0o444
                    if st & 0o100:
                        new_m |= 0o111
                    if new_m != st:
                        os.chmod(fp, new_m)

    # 6. Resolve baselayer.cfg to QXS-W20/all/cn directly
    bl = sys_dir / "etc/cust/baselayer.cfg"
    if bl.is_file():
        btxt = bl.read_text(encoding="utf-8")
        btxt = btxt.replace("${const.cust.devmodel:-factory}", "QXS-W20")
        btxt = btxt.replace("${const.cust.devmodel}", "QXS-W20")
        btxt = btxt.replace("${const.cust.vendor}", "all")
        btxt = btxt.replace("${const.cust.region}", "cn")
        unlink_write(bl, btxt)

    # 7. Tablet variant hw_defaults + ArkWeb Vulkan + hilog readable + huks_service.cfg
    for vpara in ("variant/tablet/base/etc/param/hw_defaults.para",
                  "variant/tablet/china/etc/param/hw_defaults.para"):
        patch_para(sys_dir / vpara, {"const.usb.port.user_hdc.disable": "false"})
    patch_para(sys_dir / "etc/param/web.para", {"web.ohos.vulkan": "true"})
    patch_para(sys_dir / "etc/param/hilog.para", {
        "persist.sys.hilog.binary.on": "false",
        "hilog.debug.on": "true",
        "hilog.private.on": "false",
        "hilog.loggable.global": "I",
    })
    huks_cfg = sys_dir / "etc/init/huks_service.cfg"
    if huks_cfg.is_file():
        txt = huks_cfg.read_text(encoding="utf-8")
        txt = txt.replace("\"exec /system/bin/hks_compatibility_bin\",\r\n", "")
        txt = txt.replace("\"exec /system/bin/hks_compatibility_bin\",\n", "")
        unlink_write(huks_cfg, txt)

    # 8. Graphics: disable DDGR, force Vulkan (Turnip), remove Kirin iGraphics implicit layer
    patch_para(sys_dir / "etc/param/graphic.para", {
        "persist.rosen.disableddgr.enabled": "1",
        "persist.sys.graphic.GpuApitype": "1",
        "const.graphic.gl_to_vk_support": "true",
    })
    ig = sys_dir / "etc/vulkan/igraphics/vulkan/implicit_layer.d/VkLayer_iGraphics.json"
    if ig.is_file():
        ig.unlink()

    # 9. Inject pure-SW HUKS core engine + auto-rotation agent + musl linker namespace inheritance
    unlink_copy(ROOT / "refs/huks/libhuks_engine_core_standard.z.so",
                sys_dir / "lib64/chipset-sdk-sp/libhuks_engine_core_standard.z.so", 0o644)
    unlink_symlink("chipset-sdk-sp/libhuks_engine_core_standard.z.so",
                   sys_dir / "lib64/libhuks_engine_core_standard.z.so")
    unlink_copy(ROOT / "refs/hm7/bin/libopd_rot_ag.z.so",
                sys_dir / "lib64/platformsdk/libopd_rot_ag.z.so", 0o644)
    for ini in (sys_dir / "etc").glob("ld-musl-namespace-aarch64*.ini"):
        patch_musl_ns(ini, ["libgallium-25.0.1.so", "libEGL_mesa.so", "libhuks_engine_core_standard.z.so"])

    # 10. DNS + Mesa drirc
    unlink_write(sys_dir / "etc/resolv.conf",
                 "nameserver 223.5.5.5\nnameserver 223.6.6.6\nnameserver 119.29.29.29\n")
    unlink_write(sys_dir / "etc/drirc",
                 '<?xml version="1.0"?>\n<driconf>\n    <device>\n'
                 '        <application name="Default">\n'
                 '            <option name="disable_blend_func_extended" value="true" />\n'
                 '            <option name="allow_rgb10_configs" value="true" />\n'
                 '        </application>\n    </device>\n</driconf>\n')

    # 11. Apply 9 verified binary patches
    for rel, want_sha, patches in SYSTEM_BINARY_PATCHES:
        target = sys_dir / rel
        raw = bytearray(target.read_bytes())
        got_sha = hashlib.sha256(raw).hexdigest()
        assert got_sha == want_sha, f"SHA mismatch {rel}: {got_sha} != {want_sha}"
        for off, old_h, new_h in patches:
            ob, nb = bytes.fromhex(old_h), bytes.fromhex(new_h)
            assert bytes(raw[off:off + len(ob)]) == ob, f"Byte mismatch {rel}@{off:#x}"
            raw[off:off + len(nb)] = nb
        mode = target.lstat().st_mode & 0o777
        target.unlink()
        target.write_bytes(raw)
        os.chmod(target, mode or 0o644)
        print(f"  [patch-elf] {rel} ({len(patches)} site(s))")

    # 12. sudo mkfs.erofs reads execute-only files (e.g. vm_quit 0001) directly while preserving modes
    pack_erofs(stg, OUT / "system.img", "/", fc)
    subprocess.check_call(["sudo", "rm", "-rf", str(stg)])


def build_sys_prod(fc: Path) -> None:
    print("=== Building sys_prod.img (stripped 4.6 GiB Kirin ai_model + OPD2404 3000x2120) ===", flush=True)
    stg = WORK / "stg_sys_prod"
    mnt = WORK / "mnt_sys_prod"
    if stg.exists():
        subprocess.check_call(["sudo", "rm", "-rf", str(stg)])
    mnt.mkdir(parents=True, exist_ok=True)
    stg.mkdir(parents=True, exist_ok=True)

    raw_sp = ROOT / "refs/hm7/raw/sys_prod.img"
    subprocess.check_call(["sudo", "mount", "-o", "loop,ro", str(raw_sp), str(mnt)])
    try:
        # Copy everything EXCEPT Kirin NPU ai_model (4.6 GiB) and lost+found
        subprocess.check_call([
            "bash", "-c",
            f"sudo tar -C '{mnt}' --exclude='./lost+found' --exclude='./variant/region_comm/china/ai_model' -cf - . | sudo tar -C '{stg}' -xf -",
        ])
    finally:
        subprocess.check_call(["sudo", "umount", str(mnt)])
    subprocess.check_call(["sudo", "chown", "-R", f"{os.getuid()}:{os.getgid()}", str(stg)])
    subprocess.check_call(["sudo", "find", str(stg), "-type", "d", "-exec", "chmod", "u+rwx", "{}", "+"])

    # Clone hw_oem/QXS-W20 -> hw_oem/OPD2404 for tablet 6x10 grid & cust resolution
    for oem_base in ("variant/hw_oem", "anco_spec/hw_product/hw_oem"):
        src_oem = stg / oem_base / "QXS-W20"
        dst_oem = stg / oem_base / "OPD2404"
        if src_oem.is_dir():
            if dst_oem.exists():
                shutil.rmtree(dst_oem)
            subprocess.check_call(["cp", "-al", str(src_oem), str(dst_oem)])
            print(f"  [hw_oem] Cloned {oem_base}/QXS-W20 -> {oem_base}/OPD2404")

    updates = {
        "const.usb.port.user_hdc.disable": "false",
        "persist.sys.graphic.GpuApitype": "1",
        "const.graphic.gl_to_vk_support": "true",
        "persist.rosen.disableddgr.enabled": "1",
        "const.hiwrite.enable_stylus_settings": "false",
        "const.desktop.is_support_scale_with_dpi": "true",
        "const.product.devicetype": "tablet",
        "const.bms.supportAppTypes": "default,tablet,phone,2in1",
        "const.product.brand": "OnePlus",
        "const.product.manufacturer": "OnePlus",
        "const.product.name": "OnePlus Pad Pro",
        "const.product.model": "OPD2404",
        "const.software.model": "OPD2404",
        "const.build.product": "opd2404",
        "const.product.hardwareversion": "OPD2404",
        "const.settings.processor_info_display": "Qualcomm Snapdragon 8 Gen 3",
        "const.nearlink.enable": "false",
        "const.wifi.hw_nearlink_tribandsupport": "false",
        "persist.dupdate_engine.is_support_all_scenario_ota": "false",
        "hilog.loggable.global": "I",
    }
    for rel in (
        "etc/param/hw_defaults.para",
        "variant/hw_oem/factory/etc/param/hw_defaults.para",
        "variant/hw_oem/QXS-W20/etc/param/hw_defaults.para",
        "variant/hw_oem/OPD2404/etc/param/hw_defaults.para",
        "variant/region_comm/china/etc/param/hw_defaults.para",
    ):
        patch_para(stg / rel, updates)

    unlink_copy(DEVICE_DIR / "overlays/sys_prod/hgm_policy_config.xml",
                stg / "etc/graphic/hgm_policy_config.xml", 0o644)
    unlink_copy(DEVICE_DIR / "overlays/sys_prod/display_manager_config.xml",
                stg / "etc/window/resources/display_manager_config.xml", 0o644)

    pack_erofs(stg, OUT / "sys_prod.img", "/sys_prod", fc)
    subprocess.check_call(["sudo", "rm", "-rf", str(stg)])


def build_preload(fc: Path) -> None:
    print("=== Building preload.img (lightweight stub without 2.8 GiB bloat APPs) ===", flush=True)
    stg = WORK / "stg_preload"
    if stg.exists():
        shutil.rmtree(stg)
    subprocess.check_call([
        erofs_tool("fsck.erofs"),
        f"--extract={stg}",
        str(ROOT / "refs/hm7/raw/preload.img"),
    ], env=erofs_env(), stdout=subprocess.DEVNULL)

    app_dir = stg / "app"
    if app_dir.is_dir():
        for child in list(app_dir.iterdir()):
            if child.is_dir():
                shutil.rmtree(child)
            else:
                child.unlink()
    inst = stg / "QXS-W20/all/cn/etc/app/install_list.json"
    if inst.is_file():
        unlink_write(inst, "{\n  \"install_list\": []\n}\n")

    pack_erofs(stg, OUT / "preload.img", "/preload", fc)
    shutil.rmtree(stg)


def build_vendor(fc: Path) -> None:
    print("=== Building vendor.img (OPD2404 VDIs + Turnip + Pure-SW HUKS 1.2 + USB HDC) ===", flush=True)
    stg = WORK / "stg_vendor"
    if stg.exists():
        shutil.rmtree(stg)
    subprocess.check_call(["cp", "-al", str(QXS / "vendor"), str(stg)])

    # Ensure mountpoints for vendor_dlkm & firmware
    for d in ("dlkm", "firmware", "firmware_mnt", "dsp", "bt_firmware", "soccp_firmware", "lib/modules"):
        (stg / d).mkdir(parents=True, exist_ok=True)

    # 1. Remove Kirin-only init cfgs (avoid fighting over USB gadget / Kirin daemons)
    vinit = stg / "etc/init"
    if vinit.is_dir():
        shutil.rmtree(vinit)
    vinit.mkdir(parents=True, exist_ok=True)
    for old_cfg in ("etc/init.KirinX90.cfg", "etc/fstab.KirinX90"):
        p = stg / old_cfg
        if p.exists():
            p.unlink()

    # 2. Remove Kirin Maleoon Vulkan ICD, DisplayEngine driver, and Kirin product vibrator/sensor VDIs
    for rm_rel in (
        "etc/vulkan/icd.d/vulkan_driver_v210.json",
        "lib64/libdisplayengine_driver.z.so",
        "lib64/passthrough/vulkan.hvgr_v210.so",
        "lib64/libhdi_product_vibrator_impl.z.so",
        "lib64/libhdi_product_sensor_impl.z.so",
    ):
        p = stg / rm_rel
        if p.exists() or p.is_symlink():
            p.unlink()

    # 3. Install OPD2404 display composer, allocator, vibrator, and SM8650 ADSP sensor VDIs
    unlink_copy(ROOT / "refs/hm7/bin/libdisplay_composer_vdi_impl.z.so",
                stg / "lib64/libdisplay_composer_vdi_impl.z.so", 0o644)
    unlink_copy(ROOT / "refs/hm7/bin/libdisplay_buffer_vdi_impl.z.so",
                stg / "lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so", 0o644)
    unlink_copy(ROOT / "refs/hm7/bin/libhdi_vibrator_impl.z.so",
                stg / "lib64/libhdi_vibrator_impl.z.so", 0o644)
    unlink_copy(ROOT / "refs/hm7/bin/libhdi_sensor_impl.z.so",
                stg / "lib64/libhdi_sensor_impl.z.so", 0o644)

    # 4. Install pure-SW HUKS 1.2 HDI + core engine, WCN7850 BT vendor lib, & SM8650 primary audio HAL
    unlink_copy(ROOT / "refs/hm7/bin/libhuks_hdi_service_1.2.z.so",
                stg / "lib64/passthrough/libhuks_hdi_service_1.2.z.so", 0o644)
    unlink_copy(ROOT / "refs/huks/libhuks_engine_core_standard.z.so",
                stg / "lib64/passthrough/libhuks_engine_core_standard.z.so", 0o644)
    unlink_copy(ROOT / "refs/hm7/bin/libbt_vendor.z.so",
                stg / "lib64/libbt_vendor.z.so", 0o644)
    unlink_copy(ROOT / "refs/hm7/bin/audio.primary.opd2404.so",
                stg / "lib64/hw/audio.primary.opd2404.so", 0o644)
    unlink_symlink("audio.primary.opd2404.so", stg / "lib64/hw/audio.primary.default.so")
    unlink_symlink("audio.primary.opd2404.so", stg / "lib64/hw/audio.primary.hisi.so")
    unlink_copy(ROOT / "refs/hm7/bin/libOMX_Core.z.so",
                stg / "lib64/passthrough/indirect/libOMX_Core.z.so", 0o644)
    unlink_symlink("passthrough/indirect/libOMX_Core.z.so", stg / "lib64/libOMX_Core.z.so")

    # 5. Install Adreno 750 Turnip Vulkan ICD + libc++_shared + Mesa Zink EGL/GLES aliases + GPU firmware
    unlink_copy(ROOT / "refs/turnip/build/src/freedreno/vulkan/libvulkan_freedreno.so",
                stg / "lib64/libvulkan_freedreno.so", 0o644)
    unlink_copy(ROOT / "refs/turnip/build/src/freedreno/vulkan/libvulkan_freedreno.so",
                stg / "lib64/passthrough/libvulkan_freedreno.so", 0o644)
    unlink_copy(ROOT / "refs/turnip/libc++_shared.so", stg / "lib64/libc++_shared.so", 0o644)
    unlink_copy(ROOT / "refs/turnip/libc++_shared.so", stg / "lib64/passthrough/libc++_shared.so", 0o644)
    unlink_copy(DEVICE_DIR / "overlays/vendor/freedreno_icd.aarch64.json",
                stg / "etc/vulkan/icd.d/freedreno_icd.aarch64.json", 0o644)
    for sub in ("lib64", "lib64/passthrough", "lib64/chipsetsdk"):
        unlink_symlink("/system/lib64/libEGL_mesa.so", stg / f"{sub}/libEGL_impl.so")
        for i in (1, 2, 3):
            unlink_symlink("/system/lib64/libEGL_mesa.so", stg / f"{sub}/libGLESv{i}_impl.so")

    for fw in ("gen70900_aqe.fw", "gen70900_sqe.fw", "gmu_gen70900.bin", "gen70900_zap.mbn"):
        unlink_copy(ROOT / "refs/turnip/oem" / fw, stg / "firmware" / fw, 0o644)
    unlink_copy(ROOT / "refs/turnip/oem/msm_kgsl.ko", stg / "lib/modules/msm_kgsl.ko", 0o644)

    # 6. Install OPD2404 runtime binaries & scripts
    unlink_copy(ROOT / "refs/hm7/bin/opd2404_modload", stg / "bin/opd2404_modload", 0o755)
    unlink_copy(ROOT / "refs/hm7/bin/opd2404_tp_bridge", stg / "bin/opd2404_tp_bridge", 0o755)
    unlink_copy(ROOT / "refs/hm7/bin/opd2404_pd_mapper", stg / "bin/opd2404_pd_mapper", 0o755)
    unlink_copy(ROOT / "refs/hm7/bin/opd2404_mark_boot_ok", stg / "bin/opd2404_mark_boot_ok", 0o755)
    unlink_copy(ROOT / "refs/hm7/bin/opd2404_wowlan", stg / "bin/opd2404_wowlan", 0o755)
    unlink_copy(ROOT / "refs/hm7/bin/tee_unavailable", stg / "bin/tee_unavailable", 0o755)
    unlink_copy(DEVICE_DIR / "overlays/vendor/opd_usb_watch.sh", stg / "bin/opd_usb_watch.sh", 0o755)

    # 6b. Copy stock OPD2404 WLAN firmware/ini, sensor configs, and minimal Bionic runtime for sscrpcd
    sv_mnt = WORK / "mnt_stock_vendor"
    ss_mnt = WORK / "mnt_stock_system"
    sv_mnt.mkdir(parents=True, exist_ok=True)
    ss_mnt.mkdir(parents=True, exist_ok=True)
    subprocess.check_call(["sudo", "mount", "-o", "loop,ro", str(ROOT / "refs/stock141/vendor.img"), str(sv_mnt)])
    subprocess.check_call(["sudo", "mount", "-o", "loop,ro", str(ROOT / "refs/stock141/system.img"), str(ss_mnt)])
    try:
        for rel_d in ("firmware/wlan", "etc/wifi", "etc/sensors"):
            src_d = sv_mnt / rel_d
            dst_d = stg / rel_d
            if src_d.is_dir():
                if dst_d.exists():
                    shutil.rmtree(dst_d)
                subprocess.check_call(["bash", "-c", f"sudo tar -C '{src_d}' -cf - . | (mkdir -p '{dst_d}' && tar -C '{dst_d}' -xf -)"])
                print(f"  [stock] Copied stock OPD2404 vendor/{rel_d}")
        # qca_cld3_kiwi_v2.ko cfg_parse() explicitly requests "wlan/WCNSS_qcom_cfg.ini"
        kiwi_ini = stg / "etc/wifi/kiwi_v2/WCNSS_qcom_cfg.ini"
        if kiwi_ini.is_file():
            unlink_copy(kiwi_ini, stg / "firmware/wlan/WCNSS_qcom_cfg.ini", 0o644)
            print("  [wlan] Installed /vendor/firmware/wlan/WCNSS_qcom_cfg.ini for qca_cld3_kiwi_v2")

        # Copy stock SM8650 Iris 3.3 VPU firmware (/dev/video32 decoder + /dev/video33 encoder)
        vpu_src = sv_mnt / "firmware/vpu33_4v.mbn"
        vpu_dst = stg / "firmware/vpu33_4v.mbn"
        subprocess.check_call(["sudo", "cp", "-L", str(vpu_src), str(vpu_dst)])
        subprocess.check_call(["sudo", "chown", f"{os.getuid()}:{os.getgid()}", str(vpu_dst)])
        os.chmod(vpu_dst, 0o644)
        print("  [vpu] Installed stock /vendor/firmware/vpu33_4v.mbn for SM8650 Iris 3.3")

        # Copy stock AudioReach XML configs (keeps QXS vendor/etc/audio/audio_policy_config.xml untouched)
        for xml_rel in ("etc/usecaseKvManager.xml", "etc/card-defs.xml"):
            src_x = sv_mnt / xml_rel
            dst_x = stg / xml_rel
            subprocess.check_call(["sudo", "cp", "-L", str(src_x), str(dst_x)])
            subprocess.check_call(["sudo", "chown", f"{os.getuid()}:{os.getgid()}", str(dst_x)])
            os.chmod(dst_x, 0o644)
        sku_dst = stg / "etc/audio/sku_pineapple"
        if sku_dst.exists():
            shutil.rmtree(sku_dst)
        subprocess.check_call(["bash", "-c", f"sudo tar -C '{sv_mnt / 'etc/audio/sku_pineapple'}' -cf - . | (mkdir -p '{sku_dst}' && tar -C '{sku_dst}' -xf -)"])
        print("  [audio] Copied stock usecaseKvManager.xml, card-defs.xml, and etc/audio/sku_pineapple")

        # Self-contained Bionic runtime (~15 MiB) for SM8650 ADSP sscrpcd sensorspd + AudioReach opd2404_pald
        bionic_dir = stg / "bionic"
        bionic_lib = bionic_dir / "lib64"
        bionic_lib.mkdir(parents=True, exist_ok=True)
        sys_bionic_files = [
            ("system/bin/bootstrap/linker64", bionic_dir / "linker64", 0o755),
            ("system/lib64/bootstrap/libc.so", bionic_lib / "libc.so", 0o644),
            ("system/lib64/bootstrap/libm.so", bionic_lib / "libm.so", 0o644),
            ("system/lib64/bootstrap/libdl.so", bionic_lib / "libdl.so", 0o644),
            ("system/lib64/bootstrap/libdl_android.so", bionic_lib / "libdl_android.so", 0o644),
            ("system/lib64/ld-android.so", bionic_lib / "ld-android.so", 0o644),
            ("system/lib64/libapexsupport.so", bionic_lib / "libapexsupport.so", 0o644),
            ("system/lib64/libbase.so", bionic_lib / "libbase.so", 0o644),
            ("system/lib64/libbinder.so", bionic_lib / "libbinder.so", 0o644),
            ("system/lib64/libbinder_ndk.so", bionic_lib / "libbinder_ndk.so", 0o644),
            ("system/lib64/libc++.so", bionic_lib / "libc++.so", 0o644),
            ("system/lib64/libcutils.so", bionic_lib / "libcutils.so", 0o644),
            ("system/lib64/libdmabufheap.so", bionic_lib / "libdmabufheap.so", 0o644),
            ("system/lib64/libexpat.so", bionic_lib / "libexpat.so", 0o644),
            ("system/lib64/libhardware.so", bionic_lib / "libhardware.so", 0o644),
            ("system/lib64/libhidlbase.so", bionic_lib / "libhidlbase.so", 0o644),
            ("system/lib64/libion.so", bionic_lib / "libion.so", 0o644),
            ("system/lib64/liblzma.so", bionic_lib / "liblzma.so", 0o644),
            ("system/lib64/libtinyalsa.so", bionic_lib / "libtinyalsa.so", 0o644),
            ("system/lib64/libunwindstack.so", bionic_lib / "libunwindstack.so", 0o644),
            ("system/lib64/libutils.so", bionic_lib / "libutils.so", 0o644),
            ("system/lib64/libutilscallstack.so", bionic_lib / "libutilscallstack.so", 0o644),
            ("system/lib64/libvndksupport.so", bionic_lib / "libvndksupport.so", 0o644),
            ("system/lib64/libz.so", bionic_lib / "libz.so", 0o644),
        ]
        vnd_bionic_files = [
            ("bin/sscrpcd", bionic_dir / "sscrpcd", 0o755),
            ("lib64/libPeripheralStateUtils.so", bionic_lib / "libPeripheralStateUtils.so", 0o644),
            ("lib64/libadsp_default_listener.so", bionic_lib / "libadsp_default_listener.so", 0o644),
            ("lib64/libadsprpc.so", bionic_lib / "libadsprpc.so", 0o644),
            ("lib64/libagm.so", bionic_lib / "libagm.so", 0o644),
            ("lib64/libagm_compress_plugin.so", bionic_lib / "libagm_compress_plugin.so", 0o644),
            ("lib64/libagm_mixer_plugin.so", bionic_lib / "libagm_mixer_plugin.so", 0o644),
            ("lib64/libagm_pcm_plugin.so", bionic_lib / "libagm_pcm_plugin.so", 0o644),
            ("lib64/libar-acdb.so", bionic_lib / "libar-acdb.so", 0o644),
            ("lib64/libar-gpr.so", bionic_lib / "libar-gpr.so", 0o644),
            ("lib64/libar-gsl.so", bionic_lib / "libar-gsl.so", 0o644),
            ("lib64/libar-pal.so", bionic_lib / "libar-pal.so", 0o644),
            ("lib64/libarmemlog.so", bionic_lib / "libarmemlog.so", 0o644),
            ("lib64/libats.so", bionic_lib / "libats.so", 0o644),
            ("lib64/libaudio_log_utils.so", bionic_lib / "libaudio_log_utils.so", 0o644),
            ("lib64/libdiag.so", bionic_lib / "libdiag.so", 0o644),
            ("lib64/libjson.so", bionic_lib / "libjson.so", 0o644),
            ("lib64/liblx-ar_util.so", bionic_lib / "liblx-ar_util.so", 0o644),
            ("lib64/liblx-osal.so", bionic_lib / "liblx-osal.so", 0o644),
            ("lib64/libminkdescriptor.so", bionic_lib / "libminkdescriptor.so", 0o644),
            ("lib64/libminksocket_vendor.so", bionic_lib / "libminksocket_vendor.so", 0o644),
            ("lib64/libosensenativeproxy_client.so", bionic_lib / "libosensenativeproxy_client.so", 0o644),
            ("lib64/libpdmapper.so", bionic_lib / "libpdmapper.so", 0o644),
            ("lib64/libpdnotifier.so", bionic_lib / "libpdnotifier.so", 0o644),
            ("lib64/libqcbor.so", bionic_lib / "libqcbor.so", 0o644),
            ("lib64/libqmi_cci.so", bionic_lib / "libqmi_cci.so", 0o644),
            ("lib64/libqmi_common_so.so", bionic_lib / "libqmi_common_so.so", 0o644),
            ("lib64/libqmi_encdec.so", bionic_lib / "libqmi_encdec.so", 0o644),
            ("lib64/libqrtr.so", bionic_lib / "libqrtr.so", 0o644),
            ("lib64/libsdsprpc.so", bionic_lib / "libsdsprpc.so", 0o644),
            ("lib64/libsensorslog.so", bionic_lib / "libsensorslog.so", 0o644),
            ("lib64/libsndcardparser.so", bionic_lib / "libsndcardparser.so", 0o644),
            ("lib64/libsns_registry_skel.so", bionic_lib / "libsns_registry_skel.so", 0o644),
            ("lib64/libsnsutils.so", bionic_lib / "libsnsutils.so", 0o644),
            ("lib64/libssc_default_listener.so", bionic_lib / "libssc_default_listener.so", 0o644),
            ("lib64/libtinycompress.so", bionic_lib / "libtinycompress.so", 0o644),
            ("lib64/libvmmem.so", bionic_lib / "libvmmem.so", 0o644),
            ("lib64/libvui_intf.so", bionic_lib / "libvui_intf.so", 0o644),
            ("lib64/vendor.qti.hardware.dsp@1.0.so", bionic_lib / "vendor.qti.hardware.dsp@1.0.so", 0o644),
        ]
        for rel, dst, mode in sys_bionic_files:
            subprocess.check_call(["sudo", "cp", "-L", str(ss_mnt / rel), str(dst)])
            subprocess.check_call(["sudo", "chown", f"{os.getuid()}:{os.getgid()}", str(dst)])
            os.chmod(dst, mode)
        for rel, dst, mode in vnd_bionic_files:
            subprocess.check_call(["sudo", "cp", "-L", str(sv_mnt / rel), str(dst)])
            subprocess.check_call(["sudo", "chown", f"{os.getuid()}:{os.getgid()}", str(dst)])
            os.chmod(dst, mode)
        unlink_copy(ROOT / "refs/hm7/bin/libbionic_log.so", bionic_lib / "liblog.so", 0o644)
        unlink_copy(ROOT / "refs/hm7/bin/libaudioroute.so", bionic_lib / "libaudioroute.so", 0o644)
        unlink_symlink("libagm.so", bionic_lib / "libagmclient.so")
        unlink_copy(ROOT / "refs/hm7/bin/opd2404_pald", bionic_dir / "opd2404_pald", 0o755)
        print(f"  [bionic] Installed {len(sys_bionic_files) + len(vnd_bionic_files) + 4} Bionic runtime + AudioReach files")
    finally:
        subprocess.check_call(["sudo", "umount", str(ss_mnt)])
        subprocess.check_call(["sudo", "umount", str(sv_mnt)])

    # 6c. Install OPD2404 ODM assets: 6-speaker aw882xx_acf.bin + /vendor/odm/etc/{sensor,acdbdata,mixer_paths,resourcemanager}
    unlink_copy(ROOT / "refs/hm7/odm_assets/firmware/aw882xx_acf.bin",
                stg / "firmware/aw882xx_acf.bin", 0o644)
    odm_etc_src = ROOT / "refs/hm7/odm_assets/etc"
    odm_etc_dst = stg / "odm/etc"
    if odm_etc_dst.exists():
        shutil.rmtree(odm_etc_dst)
    shutil.copytree(odm_etc_src, odm_etc_dst)
    # Strip any macOS AppleDouble ._ files and ensure json.lst exists for sns_registry_skel
    for dotf in odm_etc_dst.rglob("._*"):
        dotf.unlink()
    jlist = odm_etc_dst / "sensor/config/json_list"
    if jlist.is_file():
        unlink_copy(jlist, odm_etc_dst / "sensor/config/json.lst", 0o644)
    unlink_write(
        stg / "etc/sensors/sns_reg_config",
        "version=3\n"
        "file=hw_platform=/sys/devices/soc0/hw_platform\n"
        "file=platform_subtype=/sys/devices/soc0/platform_subtype\n"
        "file=platform_subtype_id=/sys/devices/soc0/platform_subtype_id\n"
        "file=platform_version=/sys/devices/soc0/platform_version\n"
        "file=soc_id=/sys/devices/soc0/soc_id\n"
        "file=input=json.lst\n"
        "file=revision=/sys/devices/soc0/revision\n"
        "file=config=/odm/etc/sensor/config\n"
        "file=output=/mnt/vendor/persist/sensors/registry/registry\n"
        "property=persist.vendor.sensors.enable.property=/mnt/vendor/persist/sensors/registry/file1\n"
        "property=persist.vendor.sensors.enable.property1=/mnt/vendor/persist/sensors/registry/file2\n",
        0o644,
    )
    print("  [odm] Installed aw882xx_acf.bin + /vendor/odm/etc/{sensor,acdbdata,mixer_paths.xml,resourcemanager.xml}")

    # Ensure mountpoint directories exist in vendor.img
    for mp in ("firmware_mnt", "dsp", "bt_firmware"):
        (stg / mp).mkdir(parents=True, exist_ok=True)

    # 7. Install OPD2404 board cfgs, fstab, and product_opd2404.para
    unlink_copy(DEVICE_DIR / "overlays/vendor/fstab.opd2404", stg / "etc/fstab.opd2404", 0o644)
    unlink_copy(DEVICE_DIR / "overlays/vendor/init.opd2404.cfg", stg / "etc/init.opd2404.cfg", 0o644)
    unlink_copy(DEVICE_DIR / "overlays/vendor/init.opd2404.usb.cfg", stg / "etc/init.opd2404.usb.cfg", 0o644)
    unlink_copy(DEVICE_DIR / "overlays/vendor/tee_unavailable.cfg", stg / "etc/init/tee_unavailable.cfg", 0o644)

    udid = hashlib.sha256(f"opd2404:{DEVICE_SERIAL}".encode()).hexdigest().upper()
    unlink_write(
        stg / "etc/param/product_opd2404.para",
        f"const.product.brand=OnePlus\n"
        f"const.product.manufacturer=OnePlus\n"
        f"const.product.name=OnePlus Pad Pro\n"
        f"const.build.product=opd2404\n"
        f"const.product.model=OPD2404\n"
        f"const.software.model=OPD2404\n"
        f"const.settings.processor_info_display=Qualcomm Snapdragon 8 Gen 3\n"
        f"const.product.udid={udid}\n"
        f"const.cust.devmodel=QXS-W20\n"
        f"const.cust.vendor=all\n"
        f"const.cust.region=cn\n"
        f"const.product.devicetype=tablet\n"
        f"const.build.characteristics=tablet\n"
        f"const.bms.supportAppTypes=default,tablet,phone,2in1\n"
        f"const.distributed_file_property.enabled=false\n"
        f"const.usb.port.user_hdc.disable=false\n"
        f"const.hdc.secure=0\n"
        f"persist.hdc.auth_bypass=1\n"
        f"persist.sys.graphic.GpuApitype=1\n"
        f"persist.rosen.disableddgr.enabled=1\n"
        f"const.graphic.gl_to_vk_support=true\n",
    )

    pack_erofs(stg, OUT / "vendor.img", "/vendor", fc)
    shutil.rmtree(stg)


def build_chip_prod(fc: Path) -> None:
    print("=== Building chip_prod.img (pruned Kirin HDF hosts) ===", flush=True)
    stg = WORK / "stg_chip_prod"
    if stg.exists():
        shutil.rmtree(stg)
    subprocess.check_call(["cp", "-al", str(QXS / "chip_prod"), str(stg)])

    # Remove Kirin CameraDaemon.cfg
    cam_cfg = stg / "etc/init/CameraDaemon.cfg"
    if cam_cfg.is_file():
        cam_cfg.unlink()

    # Keep only generic/OPD2404-safe HDF hosts in hdf_devhost.cfg
    hdf_p = stg / "etc/init/hdf_devhost.cfg"
    hdf = json.loads(hdf_p.read_text(encoding="utf-8"))
    kept = [s for s in hdf["services"] if s.get("name") in KEEP_HDF_HOSTS]
    for s in kept:
        if s.get("name") in ("blue_host", "vibrator_host", "sensor_host", "audio_host", "codec_host", "usb_host"):
            s["sandbox"] = 0
            caps = list(s.get("caps", []))
            for c in ("DAC_OVERRIDE", "DAC_READ_SEARCH"):
                if c not in caps:
                    caps.append(c)
            s["caps"] = caps
    unlink_write(hdf_p, json.dumps({"services": kept}, indent=2) + "\n")
    print(f"  [hdf_devhost] Kept {len(kept)}/{len(hdf['services'])} hosts: {[s['name'] for s in kept]}")

    pack_erofs(stg, OUT / "chip_prod.img", "/chip_prod", fc)
    shutil.rmtree(stg)


def main() -> int:
    global ROOT, QXS, UTILS, WORK, OUT, DEVICE_SERIAL
    ap = argparse.ArgumentParser(description="Build patched QXS-W20 HMOS 7.0 EROFS partitions for OPD2404 (SM8650)")
    ap.add_argument("--assets-root", default=str(ROOT), help="Workspace holding refs/{hm7,huks,turnip,stock141}")
    ap.add_argument("--qxs-dir", default=str(QXS), help="Unpacked QXS-W20 {system,vendor,chip_prod} directory")
    ap.add_argument("--utils-dir", default=str(UTILS), help="Prefix containing usr/bin/{mkfs.erofs,fsck.erofs} (default: /)")
    ap.add_argument("--work-dir", default=str(WORK), help="Temporary staging directory")
    ap.add_argument("--out-dir", default=str(OUT), help="Output directory for *.img")
    ap.add_argument("--serial", default=DEVICE_SERIAL, help="Device serial seed for deterministic UDID")
    ap.add_argument("targets", nargs="*", choices=["vendor", "chip_prod", "preload", "system", "sys_prod"],
                    help="Partitions to build (default: all 5)")
    args = ap.parse_args()

    ROOT = Path(args.assets_root)
    QXS = Path(args.qxs_dir)
    UTILS = Path(args.utils_dir)
    WORK = Path(args.work_dir)
    OUT = Path(args.out_dir)
    DEVICE_SERIAL = args.serial

    WORK.mkdir(parents=True, exist_ok=True)
    OUT.mkdir(parents=True, exist_ok=True)
    fc = build_combined_file_contexts()

    targets = args.targets or ["vendor", "chip_prod", "preload", "system", "sys_prod"]
    builders = {
        "vendor": build_vendor,
        "chip_prod": build_chip_prod,
        "preload": build_preload,
        "system": build_system,
        "sys_prod": build_sys_prod,
    }
    for t in targets:
        builders[t](fc)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
