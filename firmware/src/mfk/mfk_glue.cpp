// ── MFKey 位切片求解器 · glue 层 ────────────────────────────────
// 复刻 Flipper mfkey.c 的 recover() 驱动：内存块分配（含减半降级）、
// oks/eks 拆分、16 个 MSB 轮次驱动；mfkey32 的 in=0（nt_xor_uid=0）。
// v1.9.8-detect

#include <stdlib.h>
#include <string.h>
#include <Arduino.h>
#include <M5Cardputer.h>

#include "../cfg.h"    // 配色统一：求解进度屏的 TFT_* 换成 cfg 暖色常量
#include "mfk_types.h"
#include "crypto1_port.h"
#include "mfk_attack.h"
#include "mfk_recovery.h"
#include "mfk_state_expansion.h"
#include "mfk_batch_prelude.h"
#include "mfk_bs_verify.h"
#include "../mfkey32.h"

// ── 全局定义（attack/recovery 里以 extern 引用）─────────────────
uint8_t MSB_LIMIT = 16;

int sync_state(ProgramState* program_state) {
    return (program_state && program_state->close_thread_please) ? 1 : 0;
}

// mfkey32 路径不会触发 key 缓冲（仅 static_encrypted 用），桩化
void flush_key_buffer(ProgramState*) {}

namespace {

bool allocate_blocks(const size_t* sizes, int num, void** out) {
    for(int i = 0; i < num; i++) {
        out[i] = malloc(sizes[i]);
        if(!out[i]) {
            for(int j = 0; j < i; j++) free(out[j]);
            return false;
        }
    }
    return true;
}

// Flipper recover() 的 mfkey32 版本；tag 为进度前缀（屏幕+串口实时反馈）
bool recoverFlipper(MfClassicNonce* n, int ks2, unsigned int in, const char* tag) {
    // Packed 24-bit Msb: 16 桶 × 2312B = 36992；states_buffer 1024×4B = 4096
    static const size_t block_sizes[] = {36992, 36992, 5120, 5120, 4096};
    // 减半：8 桶 × 2312B = 18496（MSB_LIMIT=8，速度减半）
    static const size_t reduced_block_sizes[] = {18496, 18496, 5120, 5120, 4096};

    ProgramState program_state = {};
    g_program_state = &program_state;
    g_abort_attack = false;
    MSB_LIMIT = 16;

    void* bp[5];
    if(!allocate_blocks(block_sizes, 5, bp)) {
        MSB_LIMIT = 8;
        if(!allocate_blocks(reduced_block_sizes, 5, bp)) {
            g_program_state = nullptr;
            return false;  // 内存不足（<70KB 连续可用）
        }
    }

    struct Msb* odd_msbs = (struct Msb*)bp[0];
    struct Msb* even_msbs = (struct Msb*)bp[1];
    unsigned int* temp_states_odd = (unsigned int*)bp[2];
    unsigned int* temp_states_even = (unsigned int*)bp[3];
    unsigned int* states_buffer = (unsigned int*)bp[4];

    // keystream 按 BEBIT 奇偶位拆分
    int oks = 0, eks = 0;
    for(int i = 31; i >= 0; i -= 2) oks = oks << 1 | BEBIT(ks2, i);
    for(int i = 30; i >= 0; i -= 2) eks = eks << 1 | BEBIT(ks2, i);

    bool found = false;
    const int numBuckets = (256 / MSB_LIMIT);
    auto progress = [&](int msb) {
        Serial.printf("[SOLVE] %s bucket %d/%d\n", tag, msb + 1, numBuckets);
        auto& D = M5Cardputer.Display;
        D.fillRect(0, 0, D.width(), 40, cfg::BG);
        D.setTextSize(2);
        D.setTextColor(cfg::ACCENT, cfg::BG);
        D.setCursor(4, 4);
        D.printf("MFKey %s", tag);
        D.setCursor(4, 24);
        D.printf("bucket %d/%d", msb + 1, numBuckets);
        D.setTextSize(1);
    };
    for(int msb = 0; msb <= ((256 / MSB_LIMIT) - 1); msb++) {
        progress(msb);
        if(calculate_msb_tables_optimized(
               oks, eks, msb, n, states_buffer, odd_msbs, even_msbs,
               temp_states_odd, temp_states_even, in, &program_state)) {
            found = true;  // n->key 已由 bs_extract_key 写入
            break;
        }
    }
    M5Cardputer.Display.fillRect(0, 0, M5Cardputer.Display.width(), 40, cfg::BG);

    for(int i = 0; i < 5; i++) free(bp[i]);
    g_program_state = nullptr;
    return found;
}

}  // namespace

namespace mfk {

// Flipper 位切片求解器入口；tag 为进度前缀
bool solveFlipper(const Params& p, uint64_t& outKey, const char* tag) {
    MfClassicNonce n;
    memset(&n, 0, sizeof(n));
    n.attack = mfkey32;
    n.uid = p.cuid;
    n.nt0 = p.nt0;
    n.nt1 = p.nt1;
    n.uid_xor_nt0 = p.cuid ^ p.nt0;
    n.uid_xor_nt1 = p.cuid ^ p.nt1;
    n.nr0_enc = p.nr0;
    n.ar0_enc = p.ar0;
    n.nr1_enc = p.nr1;
    n.ar1_enc = p.ar1;
    n.p64 = prng_successor(p.nt0, 64);
    n.p64b = prng_successor(p.nt1, 64);

    // Flipper: ks_enc = ar0_enc ^ p64, nt_xor_uid = 0（mfkey32）
    const int ks_enc = (int)(n.ar0_enc ^ n.p64);
    if(recoverFlipper(&n, ks_enc, 0, tag)) {
        outKey = n.key;
        return true;
    }
    return false;
}

}  // namespace mfk
