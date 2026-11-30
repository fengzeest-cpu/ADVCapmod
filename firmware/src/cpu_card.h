// CPU 卡读取（ISO 14443-4 + APDU）：银行卡 / 交通联合公交卡 / PBOC 电子现金
//
// 读的都是未认证通道本来就会广播的公开字段（Select PPSE → 应用列表 →
// GPO/READ RECORD 里的 Track2 掩码、有效期；GET DATA 的电子现金余额），
// 和手机 NFC 银行卡查询 App 同一原理。拿不到密钥、做不了交易。
//
// 身份证不在范围：二代证是 ISO14443B + 国密 SM1 + 公安部 SAM 密钥体系，
// 内容在任何民间设备上都读不出来，这是密码学保证，不是固件问题。
#pragma once
#include <stdint.h>

namespace cpu {

constexpr int kMaxApps = 6;

struct App {
    char aid[21]  = "";   // 最多 10 字节 → 20 个 hex + 0
    char label[17] = "";
};

struct Info {
    bool present = false;
    bool t4 = false;              // SAK bit5：支持 14443-4
    char uid[21]  = "";
    uint16_t atqa = 0;
    uint8_t sak = 0;

    int nApps = 0;
    App apps[kMaxApps] = {};

    char brand[20] = "";          // 由主应用 AID 映射：银联 / Visa / 交通联合...
    char pan[26] = "";            // 掩码卡号 "6222 02** **** 1234"
    char expiry[6] = "";          // "MM/YY"
    bool hasBal = false;
    char bal[20] = "";            // "¥12.34"（电子现金余额，有就填）

    char err[48] = "";
};

// 全流程：扫卡 → RATS → PPSE → 选应用 → GPO → 读记录 → 余额。
// 只读公开字段；卡片不在 / 不支持 14443-4 / 无 EMV 应用都会走 err。
bool read(Info& out);

// 调试：直接发一条 APDU（hex 字符串，偶数长度），返回响应 hex + SW。
bool apduHex(const char* hexCmd, char* out, unsigned outCap);
const char* lastError();

// 最近一次 read() 的诊断轨迹（各步骤的 SW 码与 PPSE 原始响应 hex 前缀）。
// 串口 `cpu` 命令会打印 DIAG 行，用来定位"卡在但没有 EMV 应用"到底是哪层失败。
const char* diag();

}  // namespace cpu
