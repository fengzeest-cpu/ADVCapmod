// MIFARE Classic 读写引擎
//
// 只做"读"这一侧：探测、字典破密钥、逐扇区读块、dump 存档、写块。
// 卡模拟（Crypto1 AUTH 应答）是另一套东西，放在后续阶段，不在这里。
//
// 底层直接用 M5Unit-NFC 的 NFCLayerA：
//   mifareClassicAuthenticateA/B(block, key)  → 3-pass 认证，成功后芯片进入加密会话
//   read16(buf, block) / write16(block, buf, 16)  → 加密会话下的块读写
// 认证失败后卡片会退回 IDLE，必须 wakeup + select 才能再试下一把钥匙；
// 这个恢复动作占了字典扫描的绝大部分时间，所以单独封了 reseat()。
#pragma once
#include <stdint.h>

namespace mfc {

constexpr int kMaxSectors = 40;    // Classic 4K 的上限
constexpr int kMaxBlocks  = 256;   // 4K = 256 块
constexpr int kMaxBytes   = 4096;

struct Card {
    bool     present = false;
    uint8_t  typeCode = 0;
    uint16_t atqa = 0;
    uint8_t  sak = 0;
    char     uid[20] = "";
    char     type[26] = "";
    uint8_t  sectors = 0;     // 实际扇区数：5 / 16 / 32 / 40
    uint8_t  blocks = 0;      // 实际块数（含 trailer）
    uint16_t bytes = 0;       // 数据区字节数

    // 每扇区是否已拿到 Key A / Key B（40 位用 uint64 存位图）
    uint64_t haveA = 0;
    uint64_t haveB = 0;
    uint8_t  keyA[kMaxSectors][6] = {};
    uint8_t  keyB[kMaxSectors][6] = {};

    uint8_t  data[kMaxBytes] = {};      // 按块线性排列（块号 × 16）
    uint8_t  blkOk[kMaxBlocks] = {};    // 该块是否成功读到
};

// ── 探测 ──────────────────────────────────────────────────
// 注意：Card 约 4.9KB，绝对不要在任务栈上建局部 Card 拷贝（loopTask 只有 8KB，
// 会 stack canary 溢出重启）。一律走 probe() 无参重载 + card() 引用。
bool probe();                 // 重新选卡并识别，结果写进 card()
bool probe(Card& c);          // 老接口，仅限调用方已有静态/全局 Card 时用
const Card& card();
bool ready();
void reset();                 // 清空当前卡状态

// ── 单块操作 ──────────────────────────────────────────────
bool auth(uint8_t block, const uint8_t key[6], bool useB);
bool readBlock(uint8_t block, uint8_t out[16], const uint8_t key[6], bool useB);
bool writeBlock(uint8_t block, const uint8_t in[16], const uint8_t key[6], bool useB);

// ── 字典 ──────────────────────────────────────────────────
int  dictCount();
int  dictLoadSd();            // 从 /caplab/mfkeys.txt 追加，返回新增条数
int  dictFind(uint8_t block, bool useB, uint8_t out[6], int from = 0);  // 返回命中下标，-1 未命中
int  dictAdd(const uint8_t key[6]);   // 内存字典追加一把（去重）；1=新增 0=已有
                                     // 持久化由调用方写 /caplab/mfkeys.txt

// 密钥注入（Detect Reader 提取的密钥直接进引擎）：
// 写入 card() 的 keyA/keyB 位图，后续 readAll/writeAll/写卡直接可用。
// sector 超范围（>kMaxSectors）返回 false。
bool injectKey(uint8_t sector, bool useB, const uint8_t key[6]);

// ── 破解与读取 ────────────────────────────────────────────
// 进度快照（界面用）。crackAll 跑的时候每试若干把更新一次。
struct Progress {
    uint8_t sector = 0;      // 当前在试的扇区
    uint8_t sectors = 0;
    int     keyIdx = 0;      // 当前字典下标
    int     keys = 0;        // 本段要试到哪
    uint8_t found = 0;       // 已打开扇区数
};
const Progress& progress();

// 先拿 sector 0 试快字典/全字典，命中后用同一把钥匙刷全卡；
// 没命中的扇区再单独扫。tick 每试一把调一次（可为空），用于界面刷新。
int  crackAll(void (*tick)(void*) = nullptr, void* ctx = nullptr);
bool readAll();               // 用已知的 key 把能读的块全读进 data[]

// 把内存里的卡数据写回实体卡（克隆）。块 0（UID）永不写；trailer 仅当
// withTrailers=true 才写（有锁死风险）。返回写入块数，失败 -1。
int  writeAll(bool withTrailers, void (*tick)(void*) = nullptr, void* ctx = nullptr);
int  syncKeys();              // 用已命中 key 试其它扇区，返回新增扇区数

// ── 存档（SD:/caplab/mfc）────────────────────────────────
bool save(const char* name);
int  list(char (*names)[40], int max);
bool load(int idx);
bool del(int idx);
bool exportMfd();             // 另存 <name>.mfd 纯二进制，和 mfoc/nfc-tools 互通

// ── 诊断 ──────────────────────────────────────────────────
void bench(int n);            // 空转 n 次失败认证，报平均耗时
const char* lastError();

// ── 无卡自测（不碰射频，只验存档链路）──────────────────
// fake()   在内存里造一张标准 Classic 1K（16 扇区 / 64 块）：
//          uid=DE:AD:BE:EF，keyA/B 全 FF，块 i 填 B0+i 起的递增字节。
// verify() 按上面的规则校验内存里的数据，返回不匹配的块数（-1 = 块数不对）。
// 用途：没有实体卡时，fake → save → list → load → verify 就能验完
//      存档格式、密钥位图、块数据的写读一致性。
void fake();
int  verify();

}  // namespace mfc
