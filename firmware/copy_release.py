# 编译后置脚本：编译完成后把两个固件包放进项目 release/ 文件夹（与 firmware/ 同级）。
# 由 platformio.ini 的 extra_scripts 挂载，每次 pio run 出 bin 后自动执行。
# 版本号取自 src/cfg.h 的 FW_VERSION，产物：
#   ADVCapmod-<版本>-app.bin   —— app 本体（烧分区起始地址，本机 caplab 槽 0x620000）
#   ADVCapmod-<版本>-full.bin  —— bootloader/分区表/otadata 占位/app 四段合并的整包
#                                 （烧 0x0，分段地址同 dist 时代口径；不加 --fill-flash-size）
Import("env")
import os
import re
import shutil
import subprocess
import tempfile

APP_PREFIX = "ADVCapmod"


def _fw_version(project_dir):
    with open(os.path.join(project_dir, "src", "cfg.h"), encoding="utf-8") as f:
        m = re.search(r'FW_VERSION\s*=\s*"([^"]*)"', f.read())
    return m.group(1) if m else "0.0.0"


def _esptool_script(env):
    # 平台包里的 esptool.py。注意 $PLATFORMIO_PACKAGES_DIR 在 post 脚本里
    # 未必能解析出 ~/.platformio/packages，所以两处都试，再兜底 penv 的 esptool.py。
    cands = [
        os.path.join(env.subst("$PLATFORMIO_PACKAGES_DIR"),
                     "tool-esptoolpy", "esptool.py"),
        os.path.expanduser(os.path.join("~", ".platformio", "packages",
                                        "tool-esptoolpy", "esptool.py")),
    ]
    for c in cands:
        if os.path.isfile(c):
            return c
    return None


def copy_to_release(source, target, env):
    proj_dir = env.subst("$PROJECT_DIR")            # .../CapLab/firmware
    bld_dir = env.subst("$BUILD_DIR")
    rel_dir = os.path.normpath(os.path.join(proj_dir, "..", "release"))
    os.makedirs(rel_dir, exist_ok=True)
    ver = _fw_version(proj_dir)
    app_bin = os.path.join(bld_dir, env.subst("${PROGNAME}") + ".bin")

    # 1) app 版：直接复制
    dst_app = os.path.join(rel_dir, "%s-%s-app.bin" % (APP_PREFIX, ver))
    shutil.copy2(app_bin, dst_app)
    print("[copy_release] %s -> %s" % (app_bin, dst_app))

    # 2) full 版：四段合并（bootloader 0x1000 / 分区表 0x8000 / otadata 全FF 占位 0xE000 / app 0x10000）
    boot = os.path.join(bld_dir, "bootloader.bin")
    part = os.path.join(bld_dir, "partitions.bin")
    if not (os.path.isfile(boot) and os.path.isfile(part)):
        print("[copy_release] WARN: bootloader/partitions bin 缺失，跳过 full.bin")
        return
    esptool = _esptool_script(env)
    if not esptool:
        print("[copy_release] WARN: 找不到 tool-esptoolpy/esptool.py，跳过 full.bin")
        return

    # otadata 占位：8KB 全 0xFF（烧下去就是"不指定任何 OTA 槽"，由 M5Launcher 引导）
    tmpdir = tempfile.mkdtemp(prefix="caplab-otadata-")
    otadata = os.path.join(tmpdir, "otadata_ff.bin")
    with open(otadata, "wb") as f:
        f.write(b"\xFF" * 8192)

    dst_full = os.path.join(rel_dir, "%s-%s-full.bin" % (APP_PREFIX, ver))
    cmd = [env.subst("$PYTHONEXE"), esptool,
           "--chip", "esp32s3", "merge_bin", "-o", dst_full,
           "0x1000", boot,
           "0x8000", part,
           "0xE000", otadata,
           "0x10000", app_bin]
    r = subprocess.run(cmd, capture_output=True, text=True)
    shutil.rmtree(tmpdir, ignore_errors=True)
    if r.returncode == 0:
        print("[copy_release] %s -> %s" % (app_bin, dst_full))
    else:
        print("[copy_release] ERROR: merge_bin 失败：\n%s\n%s" % (r.stdout[-500:], r.stderr[-500:]))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", copy_to_release)
