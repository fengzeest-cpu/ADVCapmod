#!/usr/bin/env python3
"""MIFARE Classic 存档往返验证（无卡）：造数据 → 存盘 → 清内存 → 读回 → 逐块校验。

覆盖：save 写 .mfc/.mfd、list 列目录、load 解析元数据+密钥位图+块数据、
      keys 打印密钥表、show 打印块内容、del 删档、自定义文件名。

运行： python mfc_roundtrip.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dev

ser = dev.open_port()
fails = []


def _drain(quiet=0.15, hard=1.0):
    """排空待读数据（不要用 reset_input_buffer：主机会把设备 CDC 端 stall 住）"""
    import time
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


BAD = ("Guru", "Backtrace", "rst:0x", "stack overflow")

# ── 0. 清场：删掉目录里已有的存档，保证编号可预期 ──
print("=== 0. 清场 ===", flush=True)
out = cmd("mfc list", 3.0)
for line in out.splitlines():
    p = line.split()
    if len(p) >= 2 and p[0] == "MFC" and p[1].isdigit():
        cmd(f"mfc del {p[1]}", 0.6)
cmd("mfc list", 3.0)

# ── 1. 造卡并校验内存 ──
print("\n=== 1. 造 1K 假卡 ===", flush=True)
o = cmd("mfc fake", 1.0)
check("fake 成功", "OK mfc fake" in o, o.strip())
o = cmd("mfc verify", 1.0)
check("内存校验 bad=0", "OK mfc verify" in o and "bad=0" in o, o.strip())

# ── 2. 存盘 ──
print("\n=== 2. 存盘（自定义名 mfctest）===", flush=True)
o = cmd("mfc save mfctest", 2.0)
check("save 成功", "OK mfc save mfctest" in o, o.strip())
o = cmd("mfc list", 3.0)
check("list 有 mfctest", "mfctest" in o, o.strip())

# ── 3. 密钥表与块内容 ──
print("\n=== 3. 密钥表 / 块内容 ===", flush=True)
o = cmd("mfc keys", 1.0)
k = [l for l in o.splitlines() if l.startswith("MFC K")]
check("keys 16 扇区", len(k) == 16, f"got {len(k)}")
check("keys 全 FF", all("A=FFFFFFFFFFFF B=FFFFFFFFFFFF" in l for l in k), k[0] if k else "")

o = cmd("mfc show 0 4", 1.0)
check("show B000 递增字节", "MFC B000 B0B1B2B3B4B5B6B7B8B9BABBBCBDBEBF" in o, o.strip())
check("show B003 trailer", "FF078069" in o, o.strip())

# ── 4. 清内存 ──
print("\n=== 4. 清内存 ===", flush=True)
o = cmd("mfc reset", 0.8)
check("reset 成功", "OK mfc reset" in o, o.strip())
o = cmd("mfc stat", 1.0)
check("清空后 stat 为空", "ERR mfc stat" in o, o.strip())
o = cmd("mfc verify", 1.0)
check("清空后 verify 不通过", "ERR mfc verify" in o, o.strip())

# ── 5. 读回并逐块校验 ──
print("\n=== 5. 读回 ===", flush=True)
o = cmd("mfc load 1", 2.0)
check("load 成功", "OK mfc load 1" in o, o.strip())
o = cmd("mfc verify", 1.0)
check("往返数据一致 bad=0", "OK mfc verify" in o and "bad=0" in o, o.strip())
o = cmd("mfc stat", 1.0)
check("读回后 uid 一致", "DE:AD:BE:EF" in o, o.strip())
check("读回后 1024 字节", "bytes=1024" in o, o.strip())
check("读回后 64 块全读", "read=64" in o, o.strip())
# info 是重新读卡（无卡会失败），但失败不能抹掉刚 load 的存档
o = cmd("mfc info", 3.0)
check("无卡 info 报错", "ERR mfc" in o, o.strip())
o = cmd("mfc stat", 1.0)
check("info 失败不毁存档", "DE:AD:BE:EF" in o, o.strip())

# ── 6. 删档 ──
print("\n=== 6. 删档 ===", flush=True)
o = cmd("mfc del 1", 1.0)
check("del 成功", "OK mfc del 1" in o, o.strip())
o = cmd("mfc list", 3.0)
check("删完目录空", "n=0" in o, o.strip())

# ── 7. 收尾 ──
print("\n=== 7. 收尾 ===", flush=True)
o = cmd("stat", 0.8)
check("系统存活", "fw=" in o and not any(b in o for b in BAD), o.strip())

ser.close()
print("\n===== 结果 =====", flush=True)
if fails:
    for f in fails:
        print("FAIL:", f, flush=True)
    sys.exit(1)
print("存档往返全部通过", flush=True)
