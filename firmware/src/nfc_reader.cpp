#include "nfc_reader.h"
#include "cfg.h"       // 配色统一：DETECT 屏的 TFT_* 换成 cfg 暖色常量
#include "mfkey32.h"
#include "mfc.h"
#include <string.h>
#include <esp_random.h>
#include <Preferences.h>
#include <M5Cardputer.h>
#include <M5UnitUnified.h>
#include <M5UnitUnifiedNFC.h>
#include <SD.h>
#include "nfc/isoDEP/isoDEP.hpp"   // IsoDEP：CPU 卡 APDU 通道（统一头不含它）
#include <nfc/crypto/mifare_classic_crypto1.hpp>  // Crypto1：Classic 完整模拟（卡侧）
#include <M5Utility.h>
#include <wiring/m5_unit_unified_wiring.hpp>

using m5::nfc::EmulationLayerA;

static m5::unit::UnitUnified   s_units;
static m5::unit::CapCC1101NFC  s_unit{};
static m5::nfc::NFCLayerA      s_layer{s_unit};
static m5::nfc::NFCLayerV      s_layer_v{s_unit};   // ISO15693 标签备份通道
static m5::nfc::NFCLayerB      s_layer_b{s_unit};   // Type B 探测（身份证等）

static bool s_ready = false;
static char s_err[40] = "";
static uint8_t s_idType = 0, s_idRev = 0;
static bool s_idOk = false;

// M5Unit-NFC 错误路径调试钩子（CAPDBG）：库内 extern 引用，必须全局作用域
uint8_t caplab_det_dbg = 1;

namespace nfc {

bool begin() {
    if (s_ready) return true;
    s_err[0] = 0;

    // Cap 的 3.3V 由 CC1101 驱动那边的 POWER_EN 负责，这里只管 SPI
    // SPI 已被 CC1101 初始化过，addSPI 会复用它，不会重复 begin
    if (!m5::unit::wiring::addSPI(s_units, s_unit, 10000000, 1)) {
        strcpy(s_err, "addSPI failed");
        return false;
    }
    if (!s_units.begin()) {
        strcpy(s_err, "unit begin failed");
        return false;
    }

    // begin() 成功只代表没报错，再读一次 IC 型号码才算真的通上了：
    // ST25R3916/7 的 IC_TYPE 固定是 00101(5)，读到别的值说明 SPI 没通。
    s_idOk = s_unit.readICIdentity(s_idType, s_idRev);
    if (s_idOk) s_idOk = (s_idType == 0x05);

    s_ready = true;
    return true;
}

bool ready() { return s_ready; }
const char* lastError() { return s_err; }
uint8_t idType() { return s_idType; }
uint8_t idRev() { return s_idRev; }
bool idOk() { return s_idOk; }

// 芯片只有一套射频前端，模式（A/B/F/V、读卡/模拟）是全局寄存器状态。
// 任何一次模式切换都会 STOP_ALL_ACTIVITIES 并重写一串寄存器，切完要等场重新
// 起振才能发帧。这函数把"现在是 NFC-A 读卡模式"这件事落实到位，
// 读卡前调用，比"假设上一步已经切好了"可靠得多。
static bool ensurePollMode() {
    if (!s_ready) return false;

    const auto c = s_unit.config();
    // emulation=true 说明还停在被动目标模式；mode 不是 A 说明芯片被切去过 15693 之类
    if (!c.emulation && c.mode == m5::nfc::NFC::A) return true;

    s_layer.deactivate();
    s_layer_v.deactivate();

    auto nc = c;
    nc.emulation = false;
    nc.mode = m5::nfc::NFC::A;
    s_unit.config(nc);
    if (!s_unit.configureNFCMode(m5::nfc::NFC::A)) return false;

    // 写完 CMD_STOP_ALL_ACTIVITIES 之后场要重新建立，立刻 detect 会白跑
    m5::utility::delay(12);
    return true;
}

static bool activate(m5::nfc::a::PICC& picc) {
    if (s_layer.detect(picc, 60) && s_layer.identify(picc) && s_layer.reactivate(picc)) return true;

    // detect 只发 REQA (0x26)，按 14443-3 规范唤不醒 HALT 状态的卡。而
    // deactivate() 对 Classic/Type2 都发 HLTA —— 贴着不动的卡第一次读完就
    // 进 HALT，下一轮 REQA 永远扫不到，表现就是"读到一次、几秒后消失、
    // 按 M 提示没卡"。WUPA (0x52) 能唤醒 HALT，这里补一条唤醒 + 完整
    // 防碰撞的路径（select 自动填 UID/SAK/类型/块数），再走一遍
    // identify/reactivate（自带唤醒，兼容任何状态）细分卡型并激活。
    uint16_t atqa = 0;
    if (!s_layer.wakeup(atqa) || !s_layer.select(picc) || !s_layer.identify(picc) ||
        !s_layer.reactivate(picc)) {
        s_layer.deactivate();
        return false;
    }
    return true;
}

static void fill(Card& c, const m5::nfc::a::PICC& picc) {
    c.present = true;
    strncpy(c.uid, picc.uidAsString().c_str(), sizeof(c.uid) - 1);
    strncpy(c.type, picc.typeAsString().c_str(), sizeof(c.type) - 1);
    c.atqa = picc.atqa;
    c.sak = picc.sak;
    c.blocks = picc.blocks;

    // 类型字符串偶尔带很长的后缀，界面上放不下就截断
    if (strlen(c.type) > 22) c.type[22] = 0;
}

// 只扫 NFC-A。克隆等待时每 200ms 调一次，不能顺手去试 ISO15693 ——
// 那要切一次芯片模式再切回来（几次寄存器写 + 等场起振），
// 高频轮询下纯属浪费，还可能让射频状态不稳。
bool scanA(Card& c) {
    c = Card{};
    if (!s_ready) {
        strcpy(s_err, "not ready");
        return false;
    }
    ensurePollMode();

    m5::nfc::a::PICC picc{};
    if (!activate(picc)) return false;

    fill(c, picc);
    c.ndefCapable = picc.supportsNDEF();
    s_layer.deactivate();
    return true;
}

// V 卡的探测没有并进自动轮询。试过两条路都不划算：
//   1) 不切模式直接发 15693 帧 —— 芯片还按 A 的调制发，V 卡根本不应答，
//      还把射频状态弄乱，这是早期"NFC 用着用着就失灵"的一个来源；
//   2) 每次空扫都切到 V 再切回 A —— 要写两遍寄存器、等两次场起振，
//      实测每 5 秒一次仍会让某次扫描卡住 4 秒以上（串口命令直接超时）。
// 本项目实际用的是 NTAG21x / MIFARE（都是 NFC-A），自动 V 探测收益为零、
// 稳定性代价很大，所以只保留轻量的 A 扫描。真要读 15693 卡，走 nfc v。
bool scan(Card& c) { return scanA(c); }

// 读 OPERATION_CONTROL，若 tx_en/rx_en 已置位（A 轮询的场常开）则清掉。
// 库的 nfc_initial_field_on() 开场前会检查 tx_en，已置位直接 return false，
// 而 configure_nfc_b/v() 把它当最后一步 → 模式切换整体"假失败"。
// 只清 tx_en/rx_en，保留 en(0x80) 与场检测位；失败不致命，B/V 配置自身会重试。
static void fieldOff() {
    uint8_t oc{};
    if (s_unit.readOperationControl(oc) &&
        (oc & (m5::unit::st25r3916::regval::tx_en | m5::unit::st25r3916::regval::rx_en))) {
        s_unit.writeOperationControl(oc & ~(m5::unit::st25r3916::regval::tx_en |
                                            m5::unit::st25r3916::regval::rx_en));
        m5::utility::delay(2);
    }
}

bool scanV(Card& c) {
    c = Card{};
    if (!s_ready) {
        strcpy(s_err, "not ready");
        return false;
    }
    // 与 scanB 同理：先停场再配 V，否则 nfc_initial_field_on() 假失败
    fieldOff();
    if (!s_unit.configureNFCMode(m5::nfc::NFC::V)) {
        strcpy(s_err, "NFC-V config failed");
        return false;
    }
    m5::nfc::v::PICC pv{};
    const bool got = s_layer_v.detect(pv, 40);
    s_layer_v.deactivate();
    s_unit.configureNFCMode(m5::nfc::NFC::A);   // 无条件切回
    m5::utility::delay(8);
    if (!got) {
        strcpy(s_err, "no NFC-V tag");
        return false;
    }
    c.present = true;
    strncpy(c.uid, pv.uidAsString().c_str(), sizeof(c.uid) - 1);
    strncpy(c.type, "ISO15693 (NFC-V)", sizeof(c.type) - 1);
    c.blocks = pv.blocks;
    return true;
}

// ── Type B 探测（身份证/社保卡/电子护照等）────────────────
// 只做检测：REQB → ATQB，然后立刻切回 NFC-A 模式。不做读写、不做破解。
//
// 二代居民身份证指纹：多份公开抓包一致显示其 ATQB 的 Application Data
// 高 3 字节为 D1 03 86（如 12B 原始响应 `50 00 00 00 00 D1 03 86 0C 00 80 80`，
// 尾 2 字节为 CRC_B）。身份证内容是国密 SM1 + 公安部 SAM 密钥体系，
// 任何民间设备（含手机 NFC）都读不出内容，这里只做"检测 + 提示"。
bool scanB(CardB& out) {
    out = CardB{};
    if (!s_ready) {
        strcpy(s_err, "not ready");
        return false;
    }
    // ── 先关掉 A 轮询留下的射频场，再配 B（原因见 fieldOff）──
    fieldOff();
    if (!s_unit.configureNFCMode(m5::nfc::NFC::B)) {
        strcpy(s_err, "NFC-B config failed");
        Serial.println("[nfc] B probe: config failed");
        recover();   // configure_nfc_b 可能写到一半失败，寄存器已被动过
        return false;
    }
    m5::nfc::b::PICC pb{};
    // 只发一次 WUPB（0x05 唤醒位=1）：对 IDLE 和 HALT 状态的卡都有效，
    // 比 detect 的"REQB 循环 + 命中即 HLTB"更快、对场干扰更小。
    uint8_t atqb[m5::nfc::b::ATQB_LENGTH]{};
    uint16_t alen = sizeof(atqb);
    const bool got = s_layer_b.wakeup(atqb, alen, /*afi=*/0x00, m5::nfc::b::Require::Slot1,
                                      /*timeout_ms=*/60);
    // ── 切回 A：不能用 configureNFCMode(A) ──────────────────
    // configure_nfc_b() 写过一大批 Space-B 寄存器（4 个中断掩码、No-Response
    // 定时器、TX 驱动 0x70、辅助调制 0x10、稳压器 0xD0、场检测阈值、EMD 抑制
    // 等），而 configure_nfc_a() 只还原模式/位率/接收配置 1-4/correlator ——
    // 其余寄存器全留在 B 的值上，A 轮询灵敏度被拉低甚至收不到 RX 中断。
    // 表现就是「探测过一次身份证之后，Classic/NTAG 变得不灵敏、读不出」。
    // 走 recover()（begin 内部 SET_DEFAULT 恢复全部寄存器默认值后重新完整
    // 配置 A），代价几百毫秒，每 6 秒一次完全可接受。
    recover();
    if (!got) {
        strcpy(s_err, "no NFC-B tag");
        return false;
    }
    memcpy(pb.atqb, atqb, sizeof(atqb));

    out.present = true;
    char hx[3 * sizeof(pb.atqb) + 1];
    for (unsigned i = 0, o = 0; i < sizeof(pb.atqb); i++, o += 2)
        snprintf(hx + o, sizeof(hx) - o, "%02X", pb.atqb[i]);
    snprintf(out.atqb, sizeof(out.atqb), "%s", hx);

    // 指纹：Application Data 前 3 字节为 D1 03 86（二代证特征）。
    // 实测身份证 ATQB=00000000 D1 03 86 07 00 80 —— D1 就在 AppData[0]，
    // 不能按早期抓包注释假设前面还有一个前置字节。
    out.idCard = pb.application[0] == 0xD1 && pb.application[1] == 0x03 && pb.application[2] == 0x86;
    Serial.printf("[nfc] Type B found: ATQB=%s%s\n", out.atqb, out.idCard ? "  << ID card" : "");

    const auto pupi = pb.pupiAsString();
    snprintf(out.pupi, sizeof(out.pupi), "%s", pupi.c_str());
    return true;
}

bool readNdef(Card& c) {
    if (!s_ready) return false;
    m5::nfc::a::PICC picc{};
    if (!activate(picc)) return false;

    c.ndefTried = true;
    c.ndef[0] = 0;
    c.ndefCapable = picc.supportsNDEF();

    if (c.ndefCapable) {
        bool valid = false;
        if (s_layer.ndefIsValidFormat(valid) && valid) {
            m5::nfc::ndef::TLV msg{};
            if (s_layer.ndefRead(msg) && msg.isMessageTLV()) {
                size_t used = 0;
                for (auto&& rec : msg.records()) {
                    std::string payload = rec.payloadAsString();
                    const char* tp = rec.type();
                    int w = snprintf(c.ndef + used, sizeof(c.ndef) - used, "%s%s:%s",
                                     used ? " | " : "", tp ? tp : "?", payload.c_str());
                    if (w <= 0 || (size_t)w >= sizeof(c.ndef) - used) break;
                    used += (size_t)w;
                }
                if (!used) strcpy(c.ndef, "(empty)");
            } else {
                strcpy(c.ndef, "(read failed)");
            }
        } else {
            strcpy(c.ndef, "(not NDEF)");
        }
    } else {
        strcpy(c.ndef, "(no NDEF)");
    }

    s_layer.deactivate();
    return true;
}

// ── 卡模拟 ────────────────────────────────────────────────
// 装成一张 NTAG213（Type 2 Tag），把 NDEF 写在虚拟内存里给读卡器读。
// 芯片侧只需要被动负载调制，不需要自己发载波，所以不需要额外供电。
namespace {

// 状态机是长生命周期的，必须比一帧活得更久，所以放在文件作用域
class EmuLayer : public EmulationLayerA {
public:
    using EmulationLayerA::EmulationLayerA;

    // hits 是"被贴了几次"，由 emuUpdate() 按状态跃迁计数。
    // 别在 receive_callback 里加：手机读一次 NTAG213 要发十几帧
    //（WUPA → SELECT CL1 → SELECT CL2 → RATS → READ×N），逐帧计数会瞬间跳到十几。
    uint16_t hits = 0;
    uint32_t frames = 0;   // 收到的总帧数，只给串口调试看

    State receive_callback(const uint8_t* rx, const uint32_t rx_len) override {
        ++frames;
        return EmulationLayerA::receive_callback(rx, rx_len);
    }
};

EmuLayer s_emu{s_unit};

// 上一次观测到的底层状态，用来识别"读卡器来了 / 走了"
static EmulationLayerA::State s_lastState = EmulationLayerA::State::Off;

// 模拟用的页内存，按最大的 NTAG216 留（231 页 × 4 = 924）。
// 只是内存，不占 flash：RAM 也就是多 744 字节。
uint8_t s_mem[924]{};
uint8_t s_emuType = 0;          // m5::nfc::a::Type 的底层值
uint16_t s_memLen = 180;        // 实际有效的字节数，随类型变

// NTAG 的 UID 首字节 0x04 是 NXP 厂商码。
// 缓冲开到 10 字节：克隆时真卡可能是 4/7/10 字节 UID，长度跟着 s_uidLen 走。
uint8_t s_uid[10] = {0x04, 0xA2, 0x31, 0x5C, 0x7E, 0x19, 0x88};
uint8_t s_uidLen = 7;
char s_uidText[24] = "";

char s_content[48] = "https://m5stack.com";
bool s_running = false;
uint32_t s_session = 0;   // 每次 emuStart() 自增，主循环用它判断"新一轮模拟"

// 预设内容，N 键轮换
constexpr const char* PRESETS[] = {
    "https://m5stack.com",
    "https://bmorcelli.github.io/Launcher/",
    "ADVCapmod Cardputer ADV",
};
constexpr uint8_t PRESET_N = sizeof(PRESETS) / sizeof(PRESETS[0]);
uint8_t s_presetIdx = 0;

}  // namespace

// 芯片级重初始化。读卡器"用着用着就不灵了、重启才好"这种情况，
// 十有八九是 ST25R3916 卡在了发不出去的中间态（残留 RF/收发使能、
// 振荡器没起振），寄存器里看不出异常，但帧就是发不出去。
// unit.begin() 内部会 STOP_ALL_ACTIVITIES → SET_DEFAULT → 重新起振，
// 正是需要的动作；它本身是幂等的，重跑安全。
bool recover() {
    if (!s_ready) return begin();
    if (s_running) return false;   // 正在模拟别乱动，会打断场

    s_layer.deactivate();
    s_layer_v.deactivate();

    if (!s_unit.begin()) {
        strcpy(s_err, "chip reinit failed");
        return false;
    }
    m5::utility::delay(10);
    return true;
}

namespace {

const char* urlPrefix(const char* s, uint8_t& code) {
    if (!strncmp(s, "https://", 8)) { code = 0x04; return s + 8; }
    if (!strncmp(s, "http://", 7))  { code = 0x03; return s + 7; }
    if (!strncmp(s, "mailto:", 7))  { code = 0x06; return s + 7; }
    code = 0x00;
    return s;
}

// page 3 的 Capability Container 随容量变，写错了读卡器只会读前 144 字节。
// 数值取 NXP 数据手册的出厂 CC。
static uint8_t ccByteFor(uint8_t typeCode) {
    switch ((m5::nfc::a::Type)typeCode) {
        case m5::nfc::a::Type::NTAG_215: return 0x3E;   // 504 B
        case m5::nfc::a::Type::NTAG_216: return 0x6D;   // 888 B
        case m5::nfc::a::Type::NTAG_212: return 0x1A;   // 208 B
        case m5::nfc::a::Type::NTAG_210:
        case m5::nfc::a::Type::NTAG_210u:
        case m5::nfc::a::Type::MIFARE_Ultralight: return 0x06;   // 48 B
        default: return 0x12;                            // 213 / 203，144 B
    }
}

static void writeHeader() {
    // page 0-1：UID + BCC。4 字节 UID 与 7 字节 UID 的页布局不同，
    // 混着写会让读卡器算校验失败、直接不认这张卡。
    const bool longUid = (s_uidLen == 7 || s_uidLen == 10);

    memcpy(s_mem, s_uid, 3);   // UID0-2 两种情况都在 page 0 的前三字节

    if (longUid) {
        // 7 字节：CT=0x88 标记级联，BCC0 要把它异或进去
        s_mem[3] = (uint8_t)(0x88 ^ s_uid[0] ^ s_uid[1] ^ s_uid[2]);
        memcpy(s_mem + 4, s_uid + 3, 4);                    // page 1 = UID3..6
        s_mem[8] = (uint8_t)(s_uid[3] ^ s_uid[4] ^ s_uid[5] ^ s_uid[6]);   // BCC1
        s_mem[9] = 0x48;                                    // Internal（NXP 出厂值）
    } else {
        // 4 字节：无级联标记，BCC0 只异或 3 字节；page 1 只有 1 字节 UID
        s_mem[3] = (uint8_t)(s_uid[0] ^ s_uid[1] ^ s_uid[2]);
        s_mem[4] = s_uid[3];
        s_mem[5] = s_uid[3];        // BCC1，4 字节 UID 时就是 UID3 本身
        s_mem[6] = 0x48;            // Internal
        // s_mem[7] 是 Lock0
    }
    // Lock 字节保持全 0：真卡可能已经锁死，但我们不需要锁，
    // 未锁状态下读卡器才肯写，也才读得全。

    // page 3：Capability Container
    s_mem[12] = 0xE1;
    s_mem[13] = 0x10;
    s_mem[14] = ccByteFor(s_emuType);
    s_mem[15] = 0x00;
}

void buildMemory() {
    memset(s_mem, 0, sizeof(s_mem));

    const auto t = (m5::nfc::a::Type)s_emuType;
    const uint16_t total = (uint16_t)(m5::nfc::a::get_number_of_blocks(t) * 4);
    s_memLen = total ? total : 180;

    writeHeader();

    // 克隆模式：用户区（page 4 起）原样搬真卡数据，不再生成 NDEF
    if (cloneActive()) {
        const Tag& c = cloneCurrent();
        const uint16_t room = (s_memLen > 16) ? (uint16_t)(s_memLen - 16) : 0;
        uint16_t n = c.userLen < room ? c.userLen : room;
        if (n) memcpy(s_mem + 16, c.user, n);
        return;
    }
    // 下面继续写内置 NDEF

    // page 4 起：NDEF TLV
    uint8_t* tlv = s_mem + 16;
    // 用实际容量而不是缓冲大小：缓冲留到 NTAG216，但内置模式仍是 213
    const uint16_t room = (s_memLen > 17) ? (uint16_t)(s_memLen - 16 - 1) : 0;   // 末尾留一个 Terminator

    uint8_t prefix = 0;
    // 有协议前缀就按 URI 记录写，否则当纯文本
    const bool isUrl = (strstr(s_content, "://") || !strncmp(s_content, "mailto:", 7));
    const char* body = isUrl ? urlPrefix(s_content, prefix) : s_content;

    // 记录头固定 4 字节（D1 01 len type），URL 还要 1 字节前缀 / 文本要 1 字节状态
    const uint16_t overhead = isUrl ? 5 : 5;
    uint16_t bodyLen = (uint16_t)strnlen(body, sizeof(s_content));
    if (bodyLen + overhead + 2 + 1 > room) bodyLen = room - overhead - 2 - 1;

    const uint16_t payloadLen = bodyLen + 1;
    tlv[0] = 0x03;                                // NDEF Message TLV
    tlv[1] = (uint8_t)(payloadLen + 4);           // D1,01,len,type 共 4 字节
    tlv[2] = 0xD1;                                // MB|ME|SR|TNF=well-known
    tlv[3] = 0x01;
    tlv[4] = (uint8_t)payloadLen;
    if (isUrl) {
        tlv[5] = 'U';
        tlv[6] = prefix;
        memcpy(tlv + 7, body, bodyLen);
        tlv[7 + bodyLen] = 0xFE;
    } else {
        tlv[5] = 'T';
        tlv[6] = 0x02;                            // UTF-8、语言码长度 0
        memcpy(tlv + 7, body, bodyLen);
        tlv[7 + bodyLen] = 0xFE;
    }
}

EmuState mapState() {
    switch (s_emu.state()) {
        case EmulationLayerA::State::Ready:
        case EmulationLayerA::State::Halt:
            return EmuState::Ready;
        case EmulationLayerA::State::Active:
            return EmuState::Active;
        case EmulationLayerA::State::None:
            return EmuState::Error;
        default:
            // Off/Idle 都是"没被任何读卡器抓走"，对用户就是等着
            return EmuState::Waiting;
    }
}

void refreshUidText() {
    char* p = s_uidText;
    size_t left = sizeof(s_uidText);
    const uint8_t n = (s_uidLen == 4 || s_uidLen == 7 || s_uidLen == 10) ? s_uidLen : 7;
    for (uint8_t i = 0; i < n && left > 3; ++i) {
        const int w = snprintf(p, left, i ? ":%02X" : "%02X", s_uid[i]);
        if (w <= 0 || (size_t)w >= left) break;
        p += w;
        left -= (size_t)w;
    }
}

}  // namespace

bool emuStart() {
    if (!s_ready) {
        strcpy(s_err, "not ready");
        return false;
    }
    if (s_running) return true;

    // 读卡层可能还握着芯片，先放掉
    s_layer.deactivate();
    s_layer_v.deactivate();

    // configureEmulationMode() 会检查 cfg.emulation，所以必须先改配置再切
    auto c = s_unit.config();
    c.emulation = true;
    c.mode = m5::nfc::NFC::A;
    s_unit.config(c);

    if (!s_unit.configureEmulationMode(m5::nfc::NFC::A)) {
        strcpy(s_err, "emulation config failed");
        return false;
    }

    // 克隆模式下 UID 和类型都跟着真卡走，不再是写死的 NTAG213
    if (cloneActive()) {
        const Tag& c = cloneCurrent();
        memcpy(s_uid, c.uid, sizeof(s_uid));
        s_uidLen = c.uidLen;
        s_emuType = c.typeCode;
    } else {
        s_emuType = (uint8_t)m5::nfc::a::Type::NTAG_213;
    }

    buildMemory();
    refreshUidText();

    m5::nfc::a::PICC picc{};
    if (!picc.emulate((m5::nfc::a::Type)s_emuType, s_uid, s_uidLen)) {
        strcpy(s_err, "picc setting failed");
        return false;
    }
    if (!s_emu.begin(picc, s_mem, s_memLen)) {
        strcpy(s_err, "emulation begin failed");
        return false;
    }

    // 库默认 10 秒才算"读卡器走了"。缩到 2 秒：手一拿开就回到 Off，
    // 下次贴上来才算新的一次，界面上的 reads 才符合直觉。
    // 正常读取期间每帧都会刷新 _activity_at，不会被这个超时打断。
    s_emu.setExpiredTime(2000);

    s_emu.hits = 0;
    s_emu.frames = 0;
    s_lastState = EmulationLayerA::State::Off;
    s_running = true;
    ++s_session;
    s_err[0] = 0;
    return true;
}

void emuStop() {
    if (!s_running) return;
    s_emu.end();

    // 交还给读卡模式，不然 NFC 扫描页会失效。三件事都要做：
    // 1) 让两个 layer 松手，别让它们以为还握着已激活的卡
    // 2) 写配置 + 重配寄存器（STOP_ALL_ACTIVITIES 会掐断射频）
    // 3) 等场重新起振，否则紧接着的 detect 一定失败
    s_layer.deactivate();
    s_layer_v.deactivate();

    auto c = s_unit.config();
    c.emulation = false;
    c.mode = m5::nfc::NFC::A;
    s_unit.config(c);
    s_unit.configureNFCMode(m5::nfc::NFC::A);
    m5::utility::delay(12);

    s_running = false;
}

void emuUpdate() {
    s_units.update();
    if (!s_running) return;

    s_emu.update();

    // 一次"被贴"= 从"没有场"进到任何活动状态。
    // 手机在同一场里会反复轮询（每秒好几次），但它一直没回到 Off，
    // 所以不会重复计数 —— 这才是用户看到的"读了几次"。
    const auto st = s_emu.state();
    const bool wasOff = (s_lastState == EmulationLayerA::State::Off ||
                         s_lastState == EmulationLayerA::State::None);
    const bool isOff = (st == EmulationLayerA::State::Off || st == EmulationLayerA::State::None);
    if (wasOff && !isOff) ++s_emu.hits;
    s_lastState = st;
}

bool emuRunning() { return s_running; }

// Phase 0 诊断：模拟状态下读芯片关键寄存器，看射频到底开没开
void emuRegDebug() {
    if (!s_ready) { Serial.println("REG nfc not ready"); return; }
    uint8_t oc = 0, pta = 0, ptdef = 0, aux = 0;
    s_unit.readOperationControl(oc);
    s_unit.readPassiveTargetDisplay(pta);
    s_unit.readNFCIP1PassiveTargetDefinition(ptdef);
    s_unit.readAuxiliaryDefinition(aux);
    uint32_t irq = 0;
    s_unit.readInterrupts(irq);
    Serial.printf("REG oc=%02X(pta=%d) pta_state=%u ptdef=%02X aux=%02X irq=%08lX\n",
                  oc, (int)!!(oc & 0x80), pta & 0x0F, ptdef, aux, (unsigned long)irq);
}

EmuState emuState() { return s_running ? mapState() : EmuState::Off; }

const char* emuStateName() {
    switch (emuState()) {
        case EmuState::Waiting: return "waiting for reader";
        case EmuState::Ready:   return "reader found";
        case EmuState::Active:  return "reading";
        case EmuState::Error:   return "chip error";
        default:                return "stopped";
    }
}

uint16_t emuHits() { return s_emu.hits; }
uint32_t emuFrames() { return s_emu.frames; }
uint32_t emuSession() { return s_session; }
const char* emuUidText() {
    // 还没启动过模拟时 s_uidText 是空的，界面上会显示一行空白，这里补上
    if (!s_uidText[0]) refreshUidText();
    return s_uidText;
}
const char* emuContentText() { return s_content; }

bool emuSetContent(const char* text) {
    if (!text || !*text) return false;
    strncpy(s_content, text, sizeof(s_content) - 1);
    s_content[sizeof(s_content) - 1] = 0;
    if (s_running) buildMemory();   // 模拟中改内容立即生效
    return true;
}

void emuCycleContent() {
    s_presetIdx = (uint8_t)((s_presetIdx + 1) % PRESET_N);
    emuSetContent(PRESETS[s_presetIdx]);
}

bool emuSetUid(const char* hex) {
    if (!hex) return false;
    uint8_t out[10]{};
    int n = 0;
    for (const char* p = hex; *p && n < 10; ++p) {
        if (*p == ':' || *p == '-' || *p == ' ') continue;
        int hi = -1, lo = -1;
        auto val = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        hi = val(*p);
        if (hi < 0) return false;
        if (!p[1]) return false;
        lo = val(p[1]);
        if (lo < 0) return false;
        out[n++] = (uint8_t)((hi << 4) | lo);
        ++p;
    }
    if (n != 4 && n != 7 && n != 10) return false;
    memset(s_uid, 0, sizeof(s_uid));
    memcpy(s_uid, out, (size_t)n);
    s_uidLen = (uint8_t)n;
    refreshUidText();
    if (s_running) buildMemory();
    return true;
}

void emuRandomUid() {
    // 换 UID 就回到内置的 7 字节形态，别继承上一张克隆卡的 4/10 字节长度
    memset(s_uid, 0, sizeof(s_uid));
    s_uidLen = 7;
    uint32_t r = esp_random();
    s_uid[0] = 0x04;
    for (int i = 1; i < 7; ++i) {
        s_uid[i] = (uint8_t)(r >> ((i - 1) * 4));
    }
    refreshUidText();
    if (s_running) buildMemory();
}

// 回读配置寄存器，证明芯片真的被切成了"被动目标"而不是还在当读卡器。
// 注意 PT_MEM 里的 UID/ATQA 只能在被读卡器选到 Ready 状态后才读得出来，
// 单机没有第二个读卡器时这条路走不通，所以查 Mode Definition。
//
// 顺带记一个读库源码才看懂的坑：configure_emulation_a() 写 PT_DEF=0x5C 时注释
// 写的是 "enable d_106_ac"，而 0x5C 的 bit0 恰恰是 0；goto_off() 更是明确 clear
// 这一位。这不是笔误而是设计：Off/Idle 下由固件软件应答 WUPA，只有进到 Active
// 才置位交给硬件自动应答。所以"bit0=0"是正常态，别当故障去改。
void emuDump() {
    uint8_t ptd = 0, md = 0, ptm = 0;
    const bool okA = s_unit.readNFCIP1PassiveTargetDefinition(ptd);
    const bool okB = s_unit.readModeDefinition(md);
    const bool okC = s_unit.readPassiveTargetModulation(ptm);

    Serial.printf("EMUDUMP running=%d state=%s md=0x%02X ptd=0x%02X ptm=0x%02X hits=%u frames=%lu\n",
                  (int)s_running, emuStateName(), okB ? md : 0, okA ? ptd : 0, okC ? ptm : 0,
                  s_emu.hits, (unsigned long)s_emu.frames);

    // Mode Definition 的 bit7 是 target 位：置位说明在当卡，不是当读卡器
    const bool isTarget = okB && (md & 0x80);
    Serial.printf("  target=%s  d_106_ac_a=%u (%s)\n", isTarget ? "yes (PICC)" : "NO - still reader mode",
                  (unsigned)(ptd & 1),
                  (ptd & 1) ? "hardware auto-answer" : "software answer, normal while waiting");
}

// ── 标签克隆 ─────────────────────────────────────────────
// Type 2 Tag 的存储是扁平页：page 0-3 是 UID/BCC/Lock/CC，page 4 起是用户区。
// 用户区能原样读回来，page 0-3 里的 UID 我们有、BCC 可以算、CC 按类型给标准值，
// 所以拼出来的内存和真卡等价 —— 这不是"仿造内容"，是真的克隆。
//
// 硬边界：MIFARE Classic 的扇区数据要 Crypto1 认证，库没实现，读不出来；
// 而且模拟层 begin() 只接受 NTAG2 与 Ultralight，Classic 连装都装不了。
static Tag  s_clone{};
static bool s_cloneOn = false;
static char s_cloneSum[44] = "";

// ── 卡库 ─────────────────────────────────────────────────
// 一开始只存一张"上次克隆的卡"，用过就知道不够：换一张就得把旧的顶掉。
// 这里做成定长数组 + NVS 逐槽存储，随时能切回去。
static Tag s_lib[kLibMax];
static int s_libCount = 0;
static int s_curIdx = -1;   // 当前模拟的是库里第几张，-1 = 内置 NDEF

static void libSlotKey(char* buf, size_t n, int i) { snprintf(buf, n, "c%d", i); }

int libCount() { return s_libCount; }

const Tag* libGet(int i) {
    if (i < 0 || i >= s_libCount) return nullptr;
    return &s_lib[i];
}

int libCurrent() { return s_curIdx; }

int libIndexOf(const Tag& t) {
    for (int i = 0; i < s_libCount; i++) {
        if (s_lib[i].uidLen == t.uidLen && memcmp(s_lib[i].uid, t.uid, t.uidLen) == 0) return i;
    }
    return -1;
}

int libAdd(const Tag& t) {
    if (!t.valid) return -1;
    const int at = libIndexOf(t);
    if (at >= 0) {          // 同一张卡再读一次：刷新内容，不占新槽
        s_lib[at] = t;
        return at;
    }
    if (s_libCount >= kLibMax) return -1;
    s_lib[s_libCount] = t;
    return s_libCount++;
}

bool libSelect(int i) {
    if (i < 0 || i >= s_libCount) {
        strcpy(s_err, "no such entry");
        return false;
    }
    if (!cloneApply(s_lib[i])) return false;
    s_curIdx = i;
    return true;
}

bool libRemove(int i) {
    if (i < 0 || i >= s_libCount) {
        strcpy(s_err, "no such entry");
        return false;
    }
    for (int k = i; k < s_libCount - 1; k++) s_lib[k] = s_lib[k + 1];
    s_libCount--;
    s_lib[s_libCount] = Tag{};

    // 删的可能就是当前这张，或者排在它前面的
    if (s_curIdx == i) {
        cloneClear();
        s_curIdx = -1;
    } else if (s_curIdx > i) {
        s_curIdx--;
    }
    return true;
}

bool libPersist() {
    Preferences p;
    if (!p.begin("caplab", false)) {
        strcpy(s_err, "nvs open failed");
        return false;
    }
    p.putUChar("cnt", (uint8_t)s_libCount);
    p.putChar("cur", (int8_t)s_curIdx);
    for (int i = 0; i < kLibMax; i++) {
        char k[6];
        libSlotKey(k, sizeof(k), i);
        if (i < s_libCount) {
            p.putBytes(k, &s_lib[i], sizeof(Tag));
        } else {
            p.remove(k);
        }
    }
    // 1.2.x 的单卡键必须清掉。它跟卡库是两套存储，只要还留着，
    // libLoad() 在库为空时就会把它当"没迁移过"再读回来 —— 这就是
    // 用户删光卡、重启又冒出来的原因。
    p.remove("tag");
    p.end();
    return true;
}

bool libLoad() {
    s_libCount = 0;
    s_curIdx = -1;
    for (int i = 0; i < kLibMax; i++) s_lib[i] = Tag{};

    Preferences p;
    // 读写模式：迁移完要顺手把这个老键删掉
    if (!p.begin("caplab", false)) return false;

    // "cnt" 存在 = 卡库体系已经生效过（哪怕是被删空的 cnt=0）。
    // 只有从没写过 cnt 的老固件才需要从单卡键迁移 —— 否则一旦删光卡，
    // 重启就会把老 tag 又读回来，用户看到的就是"删掉的卡自己回来了"。
    const bool libInitialized = p.isKey("cnt");

    const uint8_t cnt = p.getUChar("cnt", 0);
    for (int i = 0; i < kLibMax && s_libCount < kLibMax; i++) {
        if (i >= cnt) break;
        char k[6];
        libSlotKey(k, sizeof(k), i);
        if (p.getBytesLength(k) == sizeof(Tag)) {
            Tag t{};
            if (p.getBytes(k, &t, sizeof(Tag)) == sizeof(Tag) && t.valid) s_lib[s_libCount++] = t;
        }
    }

    // 兼容 1.2.1 及以前的单卡存档：只迁一次，迁完就删，避免反复复活
    if (!libInitialized && p.getBytesLength("tag") == sizeof(Tag)) {
        Tag t{};
        if (p.getBytes("tag", &t, sizeof(Tag)) == sizeof(Tag) && t.valid) {
            s_lib[s_libCount++] = t;
            p.putUChar("cnt", (uint8_t)s_libCount);
        }
        p.remove("tag");
    }

    const int8_t cur = p.getChar("cur", s_libCount > 0 ? 0 : -1);
    p.end();

    if (cur >= 0 && cur < s_libCount) s_curIdx = cur;
    else s_curIdx = -1;
    return s_libCount > 0;
}

bool libHasBackup() {
    Preferences p;
    if (!p.begin("caplab_bak", true)) return false;
    const bool has = (p.getBytesLength("one") == sizeof(Tag));
    p.end();
    return has;
}

bool libBackupCurrent() {
    if (s_curIdx < 0 || s_curIdx >= s_libCount) {
        strcpy(s_err, "no card selected");
        return false;
    }
    Preferences p;
    if (!p.begin("caplab_bak", false)) {
        strcpy(s_err, "nvs open failed");
        return false;
    }
    const size_t n = p.putBytes("one", &s_lib[s_curIdx], sizeof(Tag));
    p.end();
    if (n != sizeof(Tag)) {
        strcpy(s_err, "backup write failed");
        return false;
    }
    return true;
}

bool libRestoreBackup() {
    Preferences p;
    if (!p.begin("caplab_bak", true)) {
        strcpy(s_err, "nvs open failed");
        return false;
    }
    Tag t{};
    const bool ok = (p.getBytesLength("one") == sizeof(Tag)) &&
                    (p.getBytes("one", &t, sizeof(Tag)) == sizeof(Tag)) && t.valid;
    p.end();
    if (!ok) {
        strcpy(s_err, "no backup");
        return false;
    }
    const int at = libAdd(t);
    if (at < 0) {
        strcpy(s_err, "library full");
        return false;
    }
    s_curIdx = at;
    if (!libPersist()) {
        strcpy(s_err, "nvs write failed");
        return false;
    }
    return cloneApply(t);
}

const char* tagTypeName(uint8_t typeCode) {
    static char buf[26] = "?";
    m5::nfc::a::PICC p{};
    p.type = (m5::nfc::a::Type)typeCode;
    p.size = 7;   // 库里按 size 非 0 才查名字表，不设会一律返回 Unknown
    const std::string s = p.typeAsString();
    snprintf(buf, sizeof(buf), "%s", s.empty() ? "unknown" : s.c_str());
    return buf;
}

uint8_t typeCodeNTAG213() { return (uint8_t)m5::nfc::a::Type::NTAG_213; }

bool supported(const Tag& t) {
    const auto ty = (m5::nfc::a::Type)t.typeCode;
    return m5::nfc::a::is_ntag2(ty) || ty == m5::nfc::a::Type::MIFARE_Ultralight ||
           ty == m5::nfc::a::Type::MIFARE_Ultralight_EV1_1 || ty == m5::nfc::a::Type::MIFARE_Ultralight_EV1_2;
}

// 已经 activate 成功，把这张卡整片抄进 Tag。成功失败都会 deactivate。
static bool copyActiveTag(Tag& t, const m5::nfc::a::PICC& picc) {
    const auto ty = picc.type;
    t.typeCode = (uint8_t)ty;
    t.uidLen = picc.size;
    memcpy(t.uid, picc.uid, picc.size > sizeof(t.uid) ? sizeof(t.uid) : picc.size);
    t.atqa = picc.atqa;
    t.sak = picc.sak;

    if (!supported(t)) {
        s_layer.deactivate();
        // 单独给 Classic 一句人话，不然用户以为固件坏了
        strcpy(s_err, m5::nfc::a::is_mifare(ty) ? "MIFARE Classic not clonable" : "type not supported");
        return false;
    }

    uint16_t area = picc.userAreaSize();
    if (area > sizeof(t.user)) area = sizeof(t.user);
    uint16_t len = area;
    const uint8_t first = (uint8_t)m5::nfc::a::get_first_user_block(ty);
    const bool ok = s_layer.read(t.user, len, first);
    s_layer.deactivate();

    if (!ok || !len) {
        strcpy(s_err, "read failed");
        return false;
    }

    t.userLen = len;
    t.valid = true;

    bool nd = false;
    if (len > 2) s_layer.ndefIsValidFormat(nd);   // 复用接口，失败不影响克隆
    (void)nd;

    snprintf(s_cloneSum, sizeof(s_cloneSum), "%s %uB", tagTypeName(t.typeCode), (unsigned)t.userLen);
    return true;
}

// 单次尝试：一次握手完成「选卡 + 读全片」。失败立即返回，不重试不延时。
//
// 以前 UI 的收录流程是 scanA() 先 activate 一次再 deactivate，然后 cloneRead()
// 又重新 activate 最多 6 次 —— 等于要求同一张卡连续握手成功两次。场重新起振、
// 手稍微一抖、卡片位置略偏，第二次就全落空，于是「明明贴着卡却报 no card」。
// 现在把检测和读取合成一步，UI 每 180ms 调一次，扫到就能收。
bool clonePoll(Tag& t) {
    t = Tag{};
    s_cloneSum[0] = 0;
    s_err[0] = 0;
    if (!s_ready) { strcpy(s_err, "not ready"); return false; }
    if (s_running) { strcpy(s_err, "stop emulation first"); return false; }

    ensurePollMode();
    m5::nfc::a::PICC picc{};
    if (!activate(picc)) {
        s_layer.deactivate();
        return false;          // 没卡是常态，不算错误，UI 会继续等
    }
    return copyActiveTag(t, picc);
}

// 串口 clone 命令用：一次不成再给几轮机会。UI 不走这里。
bool cloneRead(Tag& t) {
    t = Tag{};
    s_cloneSum[0] = 0;
    if (!s_ready) { strcpy(s_err, "not ready"); return false; }
    if (s_running) { strcpy(s_err, "stop emulation first"); return false; }

    for (int i = 0; i < 6; i++) {
        if (clonePoll(t)) return true;
        // 卡在但读不了（Classic / 不支持 / 读失败）是硬错误，重试也没用
        if (strstr(s_err, "not supported") || strstr(s_err, "not clonable") ||
            strstr(s_err, "read failed")) return false;
        if (i && i % 3 == 0) ensurePollMode();
        m5::utility::delay(60);
    }
    strcpy(s_err, "no card");
    return false;
}

bool cloneApply(const Tag& t) {
    if (!t.valid) return false;
    if (!supported(t)) {
        strcpy(s_err, "type not supported");
        return false;
    }
    s_clone = t;
    s_cloneOn = true;

    // 立刻同步到当前 UID / 类型，界面下一帧就能反映
    memset(s_uid, 0, sizeof(s_uid));
    memcpy(s_uid, t.uid, t.uidLen > sizeof(s_uid) ? sizeof(s_uid) : t.uidLen);
    s_uidLen = t.uidLen;
    s_emuType = t.typeCode;
    refreshUidText();
    snprintf(s_cloneSum, sizeof(s_cloneSum), "%s %uB", tagTypeName(t.typeCode), (unsigned)t.userLen);
    return true;
}

void cloneClear() {
    s_cloneOn = false;
    s_cloneSum[0] = 0;
}

bool cloneActive() { return s_cloneOn && s_clone.valid; }
const Tag& cloneCurrent() { return s_clone; }
const char* cloneSummary() { return s_cloneSum; }

bool cloneSave() {
    if (!s_clone.valid) {
        strcpy(s_err, "nothing to save");
        return false;
    }
    const int at = libAdd(s_clone);
    if (at < 0) {
        strcpy(s_err, "library full");
        return false;
    }
    s_curIdx = at;
    if (!libPersist()) {
        strcpy(s_err, "nvs write failed");
        return false;
    }
    return true;
}

bool cloneLoad() {
    if (s_libCount == 0) {
        strcpy(s_err, "no saved tag");
        return false;
    }
    if (s_curIdx < 0 || s_curIdx >= s_libCount) s_curIdx = 0;
    if (!cloneApply(s_lib[s_curIdx])) return false;
    libPersist();   // 记住这次的选择，下次开机还回到这张
    return true;
}

bool cloneStored() { return s_libCount > 0; }

// 关掉克隆模式但不删存档：下次 `clone load` 还能拿回来。
void cloneDisable() {
    cloneClear();
    s_curIdx = -1;

    // UID 和类型也得一起复位。否则退回内置 NDEF 后，UID 还挂着真卡那个，
    // 会造出一张"真卡 UID + 内置内容"的怪卡，两种模式都不对。
    static const uint8_t kDefaultUid[7] = {0x04, 0xA2, 0x31, 0x5C, 0x7E, 0x19, 0x88};
    memset(s_uid, 0, sizeof(s_uid));
    memcpy(s_uid, kDefaultUid, sizeof(kDefaultUid));
    s_uidLen = 7;
    s_emuType = (uint8_t)m5::nfc::a::Type::NTAG_213;
    refreshUidText();
    buildMemory();

    libPersist();   // cur = -1，开机不会自作聪明恢复
}

// 开机恢复：拔插 USB / 按 RESET 都会重启，克隆卡不该因此丢掉。
// libLoad 会把整个库读进来，cur >= 0 才重新套用上次那张。
bool cloneRestore() {
    libLoad();
    if (s_curIdx < 0 || s_curIdx >= s_libCount) return false;
    return cloneApply(s_lib[s_curIdx]);
}

// 没有第二张真卡时，唯一能把"克隆通路"验到底的办法：
// 先用内置 NDEF 生成一份已知正确的用户区，把它当成"刚从真卡读回来的数据"，
// 再走 apply → buildMemory，逐字节比对。这样读卡那一段之外的链路全被覆盖。
bool cloneSelfTest() {
    if (s_running) emuStop();

    // 自检会往 NVS 写合成卡，结束后必须原样还原，
    // 否则用户辛苦克隆的真卡会被一张 04:DE:AD:... 的假卡顶掉。
    // 现在存的是整个卡库，备份就是内存快照（8×912 B 太大，别放栈上）。
    static Tag libBackup[kLibMax];
    const int cntBackup = s_libCount;
    const int curBackup = s_curIdx;
    for (int i = 0; i < kLibMax; i++) libBackup[i] = s_lib[i];

    const bool prevOn = s_cloneOn;
    const Tag prevClone = s_clone;
    const bool hadBackup = (cntBackup > 0);

    // 自检还会动 UID / 类型 / NDEF 内容，这几个都是全局状态。
    // 只还原卡库的话，跑完自检"内置卡"会变成 04:DE:AD:... 的合成卡。
    uint8_t uidBackup[10], uidLenBackup = s_uidLen, typeBackup = s_emuType;
    char contentBackup[48];
    memcpy(uidBackup, s_uid, sizeof(s_uid));
    memcpy(contentBackup, s_content, sizeof(s_content));

    const uint8_t fakeUid[7] = {0x04, 0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02};
    const char* fakeUrl = "https://example.com/clone";

    // 1) 造"真卡"：用现成的 NDEF 生成器产出一份标准 NTAG213 内存
    cloneClear();
    s_emuType = (uint8_t)m5::nfc::a::Type::NTAG_213;
    s_uidLen = 7;
    memcpy(s_uid, fakeUid, 7);
    emuSetContent(fakeUrl);
    buildMemory();

    Tag t{};
    t.valid = true;
    t.typeCode = (uint8_t)m5::nfc::a::Type::NTAG_213;
    t.uidLen = 7;
    memcpy(t.uid, fakeUid, 7);
    t.atqa = 0x0044;
    t.sak = 0x00;
    t.userLen = 144;
    memcpy(t.user, s_mem + 16, t.userLen);

    // 2) 走克隆：应用 → 重新拼内存 → 跟"读到的数据"比
    const bool applied = cloneApply(t);
    buildMemory();
    const bool same = (memcmp(s_mem + 16, t.user, t.userLen) == 0);

    // 3) NVS 往返：存完再读出来，字段必须一致（现在落到卡库的第 cur 槽）
    const bool saved = cloneSave();
    Tag back{};
    bool nvsOk = false;
    {
        Preferences p;
        if (p.begin("caplab", true)) {
            char k[6];
            libSlotKey(k, sizeof(k), s_curIdx);
            if (p.getBytesLength(k) == sizeof(Tag)) {
                nvsOk = (p.getBytes(k, &back, sizeof(Tag)) == sizeof(Tag)) &&
                        back.valid && back.typeCode == t.typeCode && back.uidLen == t.uidLen &&
                        back.userLen == t.userLen && memcmp(back.uid, t.uid, t.uidLen) == 0 &&
                        memcmp(back.user, t.user, t.userLen) == 0;
            }
            p.end();
        }
    }

    // 4) 起模拟，看芯片真的进了被动目标模式
    const bool started = emuStart();

    Serial.printf("[clone-test] apply=%d bytes_match=%d save=%d nvs_roundtrip=%d emu_start=%d\n",
                  (int)applied, (int)same, (int)saved, (int)nvsOk, (int)started);
    Serial.printf("[clone-test] type=%s uid=%s userlen=%u\n", tagTypeName(t.typeCode), emuUidText(),
                  (unsigned)t.userLen);
    emuDump();

    // 还原现场：停掉合成卡的模拟，把卡库和内存都恢复成自检之前的样子
    if (s_running) emuStop();
    s_libCount = cntBackup;
    s_curIdx = curBackup;
    for (int i = 0; i < kLibMax; i++) s_lib[i] = libBackup[i];
    libPersist();

    s_clone = prevClone;
    s_cloneOn = prevOn;

    // 先把自检动过的全局参数无条件还原，再决定要不要套回原来的克隆卡
    memcpy(s_uid, uidBackup, sizeof(s_uid));
    s_uidLen = uidLenBackup;
    s_emuType = typeBackup;
    memcpy(s_content, contentBackup, sizeof(s_content));
    s_cloneSum[0] = 0;

    if (prevOn && prevClone.valid) {
        memcpy(s_uid, prevClone.uid, sizeof(s_uid));
        s_uidLen = prevClone.uidLen;
        s_emuType = prevClone.typeCode;
        snprintf(s_cloneSum, sizeof(s_cloneSum), "%s %uB", tagTypeName(prevClone.typeCode),
                 (unsigned)prevClone.userLen);
    }
    refreshUidText();
    buildMemory();
    Serial.printf("[clone-test] restored=%d lib=%d cur=%d type=%s\n", (int)hadBackup, s_libCount,
                  s_curIdx, (hadBackup && prevOn) ? tagTypeName(prevClone.typeCode) : "builtin");

    // 通过的条件：四步全绿 + 用户区逐字节一致
    return applied && same && saved && nvsOk && started;
}

// ── MIFARE Classic 原子操作 ──────────────────────────────
// 认证成功时 ST25R3916 会自己进入加密会话（unit 里的 _encrypted），
// 之后 read16/write 都不用再带 key。认证失败则卡退回 IDLE，
// 必须 wakeup + select 才能试下一把 —— 这个动作是字典扫描的主要开销。
static m5::nfc::a::PICC s_mfcPicc{};
static bool s_mfcValid = false;

bool mfcSelect() {
    s_mfcValid = false;
    if (!s_ready) {
        strcpy(s_err, "not ready");
        return false;
    }
    ensurePollMode();

    m5::nfc::a::PICC p{};
    if (!s_layer.detect(p, 80)) {
        // scanA 结尾的 deactivate 已把卡 HLTA 进 HALT，REQA 唤不醒 ——
        // 用 WUPA + 完整防碰撞补救（同 activate() 的说明）。补救成功后
        // 补一次 deactivate，与 detect 成功后的状态（卡已 HLTA）对齐。
        uint16_t atqa = 0;
        if (!s_layer.wakeup(atqa) || !s_layer.select(p)) {
            strcpy(s_err, "no card");
            return false;
        }
        s_layer.deactivate();
        m5::utility::delay(2);
    }
    if (!s_layer.identify(p)) {
        s_layer.deactivate();
        strcpy(s_err, "identify failed");
        return false;
    }
    // identify 末尾会 HLTA，所以要重新唤醒 + 选中
    if (!s_layer.reactivate(p)) {
        s_layer.deactivate();
        strcpy(s_err, "activate failed");
        return false;
    }
    if (!m5::nfc::a::is_mifare_classic(p.type)) {
        s_layer.deactivate();
        strcpy(s_err, "not classic");
        return false;
    }
    s_mfcPicc  = p;
    s_mfcValid = true;
    return true;
}

bool mfcReseat() {
    if (!s_mfcValid) return false;
    uint16_t atqa{};
    if (!s_layer.wakeup(atqa)) return false;
    return s_layer.select(s_mfcPicc);
}

void mfcRelease() {
    if (s_mfcValid) s_layer.deactivate();
    s_mfcValid = false;
}

// ── CPU 卡（14443-4）APDU 通道 ───────────────────────────
// RATS 由 NFCLayerA::activate(force_rats) 发；帧大小按卡 ATS 里的 FSCI
// 设进 IsoDEP（FSCI 0-7 → FSC 16/24/32/40/64/96/128/256 字节），否则
// 用大块发命令会让 FSC 小的卡失联。之后 IsoDEP 负责 I-block 链接 /
// R-block / 61xx GET RESPONSE，我们只管往里塞 APDU。
static m5::nfc::isodep::IsoDEP s_cpuIso{s_layer};
static bool s_cpuActive = false;

static uint16_t fscOfFsci(uint8_t fsci) {
    switch (fsci) {
        case 0: return 16;
        case 1: return 24;
        case 2: return 32;
        case 3: return 40;
        case 4: return 64;
        case 5: return 96;
        case 6: return 128;
        default: return 256;
    }
}

bool cpuActivate(char* uid, unsigned uidLen, uint16_t* atqa, uint8_t* sak, bool* t4) {
    s_cpuActive = false;
    if (!s_ready) {
        strcpy(s_err, "not ready");
        return false;
    }
    ensurePollMode();

    m5::nfc::a::PICC p{};
    if (!s_layer.detect(p, 80)) {
        // 与 activate()/mfcSelect() 同理：上次操作后卡可能处于 HALT，
        // REQA 唤不醒，用 WUPA + 防碰撞补救。注意这里补救成功后**不**
        // deactivate —— 后面紧跟的 identify/reactivate 自带唤醒，能
        // 直接接管（还顺便细分卡型、按 force_rats 发 RATS）。
        uint16_t atqa = 0;
        if (!s_layer.wakeup(atqa) || !s_layer.select(p)) {
            strcpy(s_err, "no card");
            return false;
        }
    }
    if (!s_layer.identify(p)) {
        s_layer.deactivate();
        strcpy(s_err, "identify fail");
        return false;
    }
    if (!s_layer.reactivate(p, /*force_rats=*/true)) {
        s_layer.deactivate();
        strcpy(s_err, "RATS fail (no 14443-4)");
        return false;
    }

    m5::nfc::isodep::config_t c{};
    c.fsc               = fscOfFsci(p.ats.fsci());
    c.pcd_max_frame_tx  = 262;
    c.pcd_max_frame_rx  = 262;
    c.fwt_ms            = 300;      // EMV 卡做内加密时响应可能慢
    c.wtx_max_ms        = 5000;
    c.use_cid           = false;
    c.max_retries       = 2;
    c.rx_crc            = true;
    s_cpuIso.config(c);             // 顺带把块号清零

    if (uid && uidLen) {
        strncpy(uid, p.uidAsString().c_str(), uidLen - 1);
        uid[uidLen - 1] = 0;
    }
    if (atqa) *atqa = p.atqa;
    if (sak) *sak = p.sak;
    if (t4) *t4 = p.isISO14443_4();
    s_cpuActive = true;
    return true;
}

bool cpuApdu(uint8_t* rx, uint16_t* rxLen, const uint8_t* cmd, uint16_t cmdLen) {
    if (!s_cpuActive) {
        strcpy(s_err, "not activated");
        return false;
    }
    return s_cpuIso.transceiveAPDU(rx, *rxLen, cmd, cmdLen);
}

void cpuRelease() {
    if (s_cpuActive) s_layer.deactivate();
    s_cpuActive = false;
}

bool mfcInfo(uint8_t& typeCode, uint16_t& atqa, uint8_t& sak, uint8_t& sectors, uint8_t& blocks,
             char* uid, unsigned uidLen, char* type, unsigned typeLen) {
    if (!s_mfcValid) return false;
    typeCode = (uint8_t)s_mfcPicc.type;
    atqa     = s_mfcPicc.atqa;
    sak      = s_mfcPicc.sak;
    sectors  = (uint8_t)m5::nfc::a::get_number_of_sectors(s_mfcPicc.type);
    blocks   = (uint8_t)m5::nfc::a::get_number_of_blocks(s_mfcPicc.type);
    const auto u = s_mfcPicc.uidAsString();
    const auto t = s_mfcPicc.typeAsString();
    snprintf(uid, uidLen, "%s", u.c_str());
    snprintf(type, typeLen, "%s", t.c_str());
    return true;
}

bool mfcAuthA(uint8_t block, const uint8_t key[6]) {
    if (!s_mfcValid) return false;
    m5::nfc::a::mifare::classic::Key k{};
    memcpy(k.data(), key, 6);
    return s_layer.mifareClassicAuthenticateA(block, k);
}

bool mfcAuthB(uint8_t block, const uint8_t key[6]) {
    if (!s_mfcValid) return false;
    m5::nfc::a::mifare::classic::Key k{};
    memcpy(k.data(), key, 6);
    return s_layer.mifareClassicAuthenticateB(block, k);
}

bool mfcRead(uint8_t block, uint8_t out[16]) { return s_mfcValid && s_layer.read16(out, block); }

// nfcaWriteBlock 是直写 16 字节，不跳过 sector trailer —— mfc 引擎要靠它写 trailer
bool mfcWrite(uint8_t block, const uint8_t in[16]) { return s_mfcValid && s_unit.nfcaWriteBlock(block, in); }

// ── Phase 0：parity 透传可行性验证 ──────────────────────
// Darkside 攻击（读卡器侧提取 Classic 密钥）的数学核心是"每字节的
// 奇偶校验位"。所以可行性只取决于一件事：ST25R3916 卡模拟模式下，
// FIFO 能不能按 9bit/字节（数据 8 位 + parity 1 位）收发原始位流。
//
// 三个实验（手机 NFC Tools 当读卡器）：
//   T1  aset=0            基线：READ 帧应为 bytes=4 bits=0（parity 被硬件剥掉）
//   T2  aset=no_rx_par    若 bytes/bits 变成 N*9bit 打包 → 接收方向可行
//   T3  aset=no_tx_par    手工 9-bit 应答若被手机正常解码 → 发送方向可行
namespace {

using namespace m5::unit::st25r3916;            // I_rxe32 / I_crc32 / I_par32 ...
using m5::unit::st25r3916::command::CMD_CLEAR_FIFO;
using m5::unit::st25r3916::command::CMD_UNMASK_RECEIVE_DATA;
using m5::unit::st25r3916::command::CMD_TRANSMIT_WITHOUT_CRC;

using namespace m5::unit::st25r3916::regval;   // I_rxe32 / I_eof32 / no_rx_par / ...

// 14443-3A 帧格式：LSB first，每字节后跟 1 个 even parity 位。
// 把 8N 位数据 + N 位 parity 打包成连续位流，返回总位数。
uint32_t pack9(const uint8_t* in, uint16_t n, uint8_t* out) {
    memset(out, 0, (n * 9 + 7) / 8);
    uint32_t bp = 0;
    for (uint16_t i = 0; i < n; ++i) {
        uint8_t par = 0;
        for (uint8_t b = 0; b < 8; ++b) {
            const uint8_t v = (in[i] >> b) & 1;
            if (v) out[bp >> 3] |= (1u << (bp & 7));
            par ^= v;
            ++bp;
        }
        if (par) out[bp >> 3] |= (1u << (bp & 7));  // even parity
        ++bp;
    }
    return bp;
}

// 借库的 EmulationLayerA::begin() 做完整寄存器配置（天线调谐、PT memory、
// 自动应答全在里面），然后改 parity 开关，再手动轮询 FIFO。
// 不调 s_emu.update()，状态机不动，芯片停在 SENSE 等读卡器。
uint8_t s_testMem[540]{};   // NTAG213 头 + 40 页数据（前置声明，回调里要用）

class TestEmu : public EmulationLayerA {
public:
    using EmulationLayerA::EmulationLayerA;
    uint8_t  variant{1};
    bool     parSet{false};
    uint32_t frames{0};

    void prepare(uint8_t v) {
        variant = v;
        parSet  = false;
        frames  = 0;
    }

    // 读卡器数据帧钩子：FIFO 尚未清除，bytes/bits 反映本帧原始尺寸。
    // parity 被 HW 剥掉时 READ(4字节帧) = 4B/0bit；带 parity 时 = 4B/4bit（36bit）。
    EmulationLayerA::State receive_callback(const uint8_t* rx, const uint32_t rx_len) override {
        ++frames;
        uint16_t bytes = 0;
        uint8_t  bits  = 0;
        s_unit.readFIFOSize(bytes, bits);
        uint8_t  raw[16]{};
        uint16_t n = 0;
        s_unit.readFIFO(n, raw, sizeof(raw));
        Serial.printf("[T%u] cb#%lu cmd=%02X len=%lu fifo=%uB/%ubit:", variant,
                      (unsigned long)frames, rx[0], (unsigned long)rx_len, bytes, bits);
        for (uint16_t i = 0; i < n && i < 8; ++i) Serial.printf(" %02X", raw[i]);
        Serial.println();

        if (variant == 2) {
            // T2（RX 方向）：翻转已在主循环 Ready 态入口做（见 emuTest 循环），
            // 这里照常应答让手机继续读，观察带 parity 的帧
            return EmulationLayerA::receive_callback(rx, rx_len);
        }

        if (variant == 3 && !parSet) {
            // T3（TX 方向）：关发送 parity 生成，改用手工 9-bit 打包应答
            parSet = true;
            uint8_t aset = 0;
            s_unit.readSettingsISO14443A(aset);
            aset |= no_tx_par;
            s_unit.writeSettingsISO14443A(aset);
            Serial.println("[T3] no_tx_par SET. Manual 9-bit tx");
        }

        if (variant == 3 && rx[0] == 0x30 && rx_len == 2) {
            const uint32_t page = (uint32_t)rx[1] * 4;
            if (page + 16 <= sizeof(s_testMem)) {
                uint8_t resp[18];
                memcpy(resp, s_testMem + page, 16);
                m5::utility::CRC16 crc16(0xC6C6, 0x1021, true, true, 0);
                const auto crc = crc16.range(resp, 16);
                resp[16] = crc & 0xFF;
                resp[17] = (crc >> 8) & 0xFF;
                uint8_t  packed[24];
                const uint32_t tb = pack9(resp, 18, packed);
                s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
                s_unit.writeFIFO(packed, (uint16_t)((tb + 7) / 8));
                s_unit.writeNumberOfTransmittedBytes((uint16_t)(tb / 8), (uint8_t)(tb % 8));
                const bool ok = s_unit.writeDirectCommand(CMD_TRANSMIT_WITHOUT_CRC);
                Serial.printf("[T3] 9-bit tx page=%lu bits=%lu ok=%d\n", (unsigned long)rx[1],
                              (unsigned long)tb, (int)ok);
                return EmulationLayerA::State::Active;
            }
        }

        // T1 与其余命令：走库默认（完整 NTAG 应答，手机应能读到标签内容）
        return EmulationLayerA::receive_callback(rx, rx_len);
    }
};
TestEmu s_testEmu{s_unit};

void emuTestLeave() {
    s_testEmu.end();
    s_layer.deactivate();
    s_layer_v.deactivate();
    auto c = s_unit.config();
    c.emulation = false;
    c.mode = m5::nfc::NFC::A;
    s_unit.config(c);
    s_unit.configureNFCMode(m5::nfc::NFC::A);
    m5::utility::delay(12);
}

}  // namespace

bool emuTest(uint8_t variant) {
    if (!s_ready) { strcpy(s_err, "not ready"); return false; }
    if (s_running) { strcpy(s_err, "emu busy"); return false; }

    // 与 emuStart 相同的进入序列，但用独立 layer 实例，不干扰正式模拟状态。
    // 先 recover() 全量重初始化：上一次实验/扫描可能把寄存器搞得半残，
    // 表现就是连场检测（I_eon/I_eof）都没了。
    s_layer.deactivate();
    s_layer_v.deactivate();
    recover();
    auto c = s_unit.config();
    c.emulation = true;
    c.mode = m5::nfc::NFC::A;
    s_unit.config(c);
    if (!s_unit.configureEmulationMode(m5::nfc::NFC::A)) {
        strcpy(s_err, "emulation config failed");
        return false;
    }

    // 模拟 NTAG213（手机 NFC Tools 读起来最顺手），7 字节 UID
    m5::nfc::a::PICC picc{};
    const uint8_t uid[7] = {0x04, 0xA2, 0x31, 0x5C, 0x7E, 0x19, 0x88};
    if (!picc.emulate(m5::nfc::a::Type::NTAG_213, uid, 7)) {
        strcpy(s_err, "picc setting failed");
        emuTestLeave();
        return false;
    }
    if (!s_testEmu.begin(picc, s_testMem, sizeof(s_testMem))) {
        strcpy(s_err, "emulation begin failed");
        emuTestLeave();
        return false;
    }

    // begin() 内部的 goto_off 在"当前无外部场"时会清掉 en|rx_en（省电），
    // 但振荡器一关，外部场检测也死了 → 永远停在 Off 等不到读卡器。
    // （生产模拟没踩中这个坑纯属侥幸：从 UI 进模拟页前主循环正在扫卡，
    //   efd_o 置位走的是 goto_idle 分支。）这里强制重新使能 en|rx_en。
    {
        uint8_t oc = 0;
        s_unit.readOperationControl(oc);
        if ((oc & (en | rx_en)) != (en | rx_en)) {
            s_unit.writeOperationControl(oc | en | rx_en);
            m5::utility::delay(3);   // 等振荡器起振
        }
    }

    // 页头（照 emuStart 的 NTAG 布局造一份可读数据）
    memset(s_testMem, 0, sizeof(s_testMem));
    memcpy(s_testMem, uid, 3);
    s_testMem[3] = (uint8_t)(0x88 ^ uid[0] ^ uid[1] ^ uid[2]);
    memcpy(s_testMem + 4, uid + 3, 4);
    s_testMem[8] = (uint8_t)(uid[3] ^ uid[4] ^ uid[5] ^ uid[6]);
    s_testMem[9] = 0x48;
    s_testMem[12] = 0xE1; s_testMem[13] = 0x10; s_testMem[14] = 0x12; s_testMem[15] = 0x00;
    memcpy(s_testMem + 16, "CAPLAB-PHASE0", 13);

    // parity 开关不在此处设置：激活帧（ATQA/SAK）必须用正常 parity，
    // 进 Active 态后在 receive_callback 里再切（见 TestEmu）。
    s_testEmu.prepare(variant);

    Serial.printf("[T%u] parity test running 15s. Tag phone now.\n", variant);

    // 与生产模拟同款驱动：s_units.update() 刷新 unit 中断状态，
    // s_testEmu.update() 推进状态机 Off→Idle→Ready→Active。
    const uint32_t deadline = millis() + 15000;
    auto last = EmulationLayerA::State::None;
    while (millis() < deadline) {
        s_units.update();
        s_testEmu.update();
        const auto st = s_testEmu.state();
        if (st != last) {
            Serial.printf("[T%u] state -> %d\n", variant, (int)st);
            last = st;
        }
        // T2：进入 Ready（激活完成、首条数据帧还没来）时翻转 RX parity，
        // 这样手机发来的每条数据帧都带 parity 入 FIFO。激活帧本身
        // （ATQA/SELECT，在 SENSE 态硬件自动处理）不受影响。
        if (variant == 2 && st == EmulationLayerA::State::Ready && !s_testEmu.parSet) {
            s_testEmu.parSet = true;
            uint8_t aset = 0;
            s_unit.readSettingsISO14443A(aset);
            aset |= no_rx_par;
            s_unit.writeSettingsISO14443A(aset);
            uint8_t aux = 0;
            s_unit.readAuxiliaryDefinition(aux);
            aux |= no_crc_rx;
            s_unit.writeAuxiliaryDefinition(aux);
            Serial.println("[T2] flip @Ready: no_rx_par+no_crc_rx ON");
        }
        // T2：进入 Ready（激活完成、首条数据帧还没来）时翻转 RX parity。
        // 本轮只关 no_rx_par，保留 CRC 校验（上轮 no_crc_rx 一起关导致
        // 数据帧整个收不到，需要拆分定位）。
        if (variant == 2 && st == EmulationLayerA::State::Ready && !s_testEmu.parSet) {
            s_testEmu.parSet = true;
            uint8_t aset = 0;
            s_unit.readSettingsISO14443A(aset);
            aset |= no_rx_par;
            s_unit.writeSettingsISO14443A(aset);
            Serial.println("[T2] flip @Ready: no_rx_par only (CRC check kept)");
        }
        // T2 观察：任意状态轮询 FIFO，非空即 dump（带 parity 的帧可能
        // 不触发常规 IRQ 路径）
        if (variant == 2 && s_testEmu.parSet) {
            uint16_t fb = 0;
            uint8_t  fbt = 0;
            s_unit.readFIFOSize(fb, fbt);
            if (fb || fbt) {
                uint8_t raw[16]{};
                uint16_t n = 0;
                s_unit.readFIFO(n, raw, sizeof(raw));
                Serial.printf("[T2] FIFO(st=%d): %uB/%ubit:", (int)st, fb, fbt);
                for (uint16_t i = 0; i < n; ++i) Serial.printf(" %02X", raw[i]);
                Serial.println();
                s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
            }
        }
        // 回到射频会话之外（Off/Idle，含经 Halt 的离开）恢复 parity：
        // 激活帧必须用正常 parity，残留会让下一次激活直接失败
        // （实测：no_rx_par 残留时状态机反复 Idle→Ready→Off，永远到不了 Active）
        if ((st == EmulationLayerA::State::Off || st == EmulationLayerA::State::Idle) &&
            s_testEmu.parSet) {
            uint8_t aset = 0;
            s_unit.readSettingsISO14443A(aset);
            uint8_t clr = (variant == 2) ? no_rx_par : no_tx_par;
            aset &= ~clr;
            s_unit.writeSettingsISO14443A(aset);
            s_testEmu.parSet = false;
        }
        delay(1);
    }

    Serial.printf("[T%u] done frames=%lu. Interpreting:\n", variant, (unsigned long)s_testEmu.frames);
    if (variant == 1)
        Serial.println("[T1] phone read tag => baseline OK; cb lines should show fifo=4B/0bit (parity stripped by HW)");
    else if (variant == 2)
        Serial.println("[T2] cb lines with fifo bits>0 (e.g. 4B/4bit) => RX parity passthrough OK");
    else
        Serial.println("[T3] phone shows real tag data (CAPLAB-PHASE0) => TX 9-bit OK");

    emuTestLeave();
    return true;
}

// ── 读卡器侧密钥采集（Detect Reader / MfKey32）─────────────────
// 按 Flipper mf_classic_listener 的逻辑：模拟 Classic 卡，读卡器发 AUTH(60/61+blk)
// 时回随机 nt（明文 4 字节无 CRC），随后收读卡器的 {nr, ar}（8 字节无 CRC 帧），
// 故意应答垃圾 → 读卡器重试 → 凑齐同(扇区,键类型)的两组 → mfkey32 求解。
// {nr,ar} 无 CRC：用 no_crc_rx 放行（仅 Active 会话内开着，离开即恢复）。
namespace {

constexpr size_t DETECT_FULL_MAX = 24;
DetectPair s_detPairs[DETECT_FULL_MAX];
uint16_t   s_detFullCount = 0;
uint32_t   s_detCuid      = 0;
uint32_t   s_detAuthCount = 0;
uint32_t   s_detNrArCount = 0;
bool       s_detDbg       = true;   // 帧级诊断（验证阶段默认开）

// 求解结果：每个 (扇区,键类型) 一把密钥（界面显示 + 注入 mfc 引擎）
constexpr size_t DETECT_KEY_MAX = 16;
DetKeyOut s_detKeys[DETECT_KEY_MAX];
uint16_t  s_detKeyCount = 0;

// 会话日志（含加密 parity 字节，供 PC 端独立校验）
constexpr size_t DETECT_SESS_MAX = 32;
DetSession s_detSess[DETECT_SESS_MAX];
uint16_t   s_detSessCount = 0;
uint8_t    s_detPtUid[16] = {};   // PT 内存回读快照（begin 后）

constexpr size_t DETECT_PEND_MAX = 16;
struct DetectPending {
    bool     filled{false};
    uint8_t  sector{0};
    char     key{'A'};
    uint32_t nt0{0}, nr0{0}, ar0{0};
};
DetectPending s_detPend[DETECT_PEND_MAX];

class DetectEmu : public EmulationLayerA {
public:
    using EmulationLayerA::EmulationLayerA;
    bool     awaiting{false};   // 已回 nt，等 {nr,ar}
    uint8_t  curSector{0};
    char     curKey{'A'};
    uint32_t curNt{0};
    uint32_t frames{0};

    void reset() {
        awaiting = false;
        frames   = 0;
    }

    uint32_t lastLatUs{0};   // AUTH 回调进入 → nt 发出 的软件耗时

    // 错误路径钩子（由库 caplab_det_err_hook 调用）：parity 校验开启时，
    // 认证后的密文帧 {nr,ar} 必触发 parity 错误进入库错误路径，FIFO 中是
    // 硬件剥离 parity 后的干净 8 数据字节 —— 无第 9 字节歧义的最可靠采集点。
    // 返回 true = 已消费（库保持 Active 会话）。
    bool onErrorFrame(const uint8_t* rx, uint16_t rx_len) {
        if (!awaiting || rx_len < 8) {
            if (s_detDbg)
                Serial.printf("[DBG] err-frame ignored len=%u awaiting=%d\n",
                              rx_len, (int)awaiting);
            return false;
        }
        if (s_detDbg) {
            Serial.printf("[DBG] NRAR(err-path):");
            for (uint16_t k = 0; k < rx_len && k < 12; ++k) Serial.printf(" %02X", rx[k]);
            Serial.printf("  (nt=%08lX)\n", (unsigned long)curNt);
        }
        ++s_detNrArCount;
        const uint32_t nr = ((uint32_t)rx[0] << 24) | ((uint32_t)rx[1] << 16) |
                            ((uint32_t)rx[2] << 8) | rx[3];
        const uint32_t ar = ((uint32_t)rx[4] << 24) | ((uint32_t)rx[5] << 16) |
                            ((uint32_t)rx[6] << 8) | rx[7];
        collectAuth(curSector, curKey, curNt, nr, ar, 0xFF);

        // 回 4 字节垃圾（本该是加密的 at），读卡器认证失败 → 重试 → 更多 nonce
        uint8_t junk[4];
        esp_fill_random(junk, 4);
        s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
        s_unit.writeFIFO(junk, 4);
        s_unit.writeNumberOfTransmittedBytes(4, 0);
        s_unit.writeDirectCommand(CMD_TRANSMIT_WITHOUT_CRC);
        awaiting = false;
        return true;
    }

    EmulationLayerA::State receive_callback(const uint8_t* rx, const uint32_t rx_len) override {
        ++frames;
        const uint32_t t_in = micros();
        if (s_detDbg) {
            Serial.printf("[DBG] frame len=%u:", rx_len);
            for (uint32_t i = 0; i < rx_len && i < 10; ++i) Serial.printf(" %02X", rx[i]);
            if (awaiting) Serial.printf(" (awaiting nt=%08lX)", (unsigned long)curNt);
            Serial.println();
        }

        // AUTH 命令：60/61 + 块号（CRC 已被库剥掉，rx_len==2）
        if (rx_len >= 2 && (rx[0] == 0x60 || rx[0] == 0x61)) {
            curSector = rx[1] >> 2;
            curKey    = (rx[0] == 0x60) ? 'A' : 'B';
            curNt     = esp_random();
            // 应答 nt：4 字节明文、无 CRC 帧、硬件正常 parity。
            // 顺序：先发 nt（延迟敏感），再放行无 CRC 的 {nr,ar} 帧
            const uint8_t ntb[4] = {(uint8_t)(curNt >> 24), (uint8_t)(curNt >> 16),
                                    (uint8_t)(curNt >> 8),  (uint8_t)curNt};
            s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
            s_unit.writeFIFO(ntb, 4);
            s_unit.writeNumberOfTransmittedBytes(4, 0);
            s_unit.writeDirectCommand(CMD_TRANSMIT_WITHOUT_CRC);
            lastLatUs = micros() - t_in;
            // 放行无 CRC 的 {nr,ar} 帧（nt 已发出，读卡器最早也要几百 µs 后才发 {nr,ar}）。
            // 认证后的密文帧 parity 位本身被 crypto1 加密（对硬件校验器就是「错的」），
            // 真卡不校验密文帧 parity。策略 v3：保持硬件 parity 校验开启（不设
            // no_rx_par），让 {nr,ar} 落入库的错误路径 —— 硬件剥离 parity 后 FIFO
            // 中是干净的 8 数据字节（无 9 字节打包歧义），由 onErrorFrame 钩子抓取。
            // 仅关 CRC 校验（no_crc_rx 在 AUX）以避免额外的 CRC 错误干扰。
            {
                uint8_t aux = 0;
                s_unit.readAuxiliaryDefinition(aux);
                s_unit.writeAuxiliaryDefinition(aux | no_crc_rx);
            }
            awaiting = true;
            if (s_detDbg) {
                uint8_t auxck = 0;
                s_unit.readAuxiliaryDefinition(auxck);
                Serial.printf("[DBG] AUTH sec=%u key=%c -> nt=%08lX lat=%lums aux=%02X\n",
                              curSector, curKey, (unsigned long)curNt,
                              (unsigned long)lastLatUs, auxck);
            }
            ++s_detAuthCount;
            return EmulationLayerA::State::Active;
        }

        if (awaiting && rx_len >= 4) {
            // {nr, ar} 共 8 字节密文帧（无 CRC）。parity 校验关闭后硬件会把
            // 8 个 parity 位打包成第 9 字节附在数据后面；库按"含 CRC"假设
            // 只递部分字节。故先尽量收满，再按总长判定：>=9 取前 8（数据），
            // ==8 全取（parity 被剥离的情况），其余丢弃。
            uint8_t  buf[16]{};
            uint16_t got = 0;
            for (uint32_t k = 0; k < rx_len && got < sizeof(buf); ++k) buf[got++] = rx[k];
            for (int tries = 0; got < sizeof(buf) && tries < 4; ++tries) {
                uint16_t fb = 0;
                uint8_t  fbt = 0;
                s_unit.readFIFOSize(fb, fbt);
                if (!fb) break;
                uint8_t  rem[16]{};
                uint16_t n2 = 0;
                s_unit.readFIFO(n2, rem, sizeof(rem));
                for (uint16_t k = 0; k < n2 && got < sizeof(buf); ++k) buf[got++] = rem[k];
            }
            if (s_detDbg) {
                Serial.printf("[DBG] NRAR raw(%u):", got);
                for (uint16_t k = 0; k < got; ++k) Serial.printf(" %02X", buf[k]);
                Serial.println();
            }
            s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
            awaiting = false;
            // 数据判定：总长 >=9 时前 8 字节为数据、第 9 字节为 parity 位；
            // 总长 ==8 时 parity 已被硬件剥离，全取。两者数据都是 buf[0..7]。
            if (got < 8) {
                if (s_detDbg) Serial.printf("[DBG] NRAR short(%u), dropped\n", got);
                return EmulationLayerA::State::Active;
            }
            ++s_detNrArCount;

            const uint32_t nr = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
                                ((uint32_t)buf[2] << 8) | buf[3];
            const uint32_t ar = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                                ((uint32_t)buf[6] << 8) | buf[7];
            const uint8_t parByte = (got >= 9) ? buf[8] : 0xFF;  // 第 9 字节 = 加密 parity 位
            collectAuth(curSector, curKey, curNt, nr, ar, parByte);

            // 回 4 字节垃圾（本该是加密的 at），读卡器认证失败 → 重试 → 第二个 nonce
            uint8_t junk[4];
            esp_fill_random(junk, 4);
            s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
            s_unit.writeFIFO(junk, 4);
            s_unit.writeNumberOfTransmittedBytes(4, 0);
            s_unit.writeDirectCommand(CMD_TRANSMIT_WITHOUT_CRC);
            return EmulationLayerA::State::Active;
        }

        // 其他帧（HALT / 未认证 READ 等）：会话作废
        awaiting = false;
        return EmulationLayerA::State::Active;
    }

    // Flipper mfkey32_logger 配对逻辑：新 nonce 与所有同 (扇区,键类型) 的
    // 历史 nonce 两两组合（不消耗历史条目）。读卡器可能轮换多个密钥重试，
    // 只有真正同密钥的组合才有解——全组合保证不漏。
    void collectAuth(uint8_t sector, char key, uint32_t nt, uint32_t nr, uint32_t ar,
                     uint8_t par) {
        // 会话日志（不管能否配对都记，PC 端全组合校验用）
        if (s_detSessCount < DETECT_SESS_MAX) {
            DetSession& se = s_detSess[s_detSessCount++];
            se.sector = sector;
            se.key    = key;
            se.nt = nt; se.nr = nr; se.ar = ar;
            se.par = par;
        }
        for (size_t i = 0; i < DETECT_PEND_MAX; ++i) {
            auto& pd = s_detPend[i];
            if (!pd.filled && pd.nt0 && pd.sector == sector && pd.key == key &&
                pd.nt0 != nt) {
                if (s_detFullCount < DETECT_FULL_MAX) {
                    DetectPair& fp = s_detPairs[s_detFullCount++];
                    fp.cuid   = s_detCuid;
                    fp.sector = sector;
                    fp.key    = key;
                    fp.nt0 = pd.nt0; fp.nr0 = pd.nr0; fp.ar0 = pd.ar0;
                    fp.nt1 = nt;     fp.nr1 = nr;     fp.ar1 = ar;
                    Serial.printf("PAIR Sec %d key %c cuid %08lX nt0 %08lX nr0 %08lX ar0 %08lX "
                                  "nt1 %08lX nr1 %08lX ar1 %08lX\n",
                                  sector, key, (unsigned long)s_detCuid,
                                  (unsigned long)pd.nt0, (unsigned long)pd.nr0,
                                  (unsigned long)pd.ar0, (unsigned long)nt,
                                  (unsigned long)nr, (unsigned long)ar);
                }
            }
        }
        // 新 nonce 也入 pend（供后续 AUTH 配对）
        for (size_t i = 0; i < DETECT_PEND_MAX; ++i) {
            auto& pd = s_detPend[i];
            if (!pd.filled && pd.nt0 == 0) {
                pd.sector = sector;
                pd.key    = key;
                pd.nt0 = nt;
                pd.nr0 = nr;
                pd.ar0 = ar;
                return;
            }
        }
        // pend 满则淘汰最旧一条
        for (size_t i = 1; i < DETECT_PEND_MAX; ++i) s_detPend[i - 1] = s_detPend[i];
        auto& pd = s_detPend[DETECT_PEND_MAX - 1];
        pd.filled = false;
        pd.sector = sector;
        pd.key    = key;
        pd.nt0 = nt;
        pd.nr0 = nr;
        pd.ar0 = ar;
    }
};
DetectEmu s_detEmu{s_unit};

// ── MIFARE Classic 完整模拟（Crypto1 认证 + 扇区数据）─────────────
// 和 UID 壳模拟并列：防冲突仍走 PT 内存（PICC 伪装成 Classic 1K），
// 但 AUTH 之后是真 3-pass Crypto1 认证，通过后 READ/WRITE 从 mfc::Card
// 的 4096B 数据区取块。加密帧 parity 由 Crypto1 加密 → 硬件校验必失败，
// 借库的错误路径钩子抓干净数据字节；应答帧用 9-bit parity 打包手动发
// （与库读卡器侧 mifare_classic_send_encrypt 同一套位序）。
namespace {
using MfcCrypto = m5::nfc::a::mifare::classic::Crypto1;

static uint8_t s_fullUid[4]{};
static uint8_t s_fullMirror[mfc::kMaxBytes]{};   // WRITE 的可写镜像（不动 mfc 存档）

static inline uint32_t mfcFullBe32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static inline void mfcFullPut32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static uint64_t mfcFullKey64(const uint8_t k[6]) {
    uint64_t v = 0;
    for (int i = 0; i < 6; ++i) v |= (uint64_t)k[i] << (40 - 8 * i);
    return v;
}
// 与库 suc_23() 同构：第 3/4 次 next32 即 prng(nt,64/96)
static void mfcFullPrng23(uint32_t nt, uint32_t& suc2, uint32_t& suc3) {
    m5::utility::FibonacciLFSR_Right<32, 16, 14, 13, 11> lfsr(nt);
    lfsr.next32(); lfsr.next32();
    suc2 = lfsr.next32();
    suc3 = lfsr.next32();
}
// 9 位打包：8 数据位(LSB first) + 1 parity 位，逐字节交织
static void mfcFullAppendParity(uint8_t* out, uint32_t outLen,
                                const uint8_t* in, uint32_t inLen, uint32_t parity) {
    const uint32_t need = (inLen * 9 + 7) >> 3;
    if (outLen < need) return;
    uint32_t bp = 0;
    for (uint32_t i = 0; i < inLen; ++i) {
        for (int k = 0; k < 8; ++k) {
            if ((in[i] >> k) & 1) out[bp >> 3] |= (uint8_t)(1u << (bp & 7));
            ++bp;
        }
        if ((parity >> i) & 1) out[bp >> 3] |= (uint8_t)(1u << (bp & 7));
        ++bp;
    }
}
// 发一帧 Crypto1 加密应答（plain 不含 CRC；withCrc=true 时内部补），
// 整帧 9 位打包进 FIFO，no_tx_par + TRANSMIT_WITHOUT_CRC 硬件直发。
static bool mfcFullSend(const uint8_t* plain, uint16_t len, bool withCrc, MfcCrypto& crypto) {
    uint8_t tmp[48]{};
    uint16_t total = len;
    if (withCrc) {
        m5::utility::CRC16 crc16(0xC6C6, 0x1021, true, true, 0);
        const uint16_t crc = crc16.range(plain, len);
        memcpy(tmp, plain, len);
        tmp[len] = (uint8_t)(crc & 0xFF);
        tmp[len + 1] = (uint8_t)(crc >> 8);
        total = (uint16_t)(len + 2);
    } else {
        memcpy(tmp, plain, len);
    }
    uint8_t enc[48]{};
    const uint32_t par = crypto.encrypt(enc, tmp, (uint8_t)total);
    const uint32_t bits = 9u * total;
    uint8_t bs[56]{};
    mfcFullAppendParity(bs, sizeof(bs), enc, total, par);
    s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
    s_unit.writeFIFO(bs, (uint16_t)((bits + 7) >> 3));
    s_unit.writeNumberOfTransmittedBytes((uint16_t)(bits >> 3), (uint8_t)(bits & 7));
    s_unit.writeDirectCommand(CMD_TRANSMIT_WITHOUT_CRC);
    return true;
}
// WRITE ACK：4-bit 应答，无 parity，逐 bit 用 Crypto1 keystream 加密
static void mfcFullSendAck(MfcCrypto& crypto) {
    uint8_t ack = 0;
    for (int i = 0; i < 4; ++i) {
        const bool ks = crypto.step_with(false);
        ack |= (uint8_t)((ks ^ (((uint8_t)0x0A >> i) & 1)) << i);
    }
    s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
    s_unit.writeFIFO(&ack, 1);
    s_unit.writeNumberOfTransmittedBytes(0, 4);
    s_unit.writeDirectCommand(CMD_TRANSMIT_WITHOUT_CRC);
}

class MfcFullEmu : public EmulationLayerA {
public:
    enum class Phase : uint8_t { Idle, WaitAr, Authed };
    using EmulationLayerA::EmulationLayerA;

    Phase   phase{Phase::Idle};
    uint8_t sector{0};
    bool    hasKey{false};
    uint32_t nt{0}, suc2{0}, suc3{0};
    uint32_t auths{0}, reads{0}, writes{0}, fails{0};
    MfcCrypto crypto;

    void resetSession() {
        phase = Phase::Idle;
        hasKey = false;
    }

    // 明文 AUTH 帧（60/61 + 块号）在 receive_callback 里处理；
    // 认证后所有命令帧 parity 被加密 → 落错误路径，由本钩子处理。
    bool onErrorFrame(const uint8_t* rx, uint16_t rx_len) {
        if (phase == Phase::WaitAr && rx_len >= 8) {
            // {nr} 密文 4B + {ar} 密文 4B；nr 明文注入 LFSR，ar 只做校验
            const uint32_t nrEnc = mfcFullBe32(rx);
            const uint32_t arEnc = mfcFullBe32(rx + 4);
            (void)crypto.step32(nrEnc, true);                 // 注入读卡器 nonce
            const uint32_t arGot = arEnc ^ crypto.step32(0, false);
            if (!hasKey || arGot != suc2) {
                // 认证失败：回加密垃圾 at，读卡器重试；状态回 Idle
                uint8_t junk[4];
                esp_fill_random(junk, 4);
                mfcFullSend(junk, 4, false, crypto);
                ++fails;
                phase = Phase::Idle;
                Serial.printf("[MFULL] AUTH FAIL s%u ar=%08lX exp=%08lX\n",
                              sector, (unsigned long)arGot, (unsigned long)suc2);
                return true;
            }
            // 认证成功：回加密 at = prng(nt,96)，ar/at 均不注入 LFSR
            const uint8_t atb[4] = {(uint8_t)(suc3 >> 24), (uint8_t)(suc3 >> 16),
                                    (uint8_t)(suc3 >> 8),  (uint8_t)suc3};
            mfcFullSend(atb, 4, false, crypto);
            ++auths;
            phase = Phase::Authed;
            Serial.printf("[MFULL] AUTH OK s%u key=%c\n", sector, keyType);
            return true;
        }

        if (phase == Phase::Authed && rx_len >= 4) {
            // 解密整帧（明文不反馈进 LFSR，纯流模式）
            uint8_t dec[40]{};
            const uint16_t n = rx_len < sizeof(dec) ? rx_len : sizeof(dec);
            for (uint16_t i = 0; i < n; ++i) dec[i] = rx[i] ^ crypto.step8(0);
            m5::utility::CRC16 crc16(0xC6C6, 0x1021, true, true, 0);
            const uint16_t crc = crc16.range(dec, n - 2);
            if ((crc & 0xFF) != dec[n - 2] || (crc >> 8) != dec[n - 1]) {
                Serial.printf("[MFULL] CRC FAIL len=%u c=%04X r=%02X%02X\n",
                              n, crc, dec[n - 2], dec[n - 1]);
                return true;
            }
            const uint8_t cmd = dec[0], blk = dec[1];
            const mfc::Card& c = mfc::card();
            if (cmd == 0x30) {                                  // READ
                uint8_t data[16]{};
                if (blk < c.blocks) memcpy(data, c.data + (uint16_t)blk * 16, 16);
                mfcFullSend(data, 16, true, crypto);
                ++reads;
                if (reads <= 4 || (reads % 16) == 0)
                    Serial.printf("[MFULL] READ blk=%u ok=%d n=%lu\n",
                                  blk, blk < c.blocks, (unsigned long)reads);
            } else if (cmd == 0xA0 && n >= 19 && blk != 0) {     // WRITE (16B + CRC)
                if (blk < c.blocks) {
                    // mfc::Card 是 const 引用，写回走可写镜像（下方 s_fullMirror）
                    memcpy(s_fullMirror + (uint16_t)blk * 16, dec + 2, 16);
                }
                mfcFullSendAck(crypto);
                ++writes;
                Serial.printf("[MFULL] WRITE blk=%u n=%lu\n", blk, (unsigned long)writes);
            } else {
                // 值块 / 不支持命令：回 NACK（4-bit 0x0），保持会话
                uint8_t nack = 0;
                for (int i = 0; i < 4; ++i)
                    nack |= (uint8_t)((crypto.step_with(false) ^ 0) << i);
                s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
                s_unit.writeFIFO(&nack, 1);
                s_unit.writeNumberOfTransmittedBytes(0, 4);
                s_unit.writeDirectCommand(CMD_TRANSMIT_WITHOUT_CRC);
            }
            return true;
        }
        return false;
    }

    char keyType{'A'};

    EmulationLayerA::State receive_callback(const uint8_t* rx, const uint32_t rx_len) override {
        if (rx_len >= 2 && (rx[0] == 0x60 || rx[0] == 0x61)) {
            sector  = rx[1] >> 2;
            keyType = (rx[0] == 0x60) ? 'A' : 'B';
            const mfc::Card& c = mfc::card();
            hasKey = (sector < c.sectors) &&
                     ((keyType == 'A') ? ((c.haveA >> sector) & 1ULL)
                                       : ((c.haveB >> sector) & 1ULL));
            crypto.init(mfcFullKey64(hasKey ? (keyType == 'A' ? c.keyA[sector] : c.keyB[sector])
                                            : c.keyA[0]));
            nt = esp_random();
            crypto.inject(mfcFullBe32(s_fullUid), nt, false);
            mfcFullPrng23(nt, suc2, suc3);
            const uint8_t ntb[4] = {(uint8_t)(nt >> 24), (uint8_t)(nt >> 16),
                                    (uint8_t)(nt >> 8),  (uint8_t)nt};
            // nt 是明文帧，parity 必须是普通奇校验；完整模拟期间 no_tx_par
            // 常开（给后面的密文帧手工打包），这里临时还原硬件 parity。
            uint8_t aset = 0;
            s_unit.readSettingsISO14443A(aset);
            s_unit.writeSettingsISO14443A(aset & (uint8_t)~no_tx_par);
            s_unit.writeDirectCommand(CMD_CLEAR_FIFO);
            s_unit.writeFIFO(ntb, 4);
            s_unit.writeNumberOfTransmittedBytes(4, 0);
            s_unit.writeDirectCommand(CMD_TRANSMIT_WITHOUT_CRC);
            s_unit.writeSettingsISO14443A(aset | no_tx_par);
            phase = Phase::WaitAr;
            return EmulationLayerA::State::Active;
        }
        if (rx_len >= 1 && rx[0] == 0x50) {   // HLTA
            phase = Phase::Idle;
            return EmulationLayerA::State::Halt;
        }
        return EmulationLayerA::State::Active;
    }
};

static MfcFullEmu s_fullEmu{s_unit};
static bool       s_fullActive = false;

}  // namespace

void detectLeave() {
    s_detEmu.end();
    // 完整模拟对象同样必须复位：库的 begin() 要求 _state == None，
    // 漏掉 end() 会让第二次 mfcFullStart() 直接报 "emulation begin failed"。
    // end() 在未启动时是安全的空操作。
    s_fullEmu.end();
    s_layer.deactivate();
    s_layer_v.deactivate();
    auto c = s_unit.config();
    c.emulation = false;
    c.mode = m5::nfc::NFC::A;
    s_unit.config(c);
    s_unit.configureNFCMode(m5::nfc::NFC::A);
    m5::utility::delay(12);
}

}  // namespace

bool mfcDetectRun(uint32_t seconds, const uint8_t uid[4]) {
    if (!s_ready) { strcpy(s_err, "not ready"); return false; }
    if (s_running) { strcpy(s_err, "emu busy"); return false; }
    static const uint8_t defUid[4] = {0x12, 0x34, 0x56, 0x78};
    if (!uid) uid = defUid;
    s_detCuid = ((uint32_t)uid[0] << 24) | ((uint32_t)uid[1] << 16) |
                ((uint32_t)uid[2] << 8) | uid[3];
    s_detFullCount = 0;
    s_detAuthCount = 0;
    s_detNrArCount = 0;
    s_detSessCount = 0;
    memset(s_detPend, 0, sizeof(s_detPend));

    // 进入序列与 emuTest 相同：recover 全量重初始化 + 强制射频使能
    s_layer.deactivate();
    s_layer_v.deactivate();
    recover();
    auto c = s_unit.config();
    c.emulation = true;
    c.mode = m5::nfc::NFC::A;
    s_unit.config(c);
    if (!s_unit.configureEmulationMode(m5::nfc::NFC::A)) {
        strcpy(s_err, "emulation config failed");
        return false;
    }
    m5::nfc::a::PICC picc{};
    // M5Unit-NFC 模拟层类型校验只认 NTAG2/Ultralight，但激活应答的
    // ATQA/SAK/UID 由 load_config() 从 picc 字段写进芯片 PT 内存，硬件
    // 防冲突自动应答。故先按 NTAG_213 过校验，再覆写成 Classic 1K 的
    // ATQA(0x0004)/SAK(0x08)——读卡器即按 Classic 发 AUTH。
    if (!picc.emulate(m5::nfc::a::Type::NTAG_213, uid, 4)) {
        strcpy(s_err, "picc setting failed");
        detectLeave();
        return false;
    }
    picc.atqa = 0x0004;  // MIFARE Classic 1K
    picc.sak  = 0x08;
    if (!s_detEmu.begin(picc, s_testMem, sizeof(s_testMem))) {
        strcpy(s_err, "emulation begin failed");
        detectLeave();
        return false;
    }
    {   // begin() 的 goto_off 在无外部场时会清 en|rx_en，外部场检测随之失效 → 强制使能
        uint8_t oc = 0;
        s_unit.readOperationControl(oc);
        if ((oc & (en | rx_en)) != (en | rx_en)) {
            s_unit.writeOperationControl(oc | en | rx_en);
            m5::utility::delay(3);
        }
    }
    s_detEmu.reset();

    {   // PT 内存回读：硬件防冲突实际应答的 UID/ATQA/SAK 就在里面
        // （UID 到底以什么形态写给读卡器，以此为准——cuid 之谜的答案）
        uint8_t pt[16] = {};
        if (s_unit.readPtMemory(pt, sizeof(pt))) {
            memcpy(s_detPtUid, pt, sizeof(pt));
            Serial.printf("[DETECT] PT mem: ");
            for (int i = 0; i < 16; ++i) Serial.printf("%02X", pt[i]);
            Serial.println();
        } else {
            memset(s_detPtUid, 0, sizeof(s_detPtUid));
            Serial.println("[DETECT] PT mem readback failed");
        }
    }

    Serial.printf("[DETECT] emulating Classic cuid=%08lX for %lus. Tap the reader now.\n",
                  (unsigned long)s_detCuid, (unsigned long)seconds);

    const uint32_t deadline = millis() + seconds * 1000;
    auto last = EmulationLayerA::State::None;
    while (millis() < deadline) {
        s_units.update();
        s_detEmu.update();
        const auto st = s_detEmu.state();
        if (st != last) {
            Serial.printf("[DETECT] state -> %d", (int)st);
            if (s_detDbg) {
                uint8_t aux = 0;
                s_unit.readAuxiliaryDefinition(aux);
                uint32_t irq = 0;
                s_unit.readInterrupts(irq);
                Serial.printf(" aux=%02X irq=%05lX", aux, (unsigned long)irq);
            }
            Serial.println();
            last = st;
        }
        // 离开 Active 会话：恢复 CRC / parity 校验（激活帧必须正常处理）
        if (st != EmulationLayerA::State::Active && s_detEmu.awaiting) {
            s_detEmu.awaiting = false;
            uint8_t aux = 0;
            s_unit.readAuxiliaryDefinition(aux);
            aux &= ~no_crc_rx;
            s_unit.writeAuxiliaryDefinition(aux);
            uint8_t aset = 0;
            s_unit.readSettingsISO14443A(aset);
            aset &= ~no_rx_par;
            s_unit.writeSettingsISO14443A(aset);
        }
        // nt 应答延迟是成败关键（真卡 ~100µs 内应答）：全速轮询，
        // delay(0) 仅让出调度器，把轮询间隔从 ~1ms 压到 ~100µs 级
        // 屏幕反馈（主循环画，不进回调）：贴卡有没有读到这里一目了然
        static uint32_t lastDraw = 0;
        if (millis() - lastDraw >= 150) {
            lastDraw = millis();
            auto& D = M5Cardputer.Display;
            D.fillRect(0, 0, D.width(), 72, cfg::BG);
            D.setTextDatum(textdatum_t::top_left);
            D.setTextColor(cfg::TEXT, cfg::BG);
            D.setTextSize(2);
            D.setCursor(4, 4);
            D.printf("DETECT %lus", (unsigned long)((deadline - millis()) / 1000 + 1));
            D.setCursor(4, 32);
            D.printf("AUTH:%lu PAIR:%lu", (unsigned long)s_detAuthCount,
                     (unsigned long)s_detFullCount);
            D.setTextSize(1);
            D.setCursor(4, 56);
            D.setTextColor(cfg::ACCENT, cfg::BG);
            D.print("Tap reader on back of device");
        }
        delay(0);
    }

    M5Cardputer.Display.fillRect(0, 0, M5Cardputer.Display.width(), 72, cfg::BG);
    Serial.printf("[DETECT] done auth=%lu nrar=%lu pairs=%lu\n",
                  (unsigned long)s_detAuthCount, (unsigned long)s_detNrArCount,
                  (unsigned long)s_detFullCount);
    detectLeave();
    return s_detFullCount > 0;
}

const DetectPair* mfcDetectPairs(uint16_t& count) {
    count = s_detFullCount;
    return s_detPairs;
}

uint32_t mfcDetectAuthCount() { return s_detAuthCount; }
uint32_t mfcDetectNrArCount() { return s_detNrArCount; }
void mfcDetectDbg(bool on) { s_detDbg = on; caplab_det_dbg = on ? 1 : 0; }

const DetSession* mfcDetectSessions(uint16_t& count) {
    count = s_detSessCount;
    return s_detSess;
}
const uint8_t* mfcDetectPtUid() { return s_detPtUid; }

// ── SD 自治模式：采集结果落盘 + 自动求解 ────────────────────────
// SD 挂载沿用 capture 模块的引脚（CS=GPIO12, SPI 16MHz）。
// 注意：必须在 detectLeave() 之后（射频已停）再访问 SD，避免 SPI 总线冲突。
namespace {

bool detSdMount() {
    static bool tried = false, ok = false;
    if (tried) return ok;
    tried = true;
    pinMode(12, OUTPUT);
    digitalWrite(12, HIGH);
    ok = SD.begin(12, SPI, 16000000);
    if (ok && !SD.exists("/caplab")) SD.mkdir("/caplab");
    Serial.printf("[SD] mfc mount ok=%d\n", (int)ok);
    return ok;
}

}  // namespace

bool mfcDetectSaveSD() {
    if (!detSdMount()) return false;
    File f = SD.open("/caplab/mfc_cap.txt", FILE_WRITE);
    if (!f) { Serial.println("[SD] open mfc_cap.txt failed"); return false; }
    f.printf("MFC CAP v1\r\n");
    f.printf("CUID %08lX\r\n", (unsigned long)s_detCuid);
    f.printf("PTUID ");
    for (int i = 0; i < 16; ++i) f.printf("%02X", s_detPtUid[i]);
    f.printf("\r\n");
    f.printf("STAT auth=%lu nrar=%lu pairs=%u sess=%u\r\n",
             (unsigned long)s_detAuthCount, (unsigned long)s_detNrArCount,
             (unsigned)s_detFullCount, (unsigned)s_detSessCount);
    for (uint16_t i = 0; i < s_detSessCount; ++i) {
        const DetSession& se = s_detSess[i];
        f.printf("SESS %u s%u %c nt=%08lX nr=%08lX ar=%08lX par=%02X\r\n",
                 i, se.sector, se.key, (unsigned long)se.nt,
                 (unsigned long)se.nr, (unsigned long)se.ar, se.par);
    }
    for (uint16_t i = 0; i < s_detFullCount; ++i) {
        const DetectPair& p = s_detPairs[i];
        f.printf("PAIR %u s%u %c %08lX %08lX %08lX %08lX %08lX %08lX\r\n",
                 i, p.sector, p.key, (unsigned long)p.nt0, (unsigned long)p.nr0,
                 (unsigned long)p.ar0, (unsigned long)p.nt1, (unsigned long)p.nr1,
                 (unsigned long)p.ar1);
    }
    f.close();
    Serial.printf("[SD] saved mfc_cap.txt sess=%u pairs=%u\n",
                  (unsigned)s_detSessCount, (unsigned)s_detFullCount);
    return true;
}

bool mfcDetectAutoSolveSD() {
    if (!s_detFullCount) {
        Serial.println("[SOLVE] no pairs, skip");
        return false;
    }
    bool sdOk = detSdMount();
    File f;
    if (sdOk) {
        f = SD.open("/caplab/mfc_key.txt", FILE_WRITE);
        if (f) {
            f.printf("MFC SOLVE v2 cuid=%08lX pairs=%u\r\n",
                     (unsigned long)s_detCuid, (unsigned)s_detFullCount);
            f.flush();
        }
    }
    // 两阶段：正序 cuid 跑完全部 pair，全失败再反序（与 mfc solve 一致）
    const uint32_t c = s_detCuid;
    const uint32_t cands[2] = {c,
        ((c & 0x000000FFu) << 24) | ((c & 0x0000FF00u) << 8) |
        ((c & 0x00FF0000u) >> 8)  | ((c & 0xFF000000u) >> 24)};
    // 按 (扇区,键类型) 分组：每组解出一把即停（同一把密钥的所有 pair 只需解一次）
    struct Grp { uint8_t sector; char key; uint16_t first; uint16_t cnt; };
    Grp   grps[DETECT_KEY_MAX];
    uint8_t grpN = 0;
    for (uint16_t i = 0; i < s_detFullCount; ++i) {
        uint8_t g = 0;
        for (; g < grpN; ++g)
            if (grps[g].sector == s_detPairs[i].sector && grps[g].key == s_detPairs[i].key) break;
        if (g == grpN && grpN < DETECT_KEY_MAX) {
            grps[grpN] = {s_detPairs[i].sector, s_detPairs[i].key, i, 0};
            ++grpN;
        }
        if (g < grpN) ++grps[g].cnt;
    }
    auto& D = M5Cardputer.Display;
    D.fillRect(0, 0, D.width(), 72, cfg::BG);
    D.setTextDatum(textdatum_t::top_left);
    D.setTextSize(2);
    D.setTextColor(cfg::TEXT, cfg::BG);
    D.setCursor(4, 4);
    D.printf("MFKey 0/%d grp", (int)grpN);
    D.setTextSize(1);
    bool anyOk = false;
    s_detKeyCount = 0;
    for (uint8_t gi = 0; gi < grpN; ++gi) {
        // 界面进度
        D.fillRect(0, 0, D.width(), 72, cfg::BG);
        D.setTextDatum(textdatum_t::top_left);
        D.setTextSize(2);
        D.setTextColor(cfg::TEXT, cfg::BG);
        D.setCursor(4, 4);
        D.printf("MFKey %d/%d s%d%c", gi + 1, (int)grpN,
                 grps[gi].sector, grps[gi].key);
        D.setTextSize(1);
        D.setCursor(4, 32);
        D.printf("cuid %08lX  pairs %u", (unsigned long)cands[0],
                 (unsigned)grps[gi].cnt);

        const uint32_t t0 = millis();
        uint64_t key = 0;
        bool gOk = false;
        for (int phase = 0; phase < 2 && !gOk; ++phase) {
            for (uint16_t k = 0; k < grps[gi].cnt && !gOk; ++k) {
                const uint16_t i = grps[gi].first + k;
                if (s_detPairs[i].sector != grps[gi].sector ||
                    s_detPairs[i].key != grps[gi].key) continue;
                mfk::Params p{cands[phase], s_detPairs[i].nt0, s_detPairs[i].nr0,
                              s_detPairs[i].ar0, s_detPairs[i].nt1, s_detPairs[i].nr1,
                              s_detPairs[i].ar1};
                char tagbuf[28];
                snprintf(tagbuf, sizeof(tagbuf), "p%u/%u c%d", i + 1,
                         (unsigned)s_detFullCount, phase + 1);
                gOk = mfk::solve(p, key, tagbuf);
                if (f) {
                    f.printf("TRY s%u %c c%d %s key=%012llX\r\n",
                             grps[gi].sector, grps[gi].key, phase + 1,
                             gOk ? "OK" : "FAIL", (unsigned long long)key);
                    f.flush();   // 每条都落盘，中途断电也有已解出的部分
                }
            }
        }
        Serial.printf("SOLVE Sec %u key%c %s key=%012llX (%lums)\n",
                      grps[gi].sector, grps[gi].key, gOk ? "OK" : "FAIL",
                      (unsigned long long)key, (unsigned long)(millis() - t0));
        if (gOk) {
            anyOk = true;
            if (s_detKeyCount < DETECT_KEY_MAX) {
                auto& dk = s_detKeys[s_detKeyCount++];
                dk.sector = grps[gi].sector;
                dk.key    = grps[gi].key;
                for (int b = 5; b >= 0; --b) dk.k[b] = (uint8_t)(key >> (8 * (5 - b)));
            }
        }
        if (f) f.flush();
    }
    if (f) {
        f.printf("RESULT %s keys=%u\r\n", anyOk ? "FOUND" : "FAIL",
                 (unsigned)s_detKeyCount);
        f.close();
    }
    D.fillRect(0, 0, D.width(), 72, cfg::BG);
    D.setTextDatum(textdatum_t::top_left);
    D.setTextSize(2);
    D.setTextColor(anyOk ? cfg::OK : cfg::DANGER, cfg::BG);
    D.setCursor(4, 4);
    if (anyOk) {
        D.printf("KEY FOUND x%u", (unsigned)s_detKeyCount);
        D.setCursor(4, 32);
        for (uint16_t i = 0; i < s_detKeyCount && i < 2; ++i)
            D.printf("s%d%c %02X%02X%02X%02X%02X%02X ", s_detKeys[i].sector,
                     s_detKeys[i].key, s_detKeys[i].k[0], s_detKeys[i].k[1],
                     s_detKeys[i].k[2], s_detKeys[i].k[3], s_detKeys[i].k[4],
                     s_detKeys[i].k[5]);
        Serial.printf("[SOLVE] keys=%u\n", (unsigned)s_detKeyCount);
        for (uint16_t i = 0; i < s_detKeyCount; ++i)
            Serial.printf("[SOLVE] KEY s%u%c=%02X%02X%02X%02X%02X%02X\n",
                          s_detKeys[i].sector, s_detKeys[i].key,
                          s_detKeys[i].k[0], s_detKeys[i].k[1], s_detKeys[i].k[2],
                          s_detKeys[i].k[3], s_detKeys[i].k[4], s_detKeys[i].k[5]);
    } else {
        D.print("SOLVE FAIL");
        Serial.println("[SOLVE] all fail");
    }
    D.setTextSize(1);
    return anyOk;
}

const DetKeyOut* mfcDetectKeys(uint16_t& count) {
    count = s_detKeyCount;
    return s_detKeys;
}

// 提取的密钥注入 mfc 读卡引擎（card() 位图）+ 字典（内存 + SD 持久化）。
// SD 追加到 /caplab/mfkeys.txt —— M 破解（字典攻击）下次直接命中，
// 重启后 dictLoadSd() 会读回来。返回注入把数。
int mfcDetectInjectKeys() {
    mfc::dictLoadSd();   // 先读历史 SD 字典，dictAdd 的去重判定才完整
    int n = 0;
    File af;
    if (detSdMount()) af = SD.open("/caplab/mfkeys.txt", FILE_APPEND);
    for (uint16_t i = 0; i < s_detKeyCount; ++i) {
        const auto& dk = s_detKeys[i];
        if (!mfc::injectKey(dk.sector, dk.key == 'B', dk.k)) continue;
        mfc::dictAdd(dk.k);
        if (af) {
            for (int b = 0; b < 6; ++b) af.printf("%02X", dk.k[b]);
            af.println();
        }
        ++n;
        Serial.printf("[INJECT] s%u%c %02X%02X%02X%02X%02X%02X -> mfc engine%s\n",
                      dk.sector, dk.key, dk.k[0], dk.k[1], dk.k[2],
                      dk.k[3], dk.k[4], dk.k[5], (bool)af ? " + sd dict" : "");
    }
    if (af) af.close();
    return n;
}

bool mfcDetectSelfTest() { return mfk::selfTest(); }

// ── Classic UID 壳模拟 ───────────────────────────────────────
// 复用 DetectEmu 的 PT 伪装 + AUTH 软件应答，但不采集超时循环：
// start 后由主循环 mfcShellUpdate() 高频轮询（同 emuUpdate 地位）。
// 数据块读写无法完整模拟（PT 内存只有 524B，Classic 1K 要 1KB+），
// 所以这是 UID 级壳模拟 —— 只验 UID 的门禁能通，验扇区数据的过不了。
static bool s_shellActive = false;

bool mfcShellStart(const uint8_t uid[4]) {
    if (!s_ready) { strcpy(s_err, "not ready"); return false; }
    if (s_running || s_fullActive) { strcpy(s_err, "emu busy"); return false; }
    static const uint8_t defUid[4] = {0x12, 0x34, 0x56, 0x78};
    if (!uid) uid = defUid;
    s_detCuid = ((uint32_t)uid[0] << 24) | ((uint32_t)uid[1] << 16) |
                ((uint32_t)uid[2] << 8) | uid[3];

    // 进入序列与 mfcDetectRun 相同：recover 全量重初始化 + 模拟模式
    s_layer.deactivate();
    s_layer_v.deactivate();
    recover();
    auto c = s_unit.config();
    c.emulation = true;
    c.mode = m5::nfc::NFC::A;
    s_unit.config(c);
    if (!s_unit.configureEmulationMode(m5::nfc::NFC::A)) {
        strcpy(s_err, "emulation config failed");
        return false;
    }
    m5::nfc::a::PICC picc{};
    if (!picc.emulate(m5::nfc::a::Type::NTAG_213, uid, 4)) {
        strcpy(s_err, "picc setting failed");
        detectLeave();
        return false;
    }
    picc.atqa = 0x0004;  // MIFARE Classic 1K
    picc.sak  = 0x08;
    if (!s_detEmu.begin(picc, s_testMem, sizeof(s_testMem))) {
        strcpy(s_err, "emulation begin failed");
        detectLeave();
        return false;
    }
    {   // begin() 的 goto_off 在无外部场时会清 en|rx_en，强制使能
        uint8_t oc = 0;
        s_unit.readOperationControl(oc);
        if ((oc & (en | rx_en)) != (en | rx_en)) {
            s_unit.writeOperationControl(oc | en | rx_en);
            m5::utility::delay(3);
        }
    }
    s_detEmu.reset();
    s_shellActive = true;
    Serial.printf("[SHELL] Classic shell emu uid=%02X:%02X:%02X:%02X\n",
                  uid[0], uid[1], uid[2], uid[3]);
    return true;
}

void mfcShellStop() {
    if (!s_shellActive) return;
    s_shellActive = false;
    detectLeave();
    Serial.println("[SHELL] stopped");
}

bool mfcShellRunning() { return s_shellActive; }

bool mfcShellActiveSession() {
    return s_shellActive && s_detEmu.state() == EmulationLayerA::State::Active;
}

// ── Classic 完整模拟的进入/退出 ──────────────────────────
// 放在壳模拟之后：复用 detectLeave()，并与 s_shellActive 互斥。
bool mfcFullStart(const uint8_t uid[4]) {
    if (!s_ready) { strcpy(s_err, "not ready"); return false; }
    if (s_fullActive) return true;
    if (s_running || s_shellActive) { strcpy(s_err, "emu busy"); return false; }
    const mfc::Card& c = mfc::card();
    if (!c.present || !c.sectors) { strcpy(s_err, "no mfc card data"); return false; }
    static const uint8_t defUid[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    if (!uid) uid = defUid;
    memcpy(s_fullUid, uid, 4);
    memcpy(s_fullMirror, c.data, sizeof(s_fullMirror));
    s_detCuid = mfcFullBe32(s_fullUid);

    s_layer.deactivate();
    s_layer_v.deactivate();
    recover();
    auto cfg = s_unit.config();
    cfg.emulation = true;
    cfg.mode = m5::nfc::NFC::A;
    s_unit.config(cfg);
    if (!s_unit.configureEmulationMode(m5::nfc::NFC::A)) {
        strcpy(s_err, "emulation config failed"); return false;
    }
    m5::nfc::a::PICC picc{};
    if (!picc.emulate(m5::nfc::a::Type::NTAG_213, s_fullUid, 4)) {
        strcpy(s_err, "picc setting failed"); detectLeave(); return false;
    }
    picc.atqa = 0x0004;   // Classic 1K
    picc.sak  = 0x08;
    if (!s_fullEmu.begin(picc, s_testMem, sizeof(s_testMem))) {
        strcpy(s_err, "emulation begin failed"); detectLeave(); return false;
    }
    {
        uint8_t oc = 0;
        s_unit.readOperationControl(oc);
        if ((oc & (en | rx_en)) != (en | rx_en)) {
            s_unit.writeOperationControl(oc | en | rx_en);
            m5::utility::delay(3);
        }
    }
    // 认证后收发都自己带 parity：关 TX parity，收侧保持硬件校验
    // （密文帧 parity 必错 → 落错误路径钩子，拿干净数据字节）
    s_fullEmu.resetSession();
    s_fullEmu.auths = s_fullEmu.reads = s_fullEmu.writes = s_fullEmu.fails = 0;
    uint8_t aset = 0;
    s_unit.readSettingsISO14443A(aset);
    s_unit.writeSettingsISO14443A(aset | no_tx_par);
    s_fullActive = true;
    Serial.printf("[MFULL] start uid=%02X:%02X:%02X:%02X sec=%u blocks=%u keys A:%llX B:%llX\n",
                  s_fullUid[0], s_fullUid[1], s_fullUid[2], s_fullUid[3],
                  c.sectors, c.blocks, (unsigned long long)c.haveA, (unsigned long long)c.haveB);
    return true;
}

void mfcFullStop() {
    if (!s_fullActive) return;
    s_fullActive = false;
    s_fullEmu.resetSession();
    uint8_t aset = 0;
    s_unit.readSettingsISO14443A(aset);
    s_unit.writeSettingsISO14443A(aset & (uint8_t)~no_tx_par);
    detectLeave();
    Serial.println("[MFULL] stopped");
}

bool mfcFullRunning() { return s_fullActive; }
bool mfcFullActiveSession() {
    return s_fullActive && s_fullEmu.state() == EmulationLayerA::State::Active;
}
uint32_t mfcFullAuths()  { return s_fullEmu.auths; }
uint32_t mfcFullReads()  { return s_fullEmu.reads; }
uint32_t mfcFullWrites() { return s_fullEmu.writes; }
uint32_t mfcFullFails()  { return s_fullEmu.fails; }
void mfcFullUpdate() {
    if (!s_fullActive) return;
    s_units.update();
    s_fullEmu.update();
}

void mfcShellUpdate() {
    if (!s_shellActive) return;
    s_units.update();
    s_detEmu.update();
    // 离开 Active 会话：恢复 CRC / parity 校验（激活帧必须正常处理）
    const auto st = s_detEmu.state();
    if (st != EmulationLayerA::State::Active && s_detEmu.awaiting) {
        s_detEmu.awaiting = false;
        uint8_t aux = 0;
        s_unit.readAuxiliaryDefinition(aux);
        aux &= ~no_crc_rx;
        s_unit.writeAuxiliaryDefinition(aux);
        uint8_t aset = 0;
        s_unit.readSettingsISO14443A(aset);
        aset &= ~no_rx_par;
        s_unit.writeSettingsISO14443A(aset);
    }
}

// ── NTAG 写卡（Type 2 Tag 页写回 + NDEF 自定义写入）──────────
// NTAG21x / MIFARE Ultralight 同族：页式存储、无扇区，写卡逻辑共用。
static bool isNtagFamily(const m5::nfc::a::Type ty) {
    return m5::nfc::a::is_ntag2(ty) || ty == m5::nfc::a::Type::MIFARE_Ultralight ||
           ty == m5::nfc::a::Type::MIFARE_Ultralight_EV1_1 || ty == m5::nfc::a::Type::MIFARE_Ultralight_EV1_2;
}

// 扫当前场里的卡并分类。会临时占一下射频，结束必 deactivate，
// 后续写卡流程自己重新激活。
TgtKind targetDetect(char* tn, unsigned tnl) {
    if (tn && tnl) tn[0] = 0;
    mfcRelease();   // 清残留会话，射频回到读卡模式
    m5::nfc::a::PICC picc{};
    if (!(s_layer.detect(picc, 80) && s_layer.identify(picc))) {
        s_layer.deactivate();
        return TgtKind::None;
    }
    if (tn && tnl) {
        m5::nfc::a::PICC tmp{};
        tmp.type = picc.type;
        tmp.size = 7;   // 库按 size 非 0 才查名字表
        const std::string s = tmp.typeAsString();
        snprintf(tn, tnl, "%s", s.empty() ? "unknown" : s.c_str());
    }
    s_layer.deactivate();
    if (m5::nfc::a::is_mifare(picc.type)) return TgtKind::Classic;
    if (isNtagFamily(picc.type)) return TgtKind::NTAG;
    return TgtKind::Other;
}

// ── NDEF 卡读/写（Type 2 页级自研实现，不依赖库的 ndefWrite）──────
// NTAG 家族：first_user_block 起为 CC(4B) + NDEF TLV。库的 ndefWrite
// 依赖其内部状态机不好定位失败原因，这里全部页级裸读写 + 串口日志。

// NFC Forum URI Record 前缀码表（0x00~0x23）
static const char* const kUriPrefix[36] = {
    "", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:",
    "ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://", "smb://",
    "nfs://", "ftp://", "telnet://", "mailto:", "sms:", "smsto:", "mms:",
    "mmsto:", "market://", "", "", "", "", "", "", "", "", "", "",
    "", "", "", ""};

// 把一条 NDEF 记录转成可显示文本（URI/Text 解码，MIME/未知给标签）。
static void recordToText(const m5::nfc::ndef::Record& rec, char* out, const unsigned olen) {
    out[0] = 0;
    const uint8_t* pay = rec.payload();
    const uint32_t pl  = rec.payloadSize();
    const char* tp     = rec.type();
    unsigned n = 0;
    using TNF = m5::nfc::ndef::TNF;
    if (rec.tnf() == TNF::Wellknown && tp && tp[0] == 'U' && pay && pl >= 1) {
        // URI：首字节是前缀码，后面是剩余字符串
        const char* pre = (pay[0] < 36) ? kUriPrefix[pay[0]] : "";
        n = (unsigned)snprintf(out, olen, "%s", pre);
        for (uint32_t i = 1; i < pl && n + 1 < olen; ++i) out[n++] = (char)pay[i];
        out[n] = 0;
    } else if (rec.tnf() == TNF::Wellknown && tp && tp[0] == 'T' && pay && pl >= 1) {
        // Text：状态字节低 6 位 = 语言码长度，其后是正文
        const uint8_t ll = pay[0] & 0x3F;
        if (1u + ll <= pl)
            for (uint32_t i = 1u + ll; i < pl && n + 1 < olen; ++i) out[n++] = (char)pay[i];
        out[n] = 0;
    } else if (rec.tnf() == TNF::URI && pay && pl) {
        for (uint32_t i = 0; i < pl && n + 1 < olen; ++i) out[n++] = (char)pay[i];
        out[n] = 0;
    } else if (rec.tnf() == TNF::MIMEMedia && tp) {
        if (!strcmp(tp, "application/vnd.wfa.wsc")) snprintf(out, olen, "[WiFi 配置记录]");
        else if (!strcmp(tp, "text/vcard") || !strcmp(tp, "text/x-vcard"))
            snprintf(out, olen, "[电子名片 vCard]");
        else snprintf(out, olen, "[MIME %s]", tp);
    } else if (pl) {
        snprintf(out, olen, "[二进制 %u 字节]", (unsigned)pl);
    }
}

// 一步读卡：型号/UID/容量/锁定位/现有 NDEF 内容
bool ndefReadCard(char* tn, unsigned tnl, char* uidStr, unsigned ul, uint16_t* cap,
                  char* content, unsigned clen, bool* locked) {
    if (tn && tnl) tn[0] = 0;
    if (uidStr && ul) uidStr[0] = 0;
    if (cap) *cap = 0;
    if (content && clen) content[0] = 0;
    if (locked) *locked = false;
    // 复用读卡收录屏同一条健壮激活路径（REQA/WUPA + 完整防碰撞 +
    // reactivate）。此前只 detect+identify，卡在 HALT/激活不全时
    // read4 静默失败 → 卡信息有、内容空白。
    mfcRelease();
    m5::nfc::a::PICC picc{};
    if (!activate(picc)) {
        Serial.println("[NDEF] activate failed: no card");
        return false;
    }
    const bool ntag = isNtagFamily(picc.type);
    if (tn && tnl) {
        m5::nfc::a::PICC tmp{};
        tmp.type = picc.type;
        tmp.size = 7;
        const std::string s = tmp.typeAsString();
        snprintf(tn, tnl, "%s", s.empty() ? "unknown" : s.c_str());
    }
    if (uidStr && ul) {
        int n = 0;
        for (uint8_t i = 0; i < picc.size && i < 10 && n + 2 < (int)ul; ++i)
            n += snprintf(uidStr + n, ul - n, "%s%02X", i ? ":" : "", picc.uid[i]);
    }
    if (cap) *cap = (uint16_t)picc.userAreaSize();
    Serial.printf("[NDEF] card: %s uid=%s cap=%u ndef=%d\n", tn ? tn : "?",
                  uidStr ? uidStr : "?", (unsigned)picc.userAreaSize(), (int)ntag);

    // NTAG21x 物理布局（NXP datasheet）：
    //   页 2 = BCC1 Int LOCK0 LOCK1   页 3 = CC0 CC1 CC2 CC3
    // 旧代码把页 2 的头两字节 BCC1/Int 当成 LOCK0/LOCK1 —— 每张卡的
    // BCC1 都是 UID 校验字节（非 0）、Int 固定 0x48，于是几乎全被误报"已锁定"。
    // 真正的静态锁定位在 pg2[2]=LOCK0、pg2[3]=LOCK1，OTP 置 1 型：
    //   LOCK0 bit4~7 = L4~L7；LOCK0 bit0~3 = BL/CC 块锁（不等于页只读）；
    //   LOCK1 bit0~7 = L8~L15。只有用户页锁位才代表内容写不进去。
    uint8_t pg2[4] = {0}, pg3[4] = {0};
    const bool p2ok = s_layer.read4(pg2, 2);
    s_layer.read4(pg3, 3);
    const bool userPageLocked = p2ok && ((pg2[2] & 0xF0) || pg2[3]);
    if (p2ok && (pg2[2] || pg2[3])) {
        Serial.printf("[NDEF] lock bits: LOCK0=%02X LOCK1=%02X userPageLocked=%d\n",
                      pg2[2], pg2[3], (int)userPageLocked);
    }
    if (userPageLocked && locked) *locked = true;

    // NDEF 内容：走和读卡收录屏（D 键）完全相同的库解析路径
    //（ndefIsValidFormat + ndefRead），记录逐条解码拼接。
    if (ntag && content && clen) {
        bool valid = false;
        if (s_layer.ndefIsValidFormat(valid) && valid) {
            m5::nfc::ndef::TLV msg{};
            if (s_layer.ndefRead(msg) && msg.isMessageTLV()) {
                unsigned used = 0;
                for (auto&& rec : msg.records()) {
                    char piece[128];
                    recordToText(rec, piece, sizeof(piece));
                    if (!piece[0]) continue;
                    const unsigned pl2 = (unsigned)strlen(piece);
                    if (used + (used ? 3 : 0) + pl2 + 1 > clen) break;
                    if (used) { content[used++] = ' '; content[used++] = '|'; content[used++] = ' '; }
                    memcpy(content + used, piece, pl2 + 1);
                    used += pl2;
                }
                Serial.printf("[NDEF] content: %s\n", content);
            } else {
                Serial.println("[NDEF] library ndefRead failed");
            }
        } else {
            Serial.println("[NDEF] not NDEF formatted");
        }
    }
    s_layer.deactivate();
    return ntag;
}

// WFA WSC 属性写入辅助：id(2B) + len(2B) + value

// 存档用户区（页 4 起）原样写回目标卡。家族不符/容量不足直接报错不写。
bool ntagWriteArchive(const Tag& src) {
    if (!src.valid || !src.userLen) {
        strcpy(s_err, "archive empty");
        return false;
    }
    mfcRelease();
    m5::nfc::a::PICC picc{};
    if (!activate(picc)) {
        s_layer.deactivate();
        strcpy(s_err, "target no response");
        return false;
    }
    if (!isNtagFamily(picc.type)) {
        s_layer.deactivate();
        strcpy(s_err, "type mismatch: target not NTAG");
        return false;
    }
    if (picc.userAreaSize() < src.userLen) {
        s_layer.deactivate();
        strcpy(s_err, "target too small");
        return false;
    }
    const uint8_t first = (uint8_t)m5::nfc::a::get_first_user_block(picc.type);
    const uint16_t pages = (src.userLen + 3) / 4;
    for (uint16_t p = 0; p < pages; ++p) {
        // write4 不足 4 字节自动补 0，尾页安全
        if (!s_layer.write4(first + p, src.user + p * 4, 4)) {
            s_layer.deactivate();
            snprintf(s_err, sizeof(s_err), "write failed @page %u", (unsigned)(first + p));
            return false;
        }
    }
    s_layer.deactivate();
    return true;
}

// 激活目标卡（探测→识别→激活），失败设错误并返回 false。
// 写完卡会把卡拿开编辑，按写入时才贴回来 —— 贴卡的瞬间往往还没进场，
// 单次 detect 必然扑空。这里轮询最多 6 秒等卡贴稳（activate 自带
// REQA+WUPA 兜底，能唤醒 HALT 状态的卡），期间界面 toast "请贴卡" 常驻。
static bool ndefActivate(m5::nfc::a::PICC& picc, const char* step) {
    mfcRelease();
    const uint32_t deadline = millis() + 6000;
    for (;;) {
        if (activate(picc)) return true;
        if (static_cast<int32_t>(millis() - deadline) >= 0) break;
        m5::utility::delay(150);
    }
    s_layer.deactivate();
    snprintf(s_err, sizeof(s_err), "%s: 请贴卡后重试", step);
    Serial.printf("[NDEF] %s: no card within 6s\n", step);
    return false;
}

// 把一条记录组装成 NDEF 消息字节（单记录短格式）。kind：0=自动 1=网址
// 2=文本 3=WiFi 4=电话 5=邮件 6=短信 7=名片。返回消息长度，-1=参数错。
static int ndefBuildMsg(const int kind, const char* a, const char* b,
                        uint8_t* msg, const size_t cap) {
    static const struct { const char* p; uint8_t c; } kPres[] = {
        {"https://www.", 0x02}, {"http://www.", 0x01}, {"https://", 0x04},
        {"http://", 0x03}, {"tel:", 0x05}, {"mailto:", 0x06}, {"sms:", 0x10}};
    const char* text = a ? a : "";
    if (!strlen(text)) return -1;

    // URI 记录（well-known 'U'）：前缀码 + 余下字符串，手机碰上去直接识别动作
    auto uriRec = [&](uint8_t code, const char* rest) -> int {
        const int rl = (int)strlen(rest);
        if (rl < 1 || 5 + rl > (int)cap) return -1;
        msg[0] = 0xD1;                    // MB|ME|SR|TNF=1(NFC Forum well-known)
        msg[1] = 0x01;                    // type 长度
        msg[2] = (uint8_t)(1 + rl);       // payload = 前缀码 + rest
        msg[3] = 0x55;                    // 'U'
        msg[4] = code;
        memcpy(msg + 5, rest, rl);
        return 5 + rl;
    };
    // 文本记录（well-known 'T'）：UTF-8 + 语言 "en"
    auto textRec = [&](const char* s) -> int {
        static const char* kLang = "en";
        const int ll = 2, sl = (int)strlen(s);
        if (sl < 1 || 7 + ll + sl > (int)cap) return -1;
        msg[0] = 0xD1;
        msg[1] = 0x01;
        msg[2] = (uint8_t)(1 + ll + sl);
        msg[3] = 0x54;                    // 'T'
        msg[4] = (uint8_t)ll;
        memcpy(msg + 5, kLang, ll);
        memcpy(msg + 7, s, sl);
        return 7 + ll + sl;
    };
    // MIME 记录（TNF=2）：自定义类型，WiFi/名片用
    auto mimeRec = [&](const char* ty, const uint8_t* pay, const size_t pl) -> int {
        const int tyl = (int)strlen(ty);
        if (pl < 1 || pl > 255 || 3 + tyl + pl > (int)cap) return -1;
        msg[0] = 0xD2;                    // MB|ME|SR|TNF=2(MIME)
        msg[1] = (uint8_t)tyl;
        msg[2] = (uint8_t)pl;
        memcpy(msg + 3, ty, tyl);
        memcpy(msg + 3 + tyl, pay, pl);
        return 3 + tyl + (int)pl;
    };
    // WFA WSC 属性写入辅助：id(2B) + len(2B) + value
    auto wscPut = [](uint8_t* w, size_t n, const uint16_t id,
                     const uint8_t* v, const uint16_t len) -> size_t {
        w[n++] = id >> 8;
        w[n++] = id & 0xFF;
        w[n++] = len >> 8;
        w[n++] = len & 0xFF;
        memcpy(w + n, v, len);
        return n + len;
    };

    switch (kind) {
        case 0: {   // 自动：像链接/电话/邮件/短信就用 URI，否则文本
            for (const auto& e : kPres)
                if (!strncmp(text, e.p, strlen(e.p))) return uriRec(e.c, text + strlen(e.p));
            return textRec(text);
        }
        case 1: {   // 网址：没写协议就补 https://
            char full[148];
            if (!strstr(text, "://") && strncmp(text, "www.", 4))
                snprintf(full, sizeof(full), "https://%s", text);
            else
                snprintf(full, sizeof(full), "%s", text);
            for (const auto& e : kPres)
                if (!strncmp(full, e.p, strlen(e.p))) return uriRec(e.c, full + strlen(e.p));
            return uriRec(0x00, full);   // 无前缀码，完整 URL
        }
        case 2:
            return textRec(text);
        case 4: {   // 电话 tel:
            const char* rest = !strncmp(text, "tel:", 4) ? text + 4 : text;
            return uriRec(0x05, rest);
        }
        case 5: {   // 邮件 mailto:地址?subject=主题
            const char* addr = !strncmp(text, "mailto:", 7) ? text + 7 : text;
            char full[148];
            if (b && b[0]) snprintf(full, sizeof(full), "%s?subject=%s", addr, b);
            else           snprintf(full, sizeof(full), "%s", addr);
            return uriRec(0x06, full);
        }
        case 6: {   // 短信 sms:号码?body=正文
            const char* num = !strncmp(text, "sms:", 4) ? text + 4 : text;
            char full[148];
            if (b && b[0]) snprintf(full, sizeof(full), "%s?body=%s", num, b);
            else           snprintf(full, sizeof(full), "%s", num);
            return uriRec(0x10, full);
        }
        case 7: {   // 名片 text/vcard（MIME）
            char full[136];
            snprintf(full, sizeof(full),
                     "BEGIN:VCARD\r\nVERSION:3.0\r\nFN:%s\r\nTEL:%s\r\nEND:VCARD",
                     text, b ? b : "");
            return mimeRec("text/vcard", (const uint8_t*)full, strlen(full));
        }
        case 3: {   // WiFi：WFA WSC credential（MIME），Android 碰到弹"连接 WiFi"
            const bool open = !(b && b[0]);
            const uint8_t ver = 0x10;                       // Version1 = 1.0
            static const uint8_t kAuthOpen[2] = {0x00, 0x01};    // Open
            static const uint8_t kAuthWpa2[2] = {0x00, 0x20};    // WPA2-PSK
            static const uint8_t kEncNone[2]  = {0x00, 0x01};    // -
            static const uint8_t kEncAes[2]   = {0x00, 0x04};    // AES
            const uint8_t* auth = open ? kAuthOpen : kAuthWpa2;
            const uint8_t* enc  = open ? kEncNone  : kEncAes;
            const uint8_t mac[6] = {0};                     // 通配
            uint8_t w[208] = {0};
            size_t wn = wscPut(w, 0, 0x104A, &ver, 1);      // Version1
            // Credential(0x100E) 先在缓冲里展开，算好长度再挂
            uint8_t cred[160] = {0};
            size_t cn = 0;
            cn = wscPut(cred, cn, 0x1045, (const uint8_t*)text, strlen(text));   // SSID
            cn = wscPut(cred, cn, 0x1003, auth, 2);                               // AuthType
            cn = wscPut(cred, cn, 0x100F, enc, 2);                                // EncrType
            if (!open) cn = wscPut(cred, cn, 0x1027, (const uint8_t*)b, strlen(b));  // Key
            cn = wscPut(cred, cn, 0x1020, mac, 6);                                // MAC
            wn = wscPut(w, wn, 0x100E, cred, cn);
            return mimeRec("application/vnd.wfa.wsc", w, wn);
        }
        default:
            return -1;
    }
}

// 按类型写入 NDEF。URI/Text/MIME 全部页级自研写入；CC 未格式化先补 CC；
// TLV 覆盖旧内容（等效清空+写入）。错误信息精确到页号。
bool ndefWriteKind(const int kind, const char* a, const char* b) {
    m5::nfc::a::PICC picc{};
    if (!ndefActivate(picc, "写入")) return false;
    if (!isNtagFamily(picc.type)) {
        s_layer.deactivate();
        strcpy(s_err, "卡片不对应:目标不是NTAG");
        return false;
    }
    const uint8_t first = (uint8_t)m5::nfc::a::get_first_user_block(picc.type);
    const uint16_t cap = (uint16_t)picc.userAreaSize();
    Serial.printf("[NDEF] write kind=%d first=%u cap=%u a=%s b=%s\n",
                  kind, first, cap, a ? a : "", b ? b : "");

    uint8_t msg[232];
    const int ml = ndefBuildMsg(kind, a, b, msg, sizeof(msg));
    if (ml < 0) {
        s_layer.deactivate();
        strcpy(s_err, "内容为空或太长");
        return false;
    }

    // TLV 包裹（0x03 + len + payload + 0xFE）
    uint8_t tlv[240];
    int tn = 0;
    if (ml < 256) { tlv[tn++] = 0x03; tlv[tn++] = (uint8_t)ml; }
    else { tlv[tn++] = 0x03; tlv[tn++] = 0xFF; tlv[tn++] = (uint8_t)(ml >> 8); tlv[tn++] = (uint8_t)(ml & 0xFF); }
    memcpy(tlv + tn, msg, ml);
    tn += ml;
    tlv[tn++] = 0xFE;

    // 容量检查：TLV 起始页 = 第一个用户页，NDEF 区大小 = 用户区
    if (((tn + 3) & ~3) > cap) {
        s_layer.deactivate();
        snprintf(s_err, sizeof(s_err), "内容太长(需%uB 卡%uB)", (unsigned)tn, cap);
        return false;
    }

    // NTAG21x 物理布局：页 2 = BCC1 Int LOCK0 LOCK1（UID 校验 + OTP 锁定位），
    // 页 3 = CC0 CC1 CC2 CC3 = E1 10 (cap/8) 00。
    // 旧代码误用 p2[2]（其实是 LOCK0）判断格式，且补 CC 时往页 2 写了 E1/10，
    // 把 L5/L6/L7/L12 永久锁死 —— 这正是"页5写入失败"的根因。
    // 页 2 含一次性锁定位，任何情况下都不能写；只有页 3 需要时可初始化。
    uint8_t p3[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    const bool ccok = s_layer.read4(p3, 3) && p3[0] == 0xE1;
    if (!ccok) {
        uint8_t w3[4] = {0xE1, 0x10, (uint8_t)(cap / 8), 0x00};
        // 页 3 不在用户区（NTAG 用户区从页 4 起），库 safety 会拒绝，
        // 传 false 仅此处关掉，用于初始化未格式化白卡的 CC。
        if (!s_layer.write4(3, w3, 4, false)) {
            s_layer.deactivate();
            strcpy(s_err, "CC 写入失败@页3");
            return false;
        }
        Serial.printf("[NDEF] CC written: %02X %02X %02X %02X\n", w3[0], w3[1], w3[2], w3[3]);
    }

    // TLV 从第一个用户页开始写（NTAG21x = 页 4），等效"清空旧内容+写入新内容"。
    // 逐页覆盖一旦中途失败会留下"新TLV头+旧数据"的烂尾，看起来像原内容被擦掉。
    // 写入前先备份将被覆盖的用户页，失败时把已改写的页写回。
    const int np = (tn + 3) / 4;
    uint8_t backup[64][4] = {};
    for (int p = 0; p < np; ++p) {
        if (!s_layer.read4(backup[p], first + p)) {
            s_layer.deactivate();
            snprintf(s_err, sizeof(s_err), "备份读失败@%u，未写入", (unsigned)(first + p));
            Serial.printf("[NDEF] backup read page %u FAILED, abort\n", first + p);
            return false;
        }
    }
    for (int p = 0; p < np; ++p) {
        uint8_t pg[4] = {0};
        for (int j = 0; j < 4; ++j)
            if (p * 4 + j < tn) pg[j] = tlv[p * 4 + j];
        if (!s_layer.write4(first + p, pg, 4)) {
            // 失败页本身 NAK 未改动；只回滚前面已成功写入的 p 页。
            // 库 ntag_write_page 只等 5ms ACK、页间无延时，连续写会因 EEPROM
            // 未写完而偶发 NAK —— 写入和回滚都要留 5ms 给芯片编程。
            int restored = 0;
            for (int q = 0; q < p; ++q) {
                if (s_layer.write4(first + q, backup[q], 4)) ++restored;
                m5::utility::delay(5);
            }
            s_layer.deactivate();
            if (p == 0) {
                snprintf(s_err, sizeof(s_err), "页写入失败@起始页，未改动");
            } else if (restored == p) {
                snprintf(s_err, sizeof(s_err), "页写入失败@%u，原内容已回滚", (unsigned)(first + p));
            } else {
                snprintf(s_err, sizeof(s_err), "页写入失败@%u，回滚成功%d/%d页，原内容可能损坏",
                         (unsigned)(first + p), restored, p);
            }
            Serial.printf("[NDEF] write4 page %u FAILED, rollback %d/%d\n",
                          first + p, restored, p);
            return false;
        }
        // 给 NTAG EEPROM 编程留时间，避免连续写页中途 NAK
        m5::utility::delay(5);
    }
    Serial.printf("[NDEF] wrote %d pages, tlv=%d bytes OK\n", np, tn);
    s_layer.deactivate();
    return true;
}

// 自动类型写入（兼容接口）：像网址/tel/mailto/sms 就 URI 记录，否则文本
bool ndefWriteText(const char* text) { return ndefWriteKind(0, text, ""); }

// 清空 NDEF：写空 TLV（03 00 FE），CC 保留
bool ndefErase() {
    m5::nfc::a::PICC picc{};
    if (!ndefActivate(picc, "清空")) return false;
    if (!isNtagFamily(picc.type)) {
        s_layer.deactivate();
        strcpy(s_err, "卡片不对应:目标不是NTAG");
        return false;
    }
    const uint8_t first = (uint8_t)m5::nfc::a::get_first_user_block(picc.type);
    const uint8_t pg[4] = {0x03, 0x00, 0xFE, 0x00};   // 空 NDEF TLV
    const bool ok = s_layer.write4(first, pg, 4);
    s_layer.deactivate();
    if (!ok) {
        snprintf(s_err, sizeof(s_err), "清空失败@页%u(可能已锁定)", (unsigned)first);
        Serial.printf("[NDEF] erase write4 page %u FAILED\n", first);
    }
    return ok;
}

}  // namespace nfc

// 库错误路径钩子（lib 中 extern 全局声明；必须定义在全局作用域，勿卷入命名空间）：
// 密文帧 {nr,ar} 的 parity 被 crypto1 加密 → 硬件 parity 校验必报错 →
// 库错误路径调用本钩子 → 抓取硬件剥离 parity 后的干净 8 数据字节。
bool caplab_det_err_hook(const uint8_t* data, uint16_t len) {
    if (nfc::s_fullEmu.onErrorFrame(data, len)) return true;
    return nfc::s_detEmu.onErrorFrame(data, len);
}
