#pragma once
// ── Flipper MFKey 位切片求解器 · 精简类型定义 ────────────────────
// 移植自 Flipper 官方固件 MFKey 插件（GPL），仅保留 mfkey32 攻击路径。
// v1.9.8-detect

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Crypto1State {
    uint32_t odd, even;
};

typedef uint64_t MfClassicKey;

#define MSB_BUCKET_CAPACITY 768

struct Msb {
    int tail;
    // 24-bit 状态打包进字节（MSB 隐含于桶索引）。CAPACITY*3 + 4 字节对齐余量。
    uint8_t states[MSB_BUCKET_CAPACITY * 3 + 4];
};

typedef enum {
    mfkey32,
    static_nested,
    static_encrypted
} AttackType;

typedef struct {
    AttackType attack;
    MfClassicKey key;
    uint32_t uid;
    uint32_t nt0;
    uint32_t nt1;
    uint32_t uid_xor_nt0;
    uint32_t uid_xor_nt1;
    uint8_t key_idx;
    union {
        // mfkey32
        struct {
            uint32_t p64;      // nt0 的第 64 个后继
            uint32_t p64b;     // nt1 的第 64 个后继
            uint32_t nr0_enc;  // 第一次加密读卡器挑战
            uint32_t ar0_enc;  // 第一次加密读卡器应答
            uint32_t nr1_enc;
            uint32_t ar1_enc;
        };
        // nested / static_encrypted（本移植不使用，保留字段布局）
        struct {
            uint32_t ks1_1_enc;
            uint32_t ks1_2_enc;
            char par_1_str[5];
            char par_2_str[5];
            uint8_t par_1;
            uint8_t par_2;
        };
    };
} MfClassicNonce;

// 精简 ProgramState：仅保留移植代码实际访问的字段
typedef struct {
    int num_candidates;
    MfClassicKey* key_buffer;
    uint8_t* key_idx_buffer;
    size_t key_buffer_size;
    size_t key_buffer_count;
    bool close_thread_please;
} ProgramState;

extern volatile bool g_abort_attack;
extern ProgramState* g_program_state;
extern uint8_t MSB_LIMIT;

// 位切片（32 路并行）验证结构
#define BS_BATCH_SIZE 32

typedef struct {
    uint32_t odd[BS_BATCH_SIZE];
    uint32_t even[BS_BATCH_SIZE];
    int count;
} BsCandidateBatch;

// 镜像跑道缓冲：bit 0-23 镜像到 24-47，避免边界检查
typedef struct {
    uint32_t odd[48];
    uint32_t even[48];
    uint32_t odd_head;
    uint32_t even_head;
} Crypto1BitSlice;

#ifdef __cplusplus
}
#endif
