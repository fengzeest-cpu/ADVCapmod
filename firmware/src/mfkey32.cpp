// ── MfKey32 求解器实现 ──────────────────────────────────────────
// 采集 {nt, {nr}, {ar}} 密文对后恢复密钥，等价 Flipper "Extract MF Keys"。
// 求解核心：Flipper 官方 MFKey 位切片求解器移植（src/mfk/，GPL 实现移植），
// 峰值 RAM ~88KB（内存不足自动减半至 MSB_LIMIT=8）。
// 自研 DFS 方案已证伪（16bit filter 约束后每侧幸存 ~60 万，期望子代数=1.0
// 无法剪枝，必须依赖 contribution+bucket 配对机制）——勿再走回头路。
//
// 本文件保留：
//   - 生成端（selfTest 合成密文对用）：crypto1Init/Bit/Word + prngSuccessor
//     位序约定 (i-1)^7 / i^7 初始化、BEBIT 词序，已知向量闭环验证通过
//   - solve()：转发 mfk::solveFlipper
// v1.9.8-detect
#include "mfkey32.h"
#include <string.h>
#include <esp_random.h>
#include <Arduino.h>

namespace mfk {

// Flipper 位切片求解器入口（src/mfk/mfk_glue.cpp）
bool solveFlipper(const Params& p, uint64_t& outKey, const char* tag);

namespace {

#define BIT_(x, n) (((x) >> (n)) & 1)
#define BEBIT_(x, n) BIT_(x, (n) ^ 24)

// Crypto1 滤波函数（读低 20 bit，与 Flipper lookup 表等价）
inline int filter(uint32_t x) {
    uint32_t f;
    f  = 0xf22c0 >> (x & 0xf) & 16;
    f |= 0x6c9c0 >> (x >> 4 & 0xf) & 8;
    f |= 0x3c8b0 >> (x >> 8 & 0xf) & 4;
    f |= 0x1e458 >> (x >> 12 & 0xf) & 2;
    f |= 0x0d938 >> (x >> 16 & 0xf) & 1;
    return BIT_(0xEC57E80A, f);
}

// ⚠ Flipper 常量（24 位、bit0=0）。已知向量验证仅此组通过；
//   Proxmark 部分分支的 0x29CE5C5/0x870805 会使正向链不匹配。
constexpr uint32_t LF_POLY_ODD  = 0x29CE5C;
constexpr uint32_t LF_POLY_EVEN = 0x870804;

inline int evenparity32(uint32_t x) {
    x ^= x >> 16;
    x ^= x >> 8;
    x ^= x >> 4;
    x ^= x >> 2;
    x ^= x >> 1;
    return x & 1;
}

struct State {
    uint32_t odd, even;
};

// Flipper/crapto1 约定：(i-1)^7 / i^7 交错装载（已知向量正向链验证 MATCH）
inline void crypto1Init(State& s, uint64_t key) {
    s.odd = s.even = 0;
    for (int i = 47; i > 0; i -= 2) {
        s.odd  = s.odd << 1 | BIT_(key, (i - 1) ^ 7);
        s.even = s.even << 1 | BIT_(key, i ^ 7);
    }
}

inline uint8_t crypto1Bit(State& s, uint8_t in, int isEnc) {
    uint32_t feedin;
    uint8_t ret = filter(s.odd);
    feedin  = ret & (!!isEnc);
    feedin ^= !!in;
    feedin ^= LF_POLY_ODD & s.odd;
    feedin ^= LF_POLY_EVEN & s.even;
    s.even = s.even << 1 | evenparity32(feedin);
    uint32_t t = s.odd;
    s.odd  = s.even;
    s.even = t;
    return ret;
}

// crypto1_word：BEBIT(in,i)=BIT(in,i^24)，ret |= bit << (24^i)
inline uint32_t crypto1Word(State& s, uint32_t in, int isEnc) {
    uint32_t ret = 0;
    for (int i = 0; i < 32; ++i) {
        const int j = i ^ 24;
        ret |= (uint32_t)crypto1Bit(s, (uint8_t)((in >> j) & 1), isEnc) << j;
    }
    return ret;
}

}  // namespace

uint32_t prngSuccessor(uint32_t x, uint32_t n) {
    // SWAPENDIAN
    x = (x >> 8 & 0xff00ff) | (x & 0xff00ff) << 8;
    x = x >> 16 | x << 16;
    while (n--) {
        x = x >> 1 | (x >> 16 ^ x >> 18 ^ x >> 19 ^ x >> 21) << 31;
    }
    x = (x >> 8 & 0xff00ff) | (x & 0xff00ff) << 8;
    x = x >> 16 | x << 16;
    return x;
}

bool solve(const Params& p, uint64_t& outKey, const char* tag) {
    return solveFlipper(p, outKey, tag ? tag : "?");
}

bool selfTest() {
    // 1) mfkey32v2 README 公开已知向量（uid=939be0d5 → A0A1A2A3A4A5）
    //    独立真值：验证求解器 + get_lfsr 位序，与生成端解耦
    {
        Params v{0x939be0d5u, 0x4e70d691u, 0xb3a576beu, 0x02c1559bu,
                 0xc6efb126u, 0xd24dd966u, 0x03fc7386u};
        uint64_t k = 0;
        const uint32_t t0 = millis();
        const bool ok = solve(v, k);
        Serial.printf("[SELFTEST] vector: solve=%s key=%012llX (%lums) expect=A0A1A2A3A4A5 %s\n",
                      ok ? "OK" : "FAIL", (unsigned long long)k,
                      (unsigned long)(millis() - t0),
                      (ok && k == 0xA0A1A2A3A4A5ULL) ? "MATCH" : "MISMATCH");
        if (!ok || k != 0xA0A1A2A3A4A5ULL) return false;
    }

    // 2) 合成闭环：随机密钥环境用真密钥生成两次认证密文对 → 求解 → 比对
    //    （同时验证生成端与求解端常量/位序一致）
    const uint64_t key  = 0xA0A1A2A3A4A5ULL;
    const uint32_t cuid = 0x12345678;
    const uint32_t nr0p = esp_random(), nr1p = esp_random();
    const uint32_t nt0  = esp_random(), nt1  = esp_random();

    uint32_t nr0e, ar0e, nr1e, ar1e;
    {
        State st;
        crypto1Init(st, key);
        crypto1Word(st, cuid ^ nt0, 0);
        nr0e = nr0p ^ crypto1Word(st, nr0p, 0);
        ar0e = prngSuccessor(nt0, 64) ^ crypto1Word(st, 0, 0);
        crypto1Init(st, key);
        crypto1Word(st, cuid ^ nt1, 0);
        nr1e = nr1p ^ crypto1Word(st, nr1p, 0);
        ar1e = prngSuccessor(nt1, 64) ^ crypto1Word(st, 0, 0);
    }
    Serial.printf("[SELFTEST] true key A0A1A2A3A4A5 cuid %08lX\n", (unsigned long)cuid);
    Serial.printf("[SELFTEST] synth: cuid %08lX nt0 %08lX nr0 %08lX ar0 %08lX "
                  "nt1 %08lX nr1 %08lX ar1 %08lX\n", (unsigned long)cuid,
                  (unsigned long)nt0, (unsigned long)nr0e, (unsigned long)ar0e,
                  (unsigned long)nt1, (unsigned long)nr1e, (unsigned long)ar1e);

    Params p{cuid, nt0, nr0e, ar0e, nt1, nr1e, ar1e};
    uint64_t found = 0;
    const uint32_t t0 = millis();
    const bool ok = solve(p, found);
    Serial.printf("[SELFTEST] synth solve=%s key=%012llX (%lums) %s\n", ok ? "OK" : "FAIL",
                  (unsigned long long)found, (unsigned long)(millis() - t0),
                  (ok && found == key) ? "MATCH" : "MISMATCH");
    return ok && found == key;
}

// ── 卡侧（PICC）Crypto1 数学自测 ──────────────────────────────
// 不碰射频，纯数学验证完整模拟即将实现的"卡侧方向"：
//   读卡器侧合成 {nr,ar} 密文（正向链已在 selfTest 验证）
//     → 卡侧用 enc=1 喂入密文 nr、解 ar、回加密 at
//     → 读卡器侧解 at
//   另验：错误密钥必失败、加密 parity 公式（filter ^ oddParity）自洽。
bool emuSelfTest() {
    const uint64_t key    = 0xA0A1A2A3A4A5ULL;
    const uint32_t uid    = 0x939be0d5u;
    const uint32_t nt     = 0x12345678u;  // PICC nonce，明文发出
    const uint32_t nr     = 0xDEADBEEFu;  // PCD nonce，加密发出
    const uint32_t arExp  = prngSuccessor(nt, 64);
    const uint32_t atExp  = prngSuccessor(nt, 96);
    bool all = true;

    // 读卡器侧：合成认证帧（复用已验证的正向链）
    uint32_t nrEnc, arEnc, atKs;
    {
        State r;
        crypto1Init(r, key);
        crypto1Word(r, uid ^ nt, 0);             // 收明文 nt 后同步
        nrEnc = nr ^ crypto1Word(r, nr, 0);      // 发加密 nr（喂明文，状态随明文走）
        arEnc = arExp ^ crypto1Word(r, 0, 0);    // 发加密 ar
        atKs  = crypto1Word(r, 0, 0);            // 读卡器解 at 用的 keystream
    }

    // 卡侧：验读卡器 + 回 at（listener 即将实现的方向）
    uint32_t arGot, atEnc;
    {
        State c;
        crypto1Init(c, key);
        crypto1Word(c, nt ^ uid, 0);             // 卡以明文 nt 同步（与读卡器同式）
        crypto1Word(c, nrEnc, 1);                // 收加密 nr：enc=1 喂入 → 状态回到喂明文 nr
        arGot = arEnc ^ crypto1Word(c, 0, 0);    // 解 ar
        atEnc = atExp ^ crypto1Word(c, 0, 0);    // 回加密 at（喂 0，与 Flipper crypto1_encrypt 同）
    }

    const bool okAr = (arGot == arExp);
    Serial.printf("[EMUSELF] 1.ar  got=%08lX exp=%08lX %s\n",
                  (unsigned long)arGot, (unsigned long)arExp, okAr ? "PASS" : "FAIL");
    all &= okAr;

    const bool okAt = ((atEnc ^ atKs) == atExp);
    Serial.printf("[EMUSELF] 2.at  enc=%08lX dec=%08lX exp=%08lX %s\n",
                  (unsigned long)atEnc, (unsigned long)(atEnc ^ atKs),
                  (unsigned long)atExp, okAt ? "PASS" : "FAIL");
    all &= okAt;

    // 错误密钥必须解不出 ar
    bool okBad = false;
    {
        State c;
        crypto1Init(c, 0x112233445566ULL);
        crypto1Word(c, nt ^ uid, 0);
        crypto1Word(c, nrEnc, 1);
        const uint32_t arBad = arEnc ^ crypto1Word(c, 0, 0);
        okBad = (arBad != arExp);
        Serial.printf("[EMUSELF] 3.bad ar=%08lX %s\n", (unsigned long)arBad,
                      okBad ? "PASS(reject)" : "FAIL(accepted)");
    }
    all &= okBad;

    // 加密 parity 自洽：认证后数据帧逐字节 filter ^ oddParity(plain)
    // 读卡器用 encParity ^ filter 还原出明文 parity
    {
        State c, r;
        crypto1Init(c, key);
        crypto1Word(c, nt ^ uid, 0);
        crypto1Word(c, nrEnc, 1);
        crypto1Word(c, 0, 0);                    // 解 ar 后，状态对齐到发 at
        r = c;                                   // 读卡器同步状态
        const uint8_t atB[4] = {
            (uint8_t)(atExp >> 24), (uint8_t)(atExp >> 16),
            (uint8_t)(atExp >> 8),  (uint8_t)atExp};
        bool okPar = true;
        for (int i = 0; i < 4 && okPar; ++i) {
            uint8_t ksC = 0, ksR = 0;
            for (int b = 0; b < 8; ++b) {
                ksC |= (uint8_t)crypto1Bit(c, 0, 0) << b;  // LSB-first，同 Flipper crypto1_byte
                ksR |= (uint8_t)crypto1Bit(r, 0, 0) << b;
            }
            const uint8_t enc        = atB[i] ^ ksC;
            const uint8_t dec        = enc ^ ksR;
            const uint8_t odd        = (uint8_t)(!__builtin_parity(atB[i]));  // ISO14443A 奇校验
            const uint8_t encParity  = (uint8_t)(filter(c.odd) ^ odd);        // 卡侧发出的加密 parity
            const uint8_t decParity  = (uint8_t)(encParity ^ filter(r.odd));  // 读卡器还原
            if (dec != atB[i] || decParity != odd) okPar = false;
        }
        Serial.printf("[EMUSELF] 4.parity %s\n", okPar ? "PASS" : "FAIL");
        all &= okPar;
    }

    Serial.printf("[EMUSELF] %s\n", all ? "ALL PASS" : "FAILED");
    return all;
}

}  // namespace mfk
