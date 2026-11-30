// CPU 卡读取（ISO 14443-4 + APDU）实现
//
// 读的都是未认证通道本来就会广播的公开字段（Select PPSE → 应用列表 →
// GPO/READ RECORD 里的 Track2 掩码、有效期；GET DATA 的电子现金余额），
// 和手机 NFC 银行卡查询 App 同一原理。拿不到密钥、做不了交易。
//
// 身份证不在范围：二代证是 ISO14443B + 国密 SM1 + 公安部 SAM 密钥体系，
// 内容在任何民间设备上都读不出来，这是密码学保证，不是固件问题。
//
// 实现注意：
//   - make_apdu 的 le=0 表示不带 Le 字节（case3），要"返回所有数据"传 256
//     （Le 编码为 0x00，语义是 256）。
//   - 库的 IsoDEP::transceiveAPDU 自动处理 I-block 链接、R-block 和
//     61xx/6Cxx，这里只管拼命令、解析 TLV。
//   - 全程无 malloc 大块：std::vector 响应最大 ~560B，且都在 loopTask 调用。
#include "cpu_card.h"
#include "nfc_reader.h"

#include <M5UnitUnifiedNFC.h>
#include "nfc/apdu/apdu.hpp"       // make_apdu_*（统一头不含）
#include <vector>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

namespace cpu {

static char s_err[48] = "";
static char s_diag[400] = "";   // 诊断轨迹：每步的 SW / 响应前缀，定位失败层次
const char* lastError() { return s_err; }
const char* diag() { return s_diag; }
static void setErr(const char* e) { snprintf(s_err, sizeof(s_err), "%s", e); }
static void diagAdd(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char b[96];
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    const int n = strlen(s_diag);
    snprintf(s_diag + n, sizeof(s_diag) - n, "%s%s", n ? " | " : "", b);
}

// ── 小工具 ───────────────────────────────────────────────
static int hex2bin(const char* h, uint8_t* out, int cap) {
    int n = 0;
    while (h[0] && h[1] && n < cap) {
        char b[3] = {h[0], h[1], 0};
        out[n++] = (uint8_t)strtoul(b, nullptr, 16);
        h += 2;
    }
    return n;
}

static void bin2hex(const uint8_t* p, int n, char* out, unsigned cap) {
    unsigned o = 0;
    for (int i = 0; i < n && o + 2 < cap; i++) {
        snprintf(out + o, cap - o, "%02X", p[i]);
        o += 2;
    }
    out[o] = 0;
}

// 在一段 TLV 数据的顶层找指定 tag（EMV tag 最长 2 字节）。找到返回 value 指针。
static const uint8_t* findTag(const uint8_t* p, int len, uint32_t tag, int* vlen) {
    *vlen = 0;
    if (!p || len < 2) return nullptr;
    const int want_tl = (tag > 0xFF) ? 2 : 1;
    while (len >= 2) {
        uint32_t t = p[0];
        int cur_tl = 1;
        if ((t & 0x1F) == 0x1F) {              // 双字节 tag
            if (len < 2) break;
            t = (t << 8) | p[1];
            cur_tl = 2;
        }
        const int li = cur_tl;
        if (li >= len) break;
        int l = p[li];
        int lbytes = 1;
        if (l & 0x80) {
            lbytes = (l & 0x7F);
            if (lbytes > 2 || li + lbytes >= len) break;
            l = 0;
            for (int i = 0; i < lbytes; i++) l = (l << 8) | p[li + 1 + i];
        }
        const int vi = li + lbytes;
        if (vi + l > len) break;
        if (t == tag && cur_tl == want_tl) {
            *vlen = l;
            return p + vi;
        }
        p += vi + l;
        len -= vi + l;
    }
    return nullptr;
}

// AID 前缀 → 品牌（EMV 4.3 附录 + 交通联合规范）
static void setBrand(const char* aid, char* out, unsigned cap) {
    static const struct { const char* prefix; const char* name; } kAids[] = {
        {"A000000333", "银联 UnionPay"},
        {"A000000632", "交通联合 T-Union"},
        {"A000000003", "Visa"},
        {"A000000004", "Mastercard"},
        {"A000000065", "JCB"},
        {"A000000277", "AmEx"},
        {"A000000025", "Discover"},
        {"A000000152", "AmEx"},
        {"A000000371", "Interac"},
    };
    for (const auto& e : kAids) {
        if (!strncmp(aid, e.prefix, strlen(e.prefix))) {
            snprintf(out, cap, "%s", e.name);
            return;
        }
    }
    snprintf(out, cap, "CPU 卡");
}

// ── APDU 会话 ────────────────────────────────────────────
static bool apdu(std::vector<uint8_t>& out, const std::vector<uint8_t>& cmd, const char* what) {
    uint8_t rx[560];
    uint16_t rl = sizeof(rx);
    if (!nfc::cpuApdu(rx, &rl, cmd.data(), (uint16_t)cmd.size())) {
        snprintf(s_err, sizeof(s_err), "%s: 无响应", what);
        diagAdd("%s:无响应(%s)", what, nfc::lastError());
        return false;
    }
    if (rl < 2) {
        snprintf(s_err, sizeof(s_err), "%s: 响应过短", what);
        diagAdd("%s:短响应", what);
        return false;
    }
    const uint16_t sw = (uint16_t)((rx[rl - 2] << 8) | rx[rl - 1]);
    if (sw != 0x9000) {                        // 61xx/6Cxx 库已处理完
        snprintf(s_err, sizeof(s_err), "%s: SW=%04X", what, sw);
        diagAdd("%s:SW=%04X", what, sw);
        return false;
    }
    diagAdd("%s:OK %uB", what, (unsigned)(rl - 2));
    out.assign(rx, rx + rl - 2);
    return true;
}

static bool apduLe(std::vector<uint8_t>& out, uint8_t cla, uint8_t ins, uint8_t p1, uint8_t p2,
                   const uint8_t* data, uint16_t dlen, const char* what) {
    auto cmd = m5::nfc::apdu::make_apdu_case4(cla, ins, p1, p2, data, dlen, 256);
    return apdu(out, cmd, what);
}

// Select PPSE → 应用列表。只挑能用的 AID 填进 out.apps。
static bool selectApps(Info& out) {
    std::vector<uint8_t> resp;
    const uint8_t* d = (const uint8_t*)"2PAY.SYS.DDF01";
    if (!apduLe(resp, 0x00, 0xA4, 0x04, 0x00, d, 14, "PPSE")) return false;

    // 诊断：PPSE 成功也记原始响应前缀，方便确认 FCI 结构
    {
        char hx[130];
        const int n = (int)resp.size() < 64 ? (int)resp.size() : 64;
        bin2hex(resp.data(), n, hx, sizeof(hx));
        diagAdd("PPSE-RX(%uB)=%.128s", (unsigned)resp.size(), hx);
    }

    // FCI 模板 6F → 应用模板 61（可多个）。有的卡直接回 61。
    int v6f = 0;
    const uint8_t* body = findTag(resp.data(), (int)resp.size(), 0x6F, &v6f);
    if (!body) { body = resp.data(); v6f = (int)resp.size(); }

    const uint8_t* q = body;
    int qlen = v6f;
    while (q && qlen >= 2 && out.nApps < kMaxApps) {
        int alen = 0;
        const uint8_t* app = findTag(q, qlen, 0x61, &alen);
        if (!app) break;
        int aidLen = 0, labLen = 0;
        const uint8_t* aid = findTag(app, alen, 0x4F, &aidLen);
        const uint8_t* lab = findTag(app, alen, 0x50, &labLen);
        if (aid && aidLen >= 5 && aidLen <= 10) {
            App& a = out.apps[out.nApps];
            bin2hex(aid, aidLen, a.aid, sizeof(a.aid));
            if (lab && labLen) {
                const int n = labLen < 16 ? labLen : 16;
                memcpy(a.label, lab, n);
                a.label[n] = 0;
            }
            out.nApps++;
        }
        qlen -= (int)(app - q) + alen;
        q = app + alen;
    }
    if (out.nApps == 0) diagAdd("FCI无61模板");
    return out.nApps > 0;
}

// 选一个 AID 并深读：GPO → 按 AFL READ RECORD → Track2/PAN/有效期
static void readApp(Info& out, const char* aid) {
    uint8_t aidBin[10];
    const int aidN = hex2bin(aid, aidBin, sizeof(aidBin));

    std::vector<uint8_t> fci;
    if (!apduLe(fci, 0x00, 0xA4, 0x04, 0x00, aidBin, (uint16_t)aidN, "SELECT")) return;
    setBrand(aid, out.brand, sizeof(out.brand));

    // FCI 里可能直接带有效期 5F24
    int el = 0;
    const uint8_t* ex = findTag(fci.data(), (int)fci.size(), 0x5F24, &el);
    if (ex && el == 3) {
        snprintf(out.expiry, sizeof(out.expiry), "%02X/%02X", ex[1], ex[0]);
    }

    // GPO：有 PDOL 就给全 0 数据（不影响读 AFL），没有就 83 00
    int pdolLen = 0;
    findTag(fci.data(), (int)fci.size(), 0x9F38, &pdolLen);
    uint8_t gpoData[66] = {0x83, 0x00};
    uint16_t gpoLen = 2;
    if (pdolLen > 0 && pdolLen <= 62) {
        gpoData[0] = 0x83;
        gpoData[1] = (uint8_t)pdolLen;
        gpoLen = (uint16_t)(pdolLen + 2);
    }
    std::vector<uint8_t> gpo;
    if (!apduLe(gpo, 0x80, 0xA8, 0x00, 0x00, gpoData, gpoLen, "GPO")) return;

    // GPO 响应：tag 77（模板内 94=AFL）或 tag 80（ATC(2B)+AFL）
    const uint8_t* afl = nullptr;
    int aflLen = 0;
    int tl = 0;
    const uint8_t* t77 = findTag(gpo.data(), (int)gpo.size(), 0x77, &tl);
    if (t77) {
        afl = findTag(t77, tl, 0x94, &aflLen);
    } else {
        const uint8_t* t80 = findTag(gpo.data(), (int)gpo.size(), 0x80, &tl);
        if (t80 && tl > 2) { afl = t80 + 2; aflLen = tl - 2; }
    }

    // 按 AFL 读记录，找 57 (Track2) / 5A (PAN)
    bool gotPan = false;
    for (int a = 0; afl && a + 3 <= aflLen && !gotPan; a += 3) {
        const uint8_t sfi = (afl[a] >> 3) & 0x1F;
        for (uint8_t rec = afl[a + 1]; rec <= afl[a + 2] && rec >= 1 && rec <= 16; rec++) {
            auto rr = m5::nfc::apdu::make_apdu_case2(0x00, 0xB2, rec, (uint8_t)((sfi << 3) | 0x04), 256);
            std::vector<uint8_t> r;
            if (!apdu(r, rr, "READ")) break;

            int l2 = 0, lp = 0;
            const uint8_t* t2 = findTag(r.data(), (int)r.size(), 0x57, &l2);
            const uint8_t* panT = findTag(r.data(), (int)r.size(), 0x5A, &lp);

            char digits[40] = {0};
            int dn = 0;
            if (t2 && l2 >= 10) {
                char panHex[40];
                bin2hex(t2, l2 < 20 ? l2 : 20, panHex, sizeof(panHex));
                for (int k = 0; panHex[k] && dn < 39; k++) {
                    const char ch = panHex[k];
                    // Track2 分隔符：'D'（BCD 0xD）或 '='；F 是填充
                    if (ch == 'D' || ch == '=') break;
                    if (ch == 'F') continue;
                    digits[dn++] = ch;
                }
            } else if (panT && lp >= 8) {
                char panHex[30];
                bin2hex(panT, lp < 14 ? lp : 14, panHex, sizeof(panHex));
                for (int k = 0; panHex[k] && dn < 39; k++) digits[dn++] = panHex[k];
            }
            if (dn >= 10) {
                snprintf(out.pan, sizeof(out.pan), "%.6s** **** %.4s", digits, digits + dn - 4);
                gotPan = true;
            }
        }
    }
}

// 全流程
bool read(Info& out) {
    out = Info{};
    s_err[0] = 0;
    s_diag[0] = 0;

    // 1. 扫卡 + RATS
    char uid[21] = {0};
    bool t4 = false;
    if (!nfc::cpuActivate(uid, sizeof(uid), &out.atqa, &out.sak, &t4)) {
        snprintf(out.err, sizeof(out.err), "%s", nfc::lastError());
        return false;
    }
    out.present = true;
    out.t4 = t4;
    diagAdd("uid=%s atqa=%04X sak=%02X t4=%d", uid, out.atqa, out.sak, (int)t4);
    snprintf(out.uid, sizeof(out.uid), "%s", uid);
    if (!t4) {
        setErr("不支持 14443-4 (SAK bit5=0)");
        snprintf(out.err, sizeof(out.err), "%s", s_err);
        diagAdd("非T=4卡");
        return false;
    }

    // 2. PPSE + 应用列表。部分卡第一次交流时序还没稳定，失败就重新激活再试一次。
    for (int tryN = 0; tryN < 2 && !selectApps(out); tryN++) {
        diagAdd("重试%d", tryN + 1);
        nfc::cpuRelease();
        if (!nfc::cpuActivate(uid, sizeof(uid), &out.atqa, &out.sak, &t4)) {
            diagAdd("重激活失败");
            break;
        }
    }
    if (out.nApps == 0) {
        // 卡是 T=4 但 PPSE/应用列表拿不到 —— 大概率不是支付卡
        if (s_err[0]) snprintf(out.err, sizeof(out.err), "无 EMV 应用 (%s)", s_err);
        else          snprintf(out.err, sizeof(out.err), "卡内无支付应用");
        diagAdd("无EMV应用");
        nfc::cpuRelease();
        return true;
    }

    // 3. 深读主应用
    readApp(out, out.apps[0].aid);

    // 4. 电子现金余额：GET DATA 9F79（PBOC/交通联合才有，普通银联贷记卡常返回 6A88）
    {
        const uint8_t gd[] = {0x80, 0xCA, 0x9F, 0x79, 0x00};
        uint8_t rx[64];
        uint16_t rl = sizeof(rx);
        if (nfc::cpuApdu(rx, &rl, gd, sizeof(gd)) && rl >= 6) {
            const uint16_t sw = (uint16_t)((rx[rl - 2] << 8) | rx[rl - 1]);
            if (sw == 0x9000) {
                const uint8_t* v = rx;
                int vn = rl - 2;
                if (vn > 6 && v[0] == 0x9F && v[1] == 0x79) {   // 带 tag 前缀的卡
                    const int l = v[2];
                    v += 3;
                    vn = l < vn - 3 ? l : vn - 3;
                }
                if (vn >= 4) {
                    const uint8_t* m = v + vn - 4;
                    const uint32_t cents = ((uint32_t)m[0] << 24) | ((uint32_t)m[1] << 16) |
                                           ((uint32_t)m[2] << 8) | m[3];
                    snprintf(out.bal, sizeof(out.bal), "%lu.%02lu", (unsigned long)(cents / 100),
                             (unsigned long)(cents % 100));
                    out.hasBal = true;
                }
            }
        }
    }

    nfc::cpuRelease();
    return true;
}

// 调试用：直接发一条 APDU（hex），返回完整响应 hex（含 SW）
bool apduHex(const char* hexCmd, char* out, unsigned outCap) {
    uint8_t cmd[64];
    const int cn = hex2bin(hexCmd, cmd, sizeof(cmd));
    if (cn < 4) { snprintf(out, outCap, "ERR len"); return false; }
    uint8_t rx[560];
    uint16_t rl = sizeof(rx);
    if (!nfc::cpuApdu(rx, &rl, cmd, (uint16_t)cn)) {
        snprintf(out, outCap, "ERR %s", nfc::lastError());
        return false;
    }
    char hx[1121];
    bin2hex(rx, rl, hx, sizeof(hx));
    snprintf(out, outCap, "OK %s", hx);
    return true;
}

}  // namespace cpu
