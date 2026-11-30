#!/usr/bin/env python3
"""MIFARE Classic 空流程验证（无卡）：只验命令注册、错误路径、字典加载、UI 空态、按键安全。

有卡之后要验的是 probe/crack/read/write 的真实数据，不在本脚本范围内。
运行： python mfc_emptytest.py
"""
import os
import sys
import time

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



def expect(name, out, want, forbid=("Guru", "abort()", "Backtrace", "rst:0x", "stack overflow")):
    """want 里任一关键片段出现即通过；forbid 出现即失败。"""
    bad = [f for f in forbid if f in out]
    ok = any(w in out for w in want)
    if bad:
        fails.append(f"{name}: 崩溃痕迹 {bad}")
        print(f"  [FAIL] {name} 出现崩溃痕迹 {bad}", flush=True)
    elif not ok:
        fails.append(f"{name}: 期望 {want}")
        print(f"  [FAIL] {name} 期望包含 {want}", flush=True)
    else:
        print(f"  [ok] {name}", flush=True)


print("=== 0. 基线 ===", flush=True)
# 先把内存里的卡清掉：上一轮测试（比如 fake/load）可能留下数据，
# 会让后面「无卡」的判断失真。
cmd("mfc reset", 0.8)
cmd("mfc del 1", 0.8)
base = cmd("stat", 0.8)
expect("stat 基线", base, ["fw="])

print("\n=== 1. 命令表 ===", flush=True)
h = cmd("help", 0.6)
expect("help 含 mfc", h, ["mfc"])

print("\n=== 2. 无卡 probe 族 ===", flush=True)
expect("mfc（无参=info）", cmd("mfc", 2.5), ["ERR mfc"])
expect("mfc info", cmd("mfc info", 2.5), ["ERR mfc"])
expect("mfc dict 0", cmd("mfc dict 0", 3.0), ["ERR mfc probe", "ERR mfc dict"])
expect("mfc crack 无卡", cmd("mfc crack", 1.2), ["no card"])
expect("mfc read 无卡", cmd("mfc read", 1.2), ["no card"])

print("\n=== 3. 无数据只读命令 ===", flush=True)
k = cmd("mfc keys", 0.8)
expect("mfc keys 空卡", k, ["MFC K", "no card", "OK mfc"], forbid=("Guru", "Backtrace"))
cmd("mfc show 0 4", 0.8)
expect("mfc show 空卡", cmd("mfc show 0 4", 0.8), ["MFC B", "no card", "ERR"], forbid=("Guru",))
expect("mfc list", cmd("mfc list", 1.5), ["MFC list"])
expect("mfc load 1", cmd("mfc load 1", 1.0), ["ERR mfc load", "OK mfc load"])
expect("mfc del 1", cmd("mfc del 1", 1.0), ["ERR mfc del", "OK mfc del"])
expect("mfc save 无卡", cmd("mfc save", 1.0), ["ERR mfc save"])
expect("mfc write 越界块", cmd("mfc write 0 00112233445566778899AABBCCDDEEFF", 1.0),
       ["bad block", "ERR mfc write"])
expect("mfc sdkeys", cmd("mfc sdkeys", 2.0), ["mfc sdkeys"])
expect("mfc bench 无卡", cmd("mfc bench 10", 2.0), ["bench", "no card", "ERR"])
expect("mfc 未知子命令", cmd("mfc zzz", 0.6), ["ERR mfc: info|"])

print("\n=== 4. UI 空态 + 按键安全 ===", flush=True)
cmd("ui mfc", 1.2)
dev.snap(ser, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "mfc_empty.png"))
# 无卡时乱按：ENTER / DEL / 方向，确认不崩、能退回
cmd("key enter", 0.6)
cmd("key del", 0.6)
s = cmd("stat", 0.8)
expect("UI 乱按后仍存活", s, ["fw="])

print("\n=== 5. 收尾自检 ===", flush=True)
cmd("ui menu", 0.6)
kb = cmd("kbstat", 1.5)
expect("kbstat 正常", kb, ["KB", "kb"])
final = cmd("stat", 0.8)
expect("最终 stat", final, ["fw="])

ser.close()

print("\n===== 结果 =====", flush=True)
if fails:
    for f in fails:
        print("FAIL:", f, flush=True)
    sys.exit(1)
print("全部通过（空流程）", flush=True)
