# 编译后置脚本：把固件 bin 复制到项目 release/ 文件夹（与 firmware/ 同级）。
# 由 platformio.ini 的 extra_scripts 挂载，每次 pio run 出 bin 后自动执行。
# 版本号取自 src/cfg.h 的 FW_VERSION，产物名：ADVCapmod-<版本>-app.bin
Import("env")
import os
import re
import shutil


def _fw_version(project_dir):
    with open(os.path.join(project_dir, "src", "cfg.h"), encoding="utf-8") as f:
        m = re.search(r'FW_VERSION\s*=\s*"([^"]*)"', f.read())
    return m.group(1) if m else "0.0.0"


def copy_to_release(source, target, env):
    proj_dir = env.subst("$PROJECT_DIR")            # .../CapLab/firmware
    rel_dir = os.path.normpath(os.path.join(proj_dir, "..", "release"))
    os.makedirs(rel_dir, exist_ok=True)
    src = os.path.join(env.subst("$BUILD_DIR"), env.subst("${PROGNAME}") + ".bin")
    dst = os.path.join(rel_dir, "ADVCapmod-%s-app.bin" % _fw_version(proj_dir))
    shutil.copy2(src, dst)
    print("[copy_release] %s -> %s" % (src, dst))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", copy_to_release)
