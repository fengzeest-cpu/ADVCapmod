// NFC 读卡（Cap CC1101 的 ST25R3916 半边）
//
// 走 m5stack 官方 M5Unit-NFC：SPI mode 1、10MHz、CS=G6、IRQ=G4。
// 与 CC1101 共用同一组 SPI 线，所以只在 NFC 界面里动它，别和 Sub-GHz 同时跑。
#pragma once
#include <stdint.h>

namespace nfc {

struct Card {
    bool present = false;
    char uid[20] = "";
    char type[26] = "";
    uint16_t atqa = 0;
    uint8_t sak = 0;
    uint16_t blocks = 0;
    bool ndefCapable = false;
    bool ndefTried = false;
    char ndef[56] = "";
};

bool begin();          // 上电检测，只需一次
bool ready();
bool recover();        // 芯片卡死时重新初始化（保留已配置的 SPI 与参数）
const char* lastError();

uint8_t idType();      // ST25R3916 的 5bit IC 型号码，正常是 5
uint8_t idRev();       // 3bit 版本号，rev 3.1 时为 2
bool idOk();           // 型号码读对了才算芯片真的在线

bool scan(Card& c);    // 探测 + 识别（读完立即去激活）
bool scanA(Card& c);   // 只扫 NFC-A，不试 ISO15693；高频轮询用
bool scanV(Card& c);   // 手动扫 ISO15693（会临时切芯片模式再切回）

// Type B 探测（身份证/社保卡等）。只检测、不做任何读写/破解动作。
struct CardB {
    bool present = false;
    bool idCard  = false;       // ATQB Application Data 指纹命中二代证特征
    char pupi[9]  = "";         // PUPI 4 字节 hex（Type B"卡号"，伪唯一）
    char atqb[23] = "";         // 完整 ATQB 11 字节 hex（pupi+appdata+protocol）
};
bool scanB(CardB& out);         // 手动/低频探测（会临时切芯片模式再切回）
bool readNdef(Card& c);// 重新激活并读首条 NDEF

// ── 卡模拟（NFC-A / Type 2 Tag）──────────────────────────
// 让 Cardputer 装成一张 NTAG213，手机碰上去读到我们编的 NDEF。
//
// 能力边界（库的限制，不是硬件限制）：
//   支持 NTAG203/210/212/213/215/216、MIFARE Ultralight  ← NDEF 标签，手机可读
//   不支持 MIFARE Classic / DESFire / CPU 卡            ← 缺 Crypto1 与密钥认证，
//                                                         所以老门禁卡模拟不了
enum class EmuState : uint8_t { Off, Waiting, Ready, Active, Error };

bool emuStart();                 // 开始模拟（用当前的 UID / 内容）
void emuStop();                   // 停止并交还给读卡模式
void emuUpdate();                 // 主循环里必须调用
bool emuRunning();
EmuState emuState();
const char* emuStateName();
uint16_t emuHits();               // 被读卡器"贴"了几次（会话数，不是帧数）
uint32_t emuFrames();             // 累计收到的帧数，只用于调试
uint32_t emuSession();            // 每次 emuStart() 自增，用来判断"这是新一次模拟"
const char* emuUidText();         // "04:xx:xx:xx:xx:xx:xx"
const char* emuContentText();     // 当前写进标签的内容
bool emuSetContent(const char* text);   // 换内容（自动识别 URL / 纯文本）
void emuCycleContent();           // 在几套预设之间切换
bool emuSetUid(const char* hex);  // 14 位十六进制
void emuRandomUid();
void emuDump();                   // 把芯片里的 passive-target 内存读回来打印

// ── 标签克隆（读一张真卡 → 照原样模拟）─────────────────
// Type 2 Tag（NTAG21x / MIFARE Ultralight）的存储是扁平页，
// 用户区可以原样搬回来，配上同样的 UID 就是完整克隆。
//
// 做不到的：MIFARE Classic / DESFire / CPU 卡。
//   - Classic 缺 Crypto1，扇区数据根本读不出来；
//   - 而且模拟层 begin() 明确只接受 NTAG2 与 Ultralight。
struct Tag {
    bool valid = false;
    uint8_t typeCode = 0;       // m5::nfc::a::Type 的底层值
    uint8_t uidLen = 0;
    uint8_t uid[10] = {0};
    uint16_t atqa = 0;
    uint8_t sak = 0;
    uint16_t userLen = 0;       // 用户区字节数
    uint8_t user[888] = {0};    // 用户区原始数据（NTAG216 上限）
};

bool supported(const Tag& t);   // 这张卡的类型能不能被模拟
bool cloneRead(Tag& t);         // 读卡并导出完整内容（串口用，内部重试 6 轮）
bool clonePoll(Tag& t);         // 单次握手：选卡+读全片一步完成，失败立即返回
bool cloneApply(const Tag& t);  // 让模拟目标变成这张卡
const Tag& cloneCurrent();      // 当前正在模拟的克隆卡
bool cloneActive();             // 当前模拟目标是不是克隆卡（而非内置 NDEF）
void cloneClear();              // 回到内置 NDEF

bool cloneSave();               // 把当前克隆卡存进卡库并记为"当前"
bool cloneLoad();               // 从 NVS 恢复上次选中的那张
bool cloneStored();
void cloneDisable();            // 退出克隆模式但保留存档
bool cloneRestore();            // 开机时恢复上次的克隆模式

// ── 卡库：读过的卡都留着，随时切 ──────────────────────
// 每张 Tag 约 900 字节（用户区 888 B 占大头），8 张 ≈ 7.3 KB。
// NVS 分区 24 KB，装得下；RAM 也够（当前只用了 45 KB / 327 KB）。
constexpr int kLibMax = 8;

int libCount();
const Tag* libGet(int i);       // 越界或不存在的槽返回 nullptr
int libCurrent();               // 当前模拟的是第几张，-1 = 内置 NDEF
int libIndexOf(const Tag& t);   // 按 UID 找，没有返回 -1
int libAdd(const Tag& t);       // 同 UID 覆盖，否则追加；返回索引，满了返回 -1
bool libSelect(int i);          // 切到第 i 张（会重建内存）
bool libRemove(int i);
bool libPersist();              // 整个库写回 NVS
bool libLoad();                 // 从 NVS 读回，兼容旧的单卡存档

// 单卡快照：验证"删光重启"这类破坏性行为时用来兜底。
// 只存当前选中那一张（≈900 B），NVS 里放得下，比整个库备份省一半空间。
bool libBackupCurrent();        // 把当前选中那张存到备份槽
bool libRestoreBackup();        // 把备份槽写回卡库（同 UID 覆盖或追加）
bool libHasBackup();

// ── MIFARE Classic 原子操作（mfc 引擎用）─────────────────
// 这些函数把 NFCLayerA / ST25R3916 的细节挡在 nfc_reader.cpp 里，
// 外面的 mfc 模块只跟普通 C 类型打交道。
bool mfcSelect();               // 选卡并确认是 Classic；失败返回 false
bool mfcReseat();               // 认证失败后把卡唤回 READY 并重新选中
void mfcRelease();              // 交还射频（HLTA + 清活动卡）
bool mfcInfo(uint8_t& typeCode, uint16_t& atqa, uint8_t& sak,
             uint8_t& sectors, uint8_t& blocks,
             char* uid, unsigned uidLen, char* type, unsigned typeLen);
bool mfcAuthA(uint8_t block, const uint8_t key[6]);
bool mfcAuthB(uint8_t block, const uint8_t key[6]);
bool mfcRead(uint8_t block, uint8_t out[16]);         // 需先认证
bool mfcWrite(uint8_t block, const uint8_t in[16]);   // 需先认证；trailer 也能写

// ── CPU 卡（ISO 14443-4）APDU 通道（银行卡 / 交通联合公交卡用）──────
// cpuActivate 扫卡并完成 RATS/ATS 激活，之后用 cpuApdu() 交流；
// 层内已含 I-block 链接 / R-block / 61xx GET RESPONSE 处理（IsoDEP）。
bool cpuActivate(char* uid, unsigned uidLen, uint16_t* atqa, uint8_t* sak, bool* t4);
bool cpuApdu(uint8_t* rx, uint16_t* rxLen, const uint8_t* cmd, uint16_t cmdLen);
void cpuRelease();              // HLTA + 清活动卡

const char* tagTypeName(uint8_t typeCode);
uint8_t typeCodeNTAG213();      // 外部造 Tag 时用，免得为了一个枚举去 include 库头
const char* cloneSummary();     // 给界面用的一行摘要
bool cloneSelfTest();           // 用合成数据把 apply→拼内存→模拟→NVS 全走一遍

// ── NTAG 写卡（Type 2 Tag 页写回 + NDEF 自定义写入）────────
// 写卡前先 targetDetect 做类型匹配：载入的是 NTAG 存档，贴上来的却
// 是 Classic（或反过来）时直接报"卡片不对应"，不硬写。
enum class TgtKind : uint8_t { None, NTAG, Classic, Other };
// 扫当前场里的卡，返回家族并把型号名（如 "NTAG215"）拷进 typeName
TgtKind targetDetect(char* typeName, unsigned typeLen);

// NDEF 写卡屏的"先读卡"：一步读出卡信息 + 现有 NDEF 内容 + 锁定状态。
// 返回 true = NTAG 家族（内容可能为空）；false = 没卡或非 NTAG
// （型号名仍会拷出，界面据此提示"卡片不对应"）。
// content 输出现有内容文本（URI 展开全链接 / Text 原文 / "[二进制N字节]"，
// 空 = 空白卡）；locked 输出锁定位是否置位（置位卡不可写）。
bool ndefReadCard(char* typeName, unsigned typeLen, char* uidStr, unsigned uidLen,
                  uint16_t* cap, char* content, unsigned clen, bool* locked);

// 把文本写成 NDEF：内容像网址/tel/mailto/sms 就自动用 URI 记录，否则文本
// 记录。CC 未格式化会先补 CC；TLV 整体覆盖旧内容（等效清空+写入）。
// 页级自研写入，错误信息精确到页号（串口 [NDEF] 有完整过程日志）。
bool ndefWriteText(const char* text);

// 按类型写入 NDEF（kind 对应界面类型按钮：0=自动 1=网址 2=文本 3=WiFi
// 4=电话 5=邮件 6=短信 7=名片）。双字段类型用 a/b 传入（WiFi a=SSID b=密码
// 空则开放网络；邮件 a=地址 b=主题；短信 a=号码 b=正文；名片 a=姓名 b=电话）。
// WiFi 用 WFA WSC MIME 记录（手机碰了弹"连接 WiFi"），名片用 text/vcard。
bool ndefWriteKind(int kind, const char* a, const char* b);

// 清空 NDEF：写空 TLV（03 00 FE），CC 保留。
bool ndefErase();

// 把 NTAG 存档的用户区（页 4 起）原样写回贴在背面的目标卡（克隆）。
// 内部再验一次家族与容量；页数多时约 1~2 秒。
bool ntagWriteArchive(const Tag& src);

// ── Phase 0：parity 透传可行性验证（读卡器侧 Darkside 前置实验）──
// nfc emutest [1|2|3]：
//   1 = 基线：普通 parity（硬件自动处理），收帧只打印
//   2 = no_rx_par=1：看 FIFO 是否把 parity 位并进接收数据流（关键实验）
//   3 = no_tx_par=1：手工 9-bit 打包应答，看标准读卡器能否解码
// 用手机 NFC（NFC Tools）当读卡器贴上来即可，输出全在串口。
bool emuTest(uint8_t variant);
void emuRegDebug();   // Phase 0 诊断：读芯片射频/被动目标寄存器  // 返回 false = 配置/进入模拟失败

// ── 读卡器侧密钥采集（Detect Reader / MfKey32）────────────────
// 模拟 Classic 卡让读卡器反复认证，收集 {nt, {nr}, {ar}} 密文对，
// 用 mfkey32 数学恢复读卡器正在用的密钥（Flipper "Extract MF Keys" 同原理）。
struct DetectPair {
    uint32_t cuid;
    uint8_t  sector;
    char     key;  // 'A' / 'B'
    uint32_t nt0, nr0, ar0;
    uint32_t nt1, nr1, ar1;
};

// 单次认证会话（AUTH nt + {nr,ar} + 加密 parity 字节），PC 端真值校验用
struct DetSession {
    uint8_t  sector;
    char     key;
    uint32_t nt, nr, ar;
    uint8_t  par;  // {nr,ar} 帧的加密 parity 字节；0xFF = 本次未捕获到
};

// 阻塞采集 seconds 秒。uid 为 4 字节模拟卡 UID（=CUID，密钥恢复必须与读卡器看到的一致）。
// 返回是否收集到至少一对。串口实时打印 Flipper 同款日志行。
bool mfcDetectRun(uint32_t seconds, const uint8_t uid[4]);

// 取采集结果（solve 用）
const DetectPair* mfcDetectPairs(uint16_t& count);

// 取会话列表（含 parity 字节，PC 端独立校验用）
const DetSession* mfcDetectSessions(uint16_t& count);
// PT 内存回读（16 字节：UID/ATQA/SAK——硬件防冲突实际应答的内容）
const uint8_t* mfcDetectPtUid();

// 采集结果写 SD（/caplab/mfc_cap.txt，覆盖写）
bool mfcDetectSaveSD();
// 自动求解全部 pair：按 (扇区,键类型) 分组逐组求解，过程/密钥写 SD
// （/caplab/mfc_key.txt）。屏幕/串口实时进度。返回是否解出至少一把密钥。
bool mfcDetectAutoSolveSD();

// 求解结果密钥（每 (扇区,键类型) 一把）
struct DetKeyOut {
    uint8_t sector;
    char    key;   // 'A' / 'B'
    uint8_t k[6];
};
const DetKeyOut* mfcDetectKeys(uint16_t& count);
// 把解出的密钥注入 mfc 读卡引擎（card() 位图）+ 内存字典，
// 之后 NFC 页读真卡/写卡直接可用。返回注入把数。
int  mfcDetectInjectKeys();
uint32_t mfcDetectAuthCount();   // 本轮收到的 AUTH 总数（诊断用）
uint32_t mfcDetectNrArCount();   // 本轮收到的 {nr,ar} 帧总数（诊断用）
void mfcDetectDbg(bool on);      // 帧级诊断日志开关

// 求解器闭环自测：内置已知密钥合成密文对 → 求解 → 比对
bool mfcDetectSelfTest();

// ── Classic UID 壳模拟（卡片模拟页加载 mfc 存档时用）────────────
// 用存档里的 UID/ATQA/SAK 走 PT 内存伪装（硬件防冲突自动应答），
// AUTH 帧软件应答并继续顺带采集握手。Classic 1K 数据区无法在 524B
// PT 内存上完整模拟 —— 这是 UID 级壳模拟，验 UID 的门禁可通。
bool mfcShellStart(const uint8_t uid[4]);
void mfcShellStop();
bool mfcShellRunning();
void mfcShellUpdate();   // 主循环高频调用（同 emuUpdate 地位）
bool mfcShellActiveSession();   // 真实状态：读卡器会话是否激活（界面显示用）

// ── MIFARE Classic 完整模拟（Crypto1 认证 + 扇区数据）────────────
// 数据源是 mfc::card() 的 4096B 数据区 + 每扇区密钥，必须与壳模拟互斥。
// AUTH A/B 走真 3-pass Crypto1；认证后读卡器的 READ/WRITE 从数据区应答。
// 目前不支持值块 INC/DEC/RESTORE/TRANSFER（回 NACK）。
bool mfcFullStart(const uint8_t uid[4]);
void mfcFullStop();
bool mfcFullRunning();
bool mfcFullActiveSession();
uint32_t mfcFullAuths();
uint32_t mfcFullReads();
uint32_t mfcFullWrites();
uint32_t mfcFullFails();
void mfcFullUpdate();           // 主循环高频调用

}  // namespace nfc
