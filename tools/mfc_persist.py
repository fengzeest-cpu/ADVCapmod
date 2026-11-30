#!/usr/bin/env python3
"""存档持久化验证（无卡）：多存档排序 → 重启 → 存档仍在 → 读回校验 → 中间删。

这一项最贴近真实使用：存完档拔电，下次开机还要能读出来。
运行： python mfc_persist.py
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dev

ser = dev.open_port()
fails = []


def _drain(quiet=0.15, hard=1.0):
    ser.timeout = 0.05
    end = time.time() + hard
    last = time.time()
    while time.time() < end:
        d = ser.read(4096)
        if d:
            last = time.time()
        elif time.time() - last >= quiet:
            break
    ser.timeout = 1


def _collect(limit):
    """收集输出直到静默 0.6s 或到 limit 秒。"""
    import time
    buf = ""
    end = time.time() + limit
    idle = 0.0
    while time.time() < end:
        time.sleep(0.08)
        chunk = ser.read_all().decode("utf-8", "replace")
        if chunk:
            buf += chunk
            idle = 0.0
        else:
            idle += 0.08
            if idle >= 0.6 and buf:
                break
    return buf


def cmd(c, wait=0.8, retry=1):
    """发命令并收集输出。

    Windows 上 USB CDC 偶发「设备已回复但主机读不到」，直到下次写入才解锁。
    所以在没读到输出时发一个空行去踢缓冲——空命令固件直接忽略，不会像
    重发原命令那样把 del/save 执行两遍。
    """
    import time
    for attempt in range(retry + 1):
        _drain()
        ser.write((c + "\n").encode())
        buf = _collect(max(wait, 6.0))
        if not buf:
            ser.write(b"\n")
            buf = _collect(3.0)
        if buf or attempt == retry:
            print(f"$ {c}\n{buf}", flush=True)
            return buf
    return buf



def check(name, cond, detail=""):
    if cond:
        print(f"  [ok] {name}", flush=True)
    else:
        fails.append(f"{name} {detail}")
        print(f"  [FAIL] {name} {detail}", flush=True)


def count_list(out):
    for l in out.splitlines():
        if l.startswith("MFC list n="):
            return int(l.split("=")[1])
    return -1


print("=== 0. 清场 ===", flush=True)
cmd("mfc reset", 0.6)
out = cmd("mfc list", 2.0, retry=2)
n = count_list(out)
for i in range(max(n, 0), 0, -1):
    cmd(f"mfc del {i}", 1.0, retry=0)
cmd("mfc list", 2.0)

print("\n=== 1. 造 3 个存档（含中文名）===", flush=True)
for nm in ("zeta", "alpha", "测试"):
    cmd("mfc reset", 0.5)
    cmd("mfc fake", 0.8)
    o = cmd(f"mfc save {nm}", 3.0, retry=0)
    check(f"save {nm}", "OK mfc save" in o, o.strip())
o = cmd("mfc list", 3.0)
check("3 个存档", count_list(o) == 3, f"n={count_list(o)}")
check("中文名被安全化", "测试" not in o, o.strip())

print("\n=== 2. 重启（RTS 拉 EN 硬复位）===", flush=True)
cmd("reboot", 1.0, retry=0)
time.sleep(5.0)
boot = ""
t0 = time.time()
while time.time() - t0 < 6:
    boot += ser.read_all().decode("utf-8", "replace")
    time.sleep(0.15)
print(boot[:400], flush=True)
# USB CDC 在重启瞬间会重枚举，「CAP LAB」那行可能读不到，所以用
# stat 里的运行秒数当证据：重启后 up= 必然是个位数。
o = cmd("stat", 1.0, retry=2)
import re
m = re.search(r"up=(\d+)s", o)
up = int(m.group(1)) if m else -1
check("确实重启了（up<20s）", 0 <= up < 20, f"up={up}")

print("\n=== 3. 重启后存档仍在 ===", flush=True)
o = cmd("mfc list", 3.0)
check("重启后 3 个存档", count_list(o) == 3, f"n={count_list(o)}")

print("\n=== 4. 读回校验 ===", flush=True)
o = cmd("mfc load 1", 2.5)
check("重启后 load 成功", "OK mfc load 1" in o, o.strip())
o = cmd("mfc verify", 1.0)
check("重启后数据一致", "OK mfc verify" in o and "bad=0" in o, o.strip())

print("\n=== 5. 中间删除后重新编号 ===", flush=True)
o = cmd("mfc list", 3.0)
names = [l.split(" ", 2)[2].strip() if len(l.split(" ", 2)) > 2 else "" for l in o.splitlines()
         if l.startswith("MFC ") and not l.startswith("MFC list")]
print("  删除前:", names, flush=True)
cmd("mfc del 2", 1.2)
o = cmd("mfc list", 3.0)
check("删中间剩 2 个", count_list(o) == 2, f"n={count_list(o)}")

print("\n=== 6. 收尾清场 ===", flush=True)
n = count_list(o)
for i in range(max(n, 0), 0, -1):
    cmd(f"mfc del {i}", 1.0, retry=0)
o = cmd("mfc list", 3.0)
check("清场后为 0", count_list(o) == 0, f"n={count_list(o)}")
o = cmd("stat", 0.8)
check("系统存活", "fw=" in o, o.strip())

ser.close()
print("\n===== 结果 =====", flush=True)
if fails:
    for f in fails:
        print("FAIL:", f, flush=True)
    sys.exit(1)
print("持久化验证全部通过", flush=True)
