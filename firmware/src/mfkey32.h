#pragma once
// ── MfKey32 求解器（读卡器侧密钥恢复）────────────────────────────
// 数学与 Proxmark3/mfkey32v2、Flipper MFKey 相同（GPL 开源实现的重实现）。
// 内存轻量化：深预过滤（16 bit 全部用于预过滤）+ 逐候选 DFS + 二次认证验证，
// 峰值 RAM < 30KB，适配 ESP32-S3 无 PSRAM（对比 mfkey32v2 需要 ~32MB）。
// v1.9.8-detect

#include <stdint.h>

namespace mfk {

struct Params {
    uint32_t cuid;
    uint32_t nt0, nr0, ar0;   // 第一次认证：卡 nonce、读卡器加密应答
    uint32_t nt1, nr1, ar1;   // 第二次认证（同扇区/同键类型）
};

// 求解密钥。outKey 为 48 位密钥。tag 为进度前缀（串口+屏幕实时反馈）。
// 每完成一个 MSB 桶打印一次 [SOLVE] 进度；全程 16 桶。
bool solve(const Params& p, uint64_t& outKey, const char* tag = nullptr);

// 闭环自测：内置已知密钥合成两次认证的密文对 → 求解 → 比对（打印结果）
bool selfTest();

// 完整模拟的卡侧（PICC）Crypto1 数学自测：纯数学验证认证方向，不碰射频。
// 验证：正确密钥认证通过 / 卡侧 at 应答可解 / 错误密钥必失败 / 加密 parity 自洽。
bool emuSelfTest();

// MIFARE PRNG successor（采集端与求解端共用）
uint32_t prngSuccessor(uint32_t x, uint32_t n);

}  // namespace mfk
