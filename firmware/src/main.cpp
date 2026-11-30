// Cardputer-Adv + Cap CC1101 (U219)
// Sub-GHz 学习 / 重放 / 频谱 + NFC 读卡
//
// 交互（全中文界面，统一一套键）：
//   ENTER 确认/主操作   空格 开始/停止   ; . 上下/翻页   ESC 返回(左上角` 或 OPT)   DEL 删除/退格   1-8 菜单直选
//   各屏专用键都写在屏幕底部，帮助屏有完整对照表
// 串口：help 查看调试命令（snap 可把屏幕内容回传到电脑）

#include <M5Cardputer.h>
#include <Preferences.h>
#include <esp_log.h>
#include <esp_system.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "cfg.h"
#include "ui.h"
#include "i18n.h"
#include "cc1101_cap.h"
#include "capture.h"
#include "kbpoll.h"
#include "nfc_reader.h"
#include "mfkey32.h"
#include "mfc.h"
#include "cpu_card.h"

CapCC1101 rf;

// ── 全局状态 ─────────────────────────────────────────────
enum Screen : uint8_t { SCR_MENU, SCR_CAPTURE, SCR_SCAN, SCR_NFC, SCR_EMU, SCR_DET, SCR_NDEFW, SCR_INFO, SCR_HELP, SCR_MFC, SCR_CPU };
constexpr int MENU_N = 8;

static Screen  screen = SCR_MENU;
static Screen  helpFrom = SCR_MENU;   // 按 H 之前的屏，ESC / 再按 H 原路返回
static uint8_t menuSel = 0;
static CapBand band = BAND_433;
static bool    txAllowed = false;
static uint32_t lastFrame = 0;
static char g_lastKey[24] = "-";
static PollKeyboardReader* g_kb = nullptr;   // 自建轮询式键盘读取器（见 kbpoll.cpp）

// 频谱
static constexpr int SCAN_CH = 16;
static int8_t  scanVal[SCAN_CH];
static int8_t  scanPeak[SCAN_CH];
static int8_t  scanTop = -120;
static bool    scanRun = true;
static uint16_t scanIdx = 0;
static uint32_t scanAt = 0;

// NFC
static nfc::Card card;
enum NfcState : uint8_t { NFC_IDLE, NFC_SCANNING, NFC_FOUND, NFC_ERROR };
static NfcState nfcSt = NFC_IDLE;
static uint32_t nfcAt = 0;

// 收录模式：常驻等卡，不超时、不误报 no card。
// 主循环每 180ms 做一次「选卡 + 读全片」的单次握手，读到就自动收录。
// 用户不贴卡就一直等（贴卡找位置本来就要时间），ENTER/空格/ESC 随时退出。
static bool cloneArmed = false;
static uint32_t cloneScanAt = 0;
static uint32_t cloneTries = 0;
static uint8_t nfcMisses = 0;   // 连续扫描落空次数，用来触发芯片重初始化
static nfc::CardB s_bcard;      // 最近一次 Type B 探测结果（身份证等）
static uint8_t  s_bCnt  = 0;    // A 扫描落空计数，攒够 4 次做一次 Type B 探测
static uint8_t  s_bMiss = 0;    // Type B 连续落空，攒够 2 次清显示

// 卡库列表（EMULATE 屏按 L 打开）
static bool libOpen = false;
static int libSel = 0;
static int libTop = 0;
static bool libDelAsk = false;   // 删卡前的一次确认
// MFC 存档也进卡库列表：排在内置 Tag 库后面，选中即 Classic 壳模拟
static char mfcLibNames[8][40];
static int  mfcLibN = 0;
static int libTotal() { return nfc::libCount() + mfcLibN; }
static uint8_t emuKind = 0;   // 卡库当前选中的存档类型：0=无 1=NTAG 2=Classic（W 写卡按此分流）

// "12:34:56:78" / "123456 78" 之类混合格式 → 字节序列，返回解析出的字节数
static int parseUidHex(const char* s, uint8_t out[], int max) {
    int n = 0;
    while (*s && n < max) {
        if (!isxdigit((unsigned char)*s)) { s++; continue; }
        if (!isxdigit((unsigned char)s[1])) break;
        char h[3] = {s[0], s[1], 0};
        out[n++] = (uint8_t)strtol(h, nullptr, 16);
        s += 2;
    }
    return n;
}

// sub-GHz 存档列表（CAPTURE 屏按 L 打开）
static bool subLibOpen = false;
static int subLibSel = 0;
static int subLibTop = 0;
// 删除前的一次确认：按 D 先进入这个状态，ENTER 才真删，其它键取消
static bool subDelAsk = false;
static uint32_t delSwallowUntil = 0;   // 取消确认后短暂吞掉 DEL，免得把列表一起关掉

// 从列表载入的那条存档的名字（采集页显示，免得几条信号分不清）
static char capLabel[24] = "";

// 名字里可能有非 ASCII 字节（从电脑上写进去的），那种就走中文字模
static bool hasHighByte(const char* s) {
    for (; *s; s++) if ((unsigned char)*s >= 0x80) return true;
    return false;
}

// 按「字符」截断（UTF-8 多字节算一个），别把汉字切成半个字节
static void cutUtf8(char* s, int maxChars) {
    int cnt = 0;
    for (char* p = s; *p;) {
        unsigned char u = (unsigned char)*p;
        if (cnt == maxChars) { *p = 0; return; }
        p += (u < 0x80) ? 1 : (u < 0xE0 ? 2 : (u < 0xF0 ? 3 : 4));
        cnt++;
    }
}

// 存枚举而不是字符串指针：全局数组只初始化一次，缓存指针会让切语言后菜单不更新。
// 菜单顺序：功能在前，系统信息 / 操作帮助放最后（用户要求后移）
static const i18n::Str MENU_LABEL[MENU_N] = {
    i18n::S_MENU_CAPTURE, i18n::S_MENU_SCAN,    i18n::S_MENU_NFC,
    i18n::S_MENU_EMU,     i18n::S_MENU_DET,     i18n::S_MENU_NDEF,
    i18n::S_MENU_INFO,    i18n::S_MENU_HELP};
static const i18n::Str MENU_SUB[MENU_N] = {
    i18n::S_SUB_CAPTURE,  i18n::S_SUB_SCAN,     i18n::S_SUB_NFC,
    i18n::S_SUB_EMU,      i18n::S_SUB_DET,      i18n::S_SUB_NDEF,
    i18n::S_SUB_INFO,     i18n::S_SUB_HELP};

static int batPct() {
    int b = (int)M5.Power.getBatteryLevel();
    if (b < 0) b = 0;
    if (b > 100) b = 100;
    return b;
}

// ── 设置持久化 ───────────────────────────────────────────
static void loadSettings() {
    Preferences p;
    if (!p.begin("app", true)) return;
    band = (CapBand)p.getUChar("band", BAND_433);
    if (band > BAND_915) band = BAND_433;
    txAllowed = p.getBool("tx", false);
    i18n::setEn(p.getBool("en", false));   // 界面语言跨重启保留
    p.end();
}

static void saveSettings() {
    Preferences p;
    if (!p.begin("app", false)) return;
    p.putUChar("band", (uint8_t)band);
    p.putBool("tx", txAllowed);
    p.putBool("en", i18n::isEn());
    p.end();
}

// G：任意界面一键切中英。只改语言标志并立刻重绘，不碰 RF / 模拟 / 收录状态。
static void toggleLang() {
    i18n::setEn(!i18n::isEn());
    saveSettings();
    ui::toast(T(S_LANG_TOAST), cfg::ACCENT);
    // 不在这里强制 render：主循环 33ms 内会重绘，避免为前向声明绕一圈
}

// ── 启动画面 ─────────────────────────────────────────────
// 极简：满屏只有软件名，6 层挤出做立体字（深棕→亮橙），金橙顶面 + 深色描边加粗。
// 做法：先在离屏子画布上画整组立体字，再整体 2 倍放大贴回主画布
// （Font4 在 240 宽屏上只有约 20px 高，直接画太小；放大后字高约 40px）。
// 放不下时按宽度自适应缩小倍数，保证不出屏。
// 注意：量宽必须用 Font4 本身（ui::width 固定按 Font0 量，这里不能用，居中会算错）。
static void drawSplash(const char* status) {
    (void)status;   // 极简画面不再显示状态/版本号
    ui::clear(cfg::BG);

    const char* title = "ADVCapmod";
    constexpr int kFontH = 26;   // Font4 字高
    constexpr int kPad   = 8;    // 挤出 6px + 描边 1px 的余量

    M5Canvas spr(&ui::canvas);
    spr.setFont(&fonts::Font4);
    spr.setTextDatum(textdatum_t::top_left);
    const int sw = spr.textWidth(title) + kPad;
    const int sh = kFontH + kPad;
    spr.createSprite(sw, sh);
    spr.fillSprite(cfg::BG);

    const int bx = kPad / 2, by = kPad / 2;
    // 侧面 6 层：最远最深棕 → 最近亮橙，逐层向右下收 1px
    static const uint16_t side[6] = {
        cfg::rgb(54, 20, 0), cfg::rgb(78, 29, 0), cfg::rgb(107, 43, 0),
        cfg::rgb(143, 61, 0), cfg::rgb(184, 90, 0), cfg::rgb(224, 128, 0)
    };
    for (int i = 0; i < 6; ++i) {
        const int d = 6 - i;
        spr.setTextColor(side[i]);
        spr.drawString(title, bx + d, by + d);
    }
    // 顶面描边：四面各偏 1px 画深色，把笔画撑粗、边缘收干净
    spr.setTextColor(cfg::rgb(90, 40, 0));
    spr.drawString(title, bx - 1, by);
    spr.drawString(title, bx + 1, by);
    spr.drawString(title, bx, by - 1);
    spr.drawString(title, bx, by + 1);
    // 金橙顶面
    spr.setTextColor(cfg::rgb(255, 194, 102));
    spr.drawString(title, bx, by);

    // 优先 2 倍；超宽就按屏幕宽度自适应（窄屏不至于溢出）
    // 注意：pushRotateZoom 的 (x,y) 是贴图【中心点】落点（LGFXBase.cpp
    // push_image_rotate_zoom 把精灵 pivot 映射到 dst_x/dst_y），不是左上角，
    // 所以这里传屏幕正中，不能传左上角坐标，否则整体偏出屏幕。
    float z = 2.0f;
    if ((int)(sw * z) > cfg::W) z = (float)cfg::W / sw;
    spr.pushRotateZoom(&ui::canvas, cfg::W / 2.0f, cfg::H / 2.0f, 0.0f, z, z);
    spr.deleteSprite();
    ui::commit();
}

// ── 菜单 ─────────────────────────────────────────────────
// 行高还原为原始 17px（一屏 6 行）；菜单项超过 6 个时窗口滚动，
// 后续加蓝牙 / WIFI 直接往后追加 MENU 表即可，不用再压高度。
static int menuTop = 0;   // 滚动窗口起点

static void drawMenu() {
    ui::clear(cfg::BG);
    ui::statusBar(T(S_SB_MAIN), txAllowed ? T(S_TX_UNLOCKED) : T(S_TX_LOCKED), rf.present(), nfc::ready(), batPct());

    constexpr int kPer = 6;
    if (menuTop > MENU_N - kPer) menuTop = (MENU_N > kPer) ? MENU_N - kPer : 0;
    if (menuTop < 0) menuTop = 0;
    if (menuSel < menuTop) menuTop = menuSel;
    if (menuSel >= menuTop + kPer) menuTop = menuSel - kPer + 1;

    for (int i = menuTop; i < menuTop + kPer && i < MENU_N; i++) {
        const int y = 17 + (i - menuTop) * 17;
        bool sel = (i == menuSel);

        if (sel) {
            ui::panel(3, y, 234, 16, cfg::SURFACE2, cfg::LINE, 4);
            ui::fill(5, y + 3, 3, 10, cfg::ACCENT);
        }

        ui::canvas.fillRoundRect(13, y + 1, 14, 14, 3, sel ? cfg::ACCENT : cfg::SURFACE);
        if (!sel) ui::canvas.drawRoundRect(13, y + 1, 14, 14, 3, cfg::LINE);
        ui::setFont(&fonts::Font0);
        {
            char num[2] = {(char)('1' + i), 0};
            int w = ui::width(num);
            ui::text(13 + (14 - w) / 2, y + 4, sel ? cfg::INK : cfg::MUTED, num);
        }

        ui::cn(33, y + 1, sel ? cfg::TEXT : cfg::MUTED, TV(MENU_LABEL[i]));
        ui::cn(126, y + 2, sel ? cfg::ACCENT : cfg::DIM, TV(MENU_SUB[i]));
    }

    // 滚动指示：还有上/下页时在右缘画小三角
    if (menuTop > 0)
        ui::canvas.fillTriangle(230, 22, 236, 22, 233, 18, cfg::MUTED);
    if (menuTop + kPer < MENU_N)
        ui::canvas.fillTriangle(230, 112, 236, 112, 233, 116, cfg::MUTED);

    ui::hintPair(T(S_HINT_MENU_L), T(S_HINT_MENU_R));
}

// ── 操作帮助 ─────────────────────────────────────────────
// 键位对照表集中在下面两个数组里，加新键只要加一行；存枚举不存翻译指针，
// 切语言即时生效。两列各 6 行 = 一页 12 条，超过就翻页（; 上 / . 下）。
struct HelpItem { const char* key; i18n::Str desc; };
static const HelpItem HELP_GEN[] = {
    {"H",     i18n::S_H_HELP},       // 随时帮助
    {"ENTER", i18n::S_H_CONFIRM},    // 确认
    {"SPACE", i18n::S_H_ONOFF},      // 开始 / 停止
    {";  .",  i18n::S_H_UPDOWN},     // 上下选 / 翻页
    {"ESC",   i18n::S_H_BACK},       // 返回（左上角 ` 或 OPT）
    {"DEL",   i18n::S_H_BACKSPACE},  // 删除 / 退格
    {"1 - 8", i18n::S_H_DIRECT},     // 菜单直选 / 频段
    {"G",     i18n::S_H_LANG},       // 中英切换
    {"TAB",   i18n::S_H_TAB},        // 换按钮
};
static const HelpItem HELP_APP[] = {
    {"K",   i18n::S_MENU_DET},    // 密钥提取
    {"L",   i18n::S_H_LIB},       // 卡库
    {"D",   i18n::S_H_DEL},       // 删除
    {"B",   i18n::S_H_BUILTIN},   // 内置卡
    {"N  U", i18n::S_H_CONTENT},  // 内容 / UID
    {"R  C", i18n::S_H_REPLAY},   // 重放 / 清空
    {"T",   i18n::S_H_TX},        // 发射开关
    {"W",   i18n::S_HK_WRITE},    // 写卡
    {"E",   i18n::S_HK_FULL},     // Classic 完整模拟（MFC 页）
    {"M",   i18n::S_H_CRACK},     // 破解密钥
};
static const int HELP_GEN_N = (int)(sizeof(HELP_GEN) / sizeof(HELP_GEN[0]));
static const int HELP_APP_N = (int)(sizeof(HELP_APP) / sizeof(HELP_APP[0]));
static const int HELP_ROWS  = 6;
static int helpPage = 0;
static int helpPages() {
    const int g = (HELP_GEN_N + HELP_ROWS - 1) / HELP_ROWS;
    const int a = (HELP_APP_N + HELP_ROWS - 1) / HELP_ROWS;
    return g > a ? g : a;
}

static void drawHelp() {
    ui::clear(cfg::BG);
    ui::statusBar(T(S_MENU_HELP), T(S_SB_KEYS), rf.present(), nfc::ready(), batPct());

    ui::cn(6, 19, cfg::ACCENT, T(S_COL_GLOBAL));
    ui::cn(124, 19, cfg::ACCENT, T(S_COL_APP));
    ui::canvas.drawFastHLine(6, 33, 228, cfg::LINE);

    const int pages = helpPages();
    if (helpPage >= pages) helpPage = 0;
    const int start = helpPage * HELP_ROWS;
    for (int i = 0; i < HELP_ROWS; ++i) {
        const int y = 36 + i * 13;
        const int gi = start + i;
        if (gi < HELP_GEN_N) {
            ui::cn(6, y, cfg::TEXT, HELP_GEN[gi].key);
            ui::cn(58, y, cfg::MUTED, TV(HELP_GEN[gi].desc));
        }
        const int ai = start + i;
        if (ai < HELP_APP_N) {
            ui::cn(124, y, cfg::TEXT, HELP_APP[ai].key);
            ui::cn(160, y, cfg::MUTED, TV(HELP_APP[ai].desc));
        }
    }

    ui::textfRight(234, 19, cfg::MUTED, "%d/%d", helpPage + 1, pages);
    ui::hintPair(T(S_HINT_HELP_L), T(S_HINT_HELP_R));
}

// ── 采集 ─────────────────────────────────────────────────
static void drawWave(int x, int y, int w, int h) {
    ui::panel(x, y, w, h, cfg::SURFACE, cfg::LINE, 3);
    const auto& d = capture::data();
    if (!d.n) {
        ui::setFont(&fonts::Font0);
        ui::cn(x + 8, y + h / 2 - 7, cfg::DIM, T(S_NO_SIGNAL));
        return;
    }

    uint16_t mx = 1;
    for (uint16_t i = 0; i < d.n; i++)
        if (d.dur[i] > mx) mx = d.dur[i];
    float lmx = logf((float)mx + 1.0f);

    int innerW = w - 8;
    int halfH  = h / 2 - 3;
    int midY   = y + h / 2;

    for (uint16_t i = 0; i < d.n; i++) {
        int px = x + 4 + (int)((int32_t)i * innerW / d.n);
        int nx = x + 4 + (int)((int32_t)(i + 1) * innerW / d.n);
        int bw = nx - px;
        if (bw < 1) bw = 1;

        float r = logf((float)d.dur[i] + 1.0f) / lmx;
        int bh = (int)(r * halfH);
        if (bh < 2) bh = 2;

        uint16_t col = d.lvl[i] ? cfg::ACCENT : cfg::BLUE;
        if (d.lvl[i]) ui::fill(px, midY - bh, bw, bh, col);
        else          ui::fill(px, midY, bw, bh, col);
    }
    ui::canvas.drawFastHLine(x + 3, midY, w - 6, cfg::LINE);
}

static void drawCapture() {
    ui::clear(cfg::BG);
    char mid[20];
    snprintf(mid, sizeof(mid), "%.2fMHz", CapCC1101::bandOf(band));
    ui::statusBar(T(S_MENU_CAPTURE), mid, rf.present(), nfc::ready(), batPct());

    // 频段选择
    for (int i = 0; i < BAND_COUNT; i++) {
        char lbl[6];
        snprintf(lbl, sizeof(lbl), "%s", CapCC1101::bandName((CapBand)i));
        ui::chip(4 + i * 59, 20, 54, 15, (i == band), lbl);
    }

    const auto& dec = capture::decoded();
    bool armed = capture::armed();

    // 主值
    ui::setFont(&fonts::Font4);
    ui::text(6, 38, armed ? cfg::DIM : (dec.ok ? cfg::ACCENT : cfg::DIM), dec.text);

    ui::setFont(&fonts::Font0);
    if (armed) {
        ui::cn(6, 64, cfg::DANGER, T(S_LISTENING));
    } else if (dec.ok) {
        ui::text(6, 66, cfg::MUTED, dec.kind);
        // 刚载入的存档把名字带上，免得"A 库那条"和"B 库那条"分不清
        if (capLabel[0]) {
            char lb[24];
            snprintf(lb, sizeof(lb), "%s", capLabel);
            cutUtf8(lb, 10);
            ui::cn(6 + ui::width(dec.kind) + 8, 64, cfg::ACCENT, lb);
        }
        if (dec.repeats > 1) ui::textfRight(232, 66, cfg::ACCENT, "x%u repeat", dec.repeats);
    } else if (capture::hasData()) {
        // 常驻监听下，"没解出码"只是还没等到有效帧，不代表天线有问题
        //（真正的前端自激会在监听时用 toast 提示一次）。这里就老实说"原始波形"。
        ui::cn(6, 64, cfg::MUTED, T(S_RAW_WAVE));
    } else {
        ui::cn(6, 64, cfg::DIM, T(S_NO_CAPTURE));
    }

    drawWave(4, 74, 232, 26);

    ui::setFont(&fonts::Font0);
    if (armed) {
        ui::textf(6, 103, cfg::DANGER, "REC %lus  n=%u", (unsigned long)(capture::armedMs() / 1000), capture::liveEdges());
    } else if (capture::hasData()) {
        ui::textf(6, 103, cfg::MUTED, "n=%u  T=%uus  %lu.%02lums", capture::data().n, dec.base_us,
                  (unsigned long)(capture::totalUs() / 1000), (unsigned long)((capture::totalUs() % 1000) / 10));
    } else {
        ui::cn(6, 101, cfg::DIM, T(S_PRESS_CAPTURE));
    }
    if (!txAllowed) ui::cn(160, 101, cfg::WARN, T(S_TX_LOCKED));

    // 提示栏只显示「当前真的能用」的键，别把用不上的键摆在最显眼的位置：
    //   监听中 → 停止 / 清空
    //   有数据 → 重放 / 存档 / 列表（刚从列表载入也是这个状态，所以载入后 R 重放就出来了）
    //   没数据 → 采集 / 列表
    if (armed) {
        ui::hintPair(T(S_HINT_CAP_STOP), T(S_HINT_BACK));
    } else if (capture::hasData()) {
        ui::hintPair(T(S_HINT_CAP_DATA), T(S_HINT_LIST_BACK));
    } else {
        ui::hintPair(T(S_HINT_CAP_GO), T(S_HINT_BACK));
    }
}

// ── 频谱 ─────────────────────────────────────────────────
// 为什么原来按遥控整屏不动：
// 1) 每个频点只停留 0.4ms，而 CC1101 的 RSSI 是对最近若干个符号的均值，
//    3.8kBaud 下要 2ms 以上才反映新电平——采样点全落在「还没跟上」的窗口里；
// 2) 32 个频点 × 3ms 一轮要 96ms，遥控一帧才 20~30ms，命中率极低。
//
// 注意：这里必须是「非阻塞状态机」。早先的写法用了三个 while（等 MARCSTATE、
// 等 AGC、强信号再停留 120ms），而扫描页每 3ms 就调一次，主循环被彻底抢占，
// 屏幕和键盘看着就像卡死。
static int8_t  scanFloor = -100;   // 慢速跟踪的噪声底
static int16_t sweepCount = 0;     // 扫满一轮计数（第一轮不跑底噪/停留逻辑）
static float   scanTopF   = 0;     // 峰值出现在哪个频点（画在右上角，便于判断信号来源）

static uint8_t  scanState = 0;     // 0=该改频了 1=等 AGC 建立后取样
static uint32_t scanDue = 0;       // 下一步动作的到期时间
static int8_t   scanAcc = -120;    // 本次测量的结果（4 个样本的中位数）
static int8_t   scanSmp[4];        // 本次测量的原始样本
static uint8_t  scanHit[SCAN_CH];  // 该通道连续多少轮高于底噪（用来压掉改频野点）
static uint8_t  scanN = 0;         // 已采样本数
static uint8_t  scanHold = 0;      // 这个频点还要再测几拍（等效于停留，但不阻塞）
static uint32_t scanDrawAt = 0;    // 上次画频谱的时间（刷屏要对齐到通道间隙）
static bool     s_nr = false;      // 调试：完全关掉刷屏

static void render(uint32_t now);   // 前置声明：扫描状态机要在通道间隙刷屏

static float scanFreq(int i) {
    const float span = 1.6f;       // ±0.8MHz：步进 107kHz，仍小于 270kHz 接收带宽
    float center = CapCC1101::bandOf(band);
    return center - span / 2 + (float)i * span / (SCAN_CH - 1);
}

static void scanFinishChannel() {
    int8_t raw = scanAcc;

    // 单轮不认：改频瞬间偶发一个 -67dBm 的野点（同频点驻留 5 秒实测只有
    // -99dBm，纯噪声），只出现一轮；真信号（比如 869.1 那个）几乎每轮都在。
    // 规则：同一通道连续两轮高于底噪才写进显示和峰值保持，否则沿用上一轮。
    if (scanHold == 0) {                    // 同一轮里的重测只算一次
        if (raw > scanFloor + 6) {
            if (scanHit[scanIdx] < 250) scanHit[scanIdx]++;
        } else {
            scanHit[scanIdx] = 0;
        }
    }
    int8_t v = raw;
    if (sweepCount > 0 && scanHit[scanIdx] < 3 && scanVal[scanIdx] > -119) {
        v = scanVal[scanIdx];
    }

    // 噪声底跟踪：只在「像底噪」的读数上更新，避免强信号把底噪抬上去
    if (sweepCount > 0 && v < scanFloor + 12 && v > scanFloor - 12) {
        scanFloor = (int8_t)((scanFloor * 7 + v) / 8);
    }

    scanVal[scanIdx] = v;
    // 第一轮只用来建立"上一轮"基准，不记峰值：改频瞬态最容易在 sweepCount==0
    // 那轮被当成真信号，一旦写进 max-hold 就再也掉不下来。
    if (sweepCount > 0) {
        if (v > scanPeak[scanIdx]) {
            scanPeak[scanIdx] = v;
        } else if (scanHold == 0 && scanPeak[scanIdx] > v + 10) {
            // 峰值保持带衰减：屏上 SPI 突发会偶发抬高某一次读数（实测关掉刷新后
            // 同一批频点全是 -99dBm），衰减让假峰在十几轮内自己掉回去，
            // 真信号每轮都在刷新，不会被衰减掉。
            int8_t d = (int8_t)(scanPeak[scanIdx] - 3);
            scanPeak[scanIdx] = (d < v) ? v : d;
        }
        // 全局峰值也别等扫满一轮才更新，否则刚进扫描页要等半秒才有读数
        if (scanHit[scanIdx] >= 3 && v > scanTop) { scanTop = v; scanTopF = scanFreq(scanIdx); }
    }

    // 明显高于底噪：这个频点再测两拍（等效于原来停留 120ms 锁帧，但不占死主循环）
    if (sweepCount > 0 && v > scanFloor + 8 && v > -95 && scanHold < 2) {
        scanHold++;
    } else {
        scanHold = 0;
        scanIdx = (scanIdx + 1) % SCAN_CH;
        if (scanIdx == 0) {
            sweepCount++;
            // 每轮结束按衰减后的峰值重算全局 pk，否则右上角会一直挂着老野点
            scanTop = -120;
            scanTopF = 0;
            for (int i = 0; i < SCAN_CH; i++) {
                if (scanPeak[i] > scanTop) { scanTop = scanPeak[i]; scanTopF = scanFreq(i); }
            }
        }
    }
    scanState = 0;
    scanDue = millis() + 1;
}

// 每轮 loop 调一次，内部只做「一次改频」或「一次取样」，最长阻塞 ~50us（SPI）
static void scanTick(uint32_t now) {
    if (scanState == 0) {
        if ((int32_t)(now - scanDue) < 0) return;
        // 必须真正进 RX 再读 RSSI。MCSM0=0x18 表示 IDLE->RX 会自动校准，
        // 所以这里只需要 SIDLE -> 改频 -> SRX。
        // 刷屏要和采样错开：LCD 和 CC1101 共用一组 SPI 引脚，屏在传数据时
        // 天线会收到一大片宽带噪声（实测能到 -67dBm）。所以只在「通道间隙」
        // 刷屏，刷完多等一会儿再去采样，采样窗口里永远没有屏幕流量。
        bool drew = false;
        if (!s_nr && (int32_t)(now - scanDrawAt) >= 100) {
            scanDrawAt = millis();
            render(scanDrawAt);
            drew = true;
        }
        rf.idle();                     // SIDLE + 清 FIFO
        rf.setFrequencyMHz(scanFreq(scanIdx));
        rf.strobe(CC_SRX);
        scanAcc = -120;
        scanN = 0;
        // 等 PLL 校准 + AGC 建立。以前只等 2ms：RSSI 是滑动均值，改频后
        // 头几个样本还带着上一个频点的能量，扫描图上会凭空冒出 -66dBm 的
        // "峰"（实测 500ms 驻留同一频点只有 -99dBm，纯噪声）。
        // 再叠一点按通道/轮次变化的抖动：屏幕刷新是每 40ms 一次，节拍固定时
        // 会总是打在同样的几个通道上，抖动打散之后假峰就不会每轮都重现，
        // 配合"连续两轮才认"就能真正滤掉。
        scanDue = now + (drew ? 26 : 6) + ((scanIdx * 7 + sweepCount * 3) % 5);
        scanState = 1;
        return;
    }

    if ((int32_t)(now - scanDue) < 0) return;
    scanSmp[scanN & 3] = rf.rssi();
    if (++scanN < 4) {                 // 隔 1ms 再取，共 4 个样本
        scanDue = now + 1;
        return;
    }
    // 取中位数而不是最大值：改频后偶尔有一个样本是错的（实测同一个频点
    // 驻留测量只有 -99dBm，扫描却报 -69），取最大值会把这个野点永久写进
    // "峰值保持"。中位数能压掉单个野点，真信号（4 个样本都高）照样报得出来。
    int8_t a = scanSmp[0], b = scanSmp[1], c = scanSmp[2], d = scanSmp[3];
    int8_t t;
    if (a > b) { t = a; a = b; b = t; }
    if (c > d) { t = c; c = d; d = t; }
    if (a > c) { t = a; a = c; c = t; }
    if (b > d) { t = b; b = d; d = t; }
    if (b > c) { t = b; b = c; c = t; }
    scanAcc = (int8_t)((b + c) / 2);
    scanFinishChannel();
}

static void drawScan() {
    ui::clear(cfg::BG);
    char mid[20];
    snprintf(mid, sizeof(mid), "%.2fMHz", CapCC1101::bandOf(band));
    ui::statusBar(T(S_MENU_SCAN), mid, rf.present(), nfc::ready(), batPct());

    const int topDBm = -45, botDBm = -115;
    const int topY = 56, baseY = 100;
    auto yOf = [&](int dbm) -> int {
        if (dbm < botDBm) dbm = botDBm;
        if (dbm > topDBm) dbm = topDBm;
        return baseY - (dbm - botDBm) * (baseY - topY) / (topDBm - botDBm);
    };

    // 峰值读数
    char num[8];
    bool noData = scanTop <= -119;
    if (noData) snprintf(num, sizeof(num), "---");
    else snprintf(num, sizeof(num), "%d", scanTop);
    uint16_t col = noData ? cfg::DIM
                          : (scanTop > -60 ? cfg::DANGER : (scanTop > -80 ? cfg::WARN : cfg::ACCENT));

    ui::setFont(&fonts::Font0);
    ui::cn(6, 18, cfg::MUTED, T(S_PEAK));
    ui::setFont(&fonts::Font4);
    ui::text(6, 28, col, num);
    int nw = ui::canvas.textWidth(num);
    ui::setFont(&fonts::Font0);
    ui::text(10 + nw, 44, cfg::MUTED, "dBm");

    ui::cn(184, 18, scanRun ? cfg::OK : cfg::WARN, scanRun ? T(S_SCANNING) : T(S_PAUSED));
    ui::textfRight(232, 32, cfg::MUTED, "pk %.2f", scanTopF > 0 ? scanTopF : CapCC1101::bandOf(band));

    // 刻度线
    for (int g = -100; g <= -60; g += 20) {
        int gy = yOf(g);
        ui::canvas.drawFastHLine(4, gy, 232, cfg::LINE);
        ui::textfRight(234, gy - 8, cfg::DIM, "%d", g);
    }

    // 柱状图：16 通道铺满整条网格线（4..235），槽宽 14 / 柱宽 13
    const int plotX = 4, plotW = 232, slot = 14, barW = 13;
    const int x0 = plotX + (plotW - SCAN_CH * slot) / 2;
    ui::canvas.drawFastHLine(plotX, baseY, plotW, cfg::LINE);
    for (int i = 0; i < SCAN_CH; i++) {
        int x = x0 + i * slot;
        int v = scanVal[i];
        if (v <= -119) {                    // 还没扫到的通道：只留一条极淡底痕
            ui::fill(x, baseY - 1, barW, 1, cfg::LINE);
            continue;
        }
        int by = yOf(v);
        int hgt = baseY - by;
        if (hgt < 2) hgt = 2;               // 静噪底也要看得见，否则整屏像空的
        uint16_t c = (v > -60) ? cfg::DANGER : (v > -80 ? cfg::WARN : cfg::ACCENT);
        ui::fill(x, baseY - hgt, barW, hgt, c);

        int pk = scanPeak[i];
        if (pk > botDBm) {
            int py = yOf(pk);
            if (py < baseY - hgt - 2) ui::fill(x, py - 2, barW, 2, cfg::TEXT);
        }
    }

    // 频率刻度（底轴下方一行）
    ui::setFont(&fonts::Font0);
    const int fx = baseY + 3;
    ui::textf(6, fx, cfg::DIM, "%.2f", CapCC1101::bandOf(band) - 0.8f);
    ui::textfRight(234, fx, cfg::DIM, "%.2f", CapCC1101::bandOf(band) + 0.8f);
    {
        char c[16];
        snprintf(c, sizeof(c), "%.2f", CapCC1101::bandOf(band));
        int w = ui::width(c);
        ui::text((cfg::W - w) / 2, fx, cfg::MUTED, c);
    }

    ui::hint(T(S_HINT_SCAN));
}

// ── NFC ──────────────────────────────────────────────────
// 空状态的小图标：一张卡 + 几道电波（用折线画弧，避免不同版本 drawArc 角度约定差异）
static void drawTagGlyph() {
    ui::canvas.drawRoundRect(146, 44, 38, 30, 4, cfg::SURFACE2);
    ui::canvas.drawFastHLine(152, 53, 26, cfg::SURFACE2);
    ui::canvas.drawFastHLine(152, 62, 15, cfg::SURFACE2);

    for (int r = 9; r <= 21; r += 6) {
        int px = 0, py = 0;
        for (int a = -50; a <= 50; a += 10) {
            float rad = a * 0.0174533f;
            int x = 188 + (int)(r * cosf(rad));
            int y = 59 + (int)(r * sinf(rad));
            if (a > -50) ui::canvas.drawLine(px, py, x, y, cfg::ACCENT);
            px = x;
            py = y;
        }
    }
}

static void drawNfc() {
    ui::clear(cfg::BG);
    ui::statusBar(T(S_MENU_NFC), "13.56MHz", rf.present(), nfc::ready(), batPct());

    // 状态徽标
    const char* stTxt = T(S_READY);
    uint16_t stCol = cfg::MUTED;
    if (cloneArmed) {
        stTxt = T(S_SAVING); stCol = cfg::ACCENT;
    } else {
        switch (nfcSt) {
            case NFC_SCANNING: stTxt = T(S_SCANNING); stCol = cfg::WARN; break;
            case NFC_FOUND:    stTxt = T(S_READ_OK); stCol = cfg::OK;   break;
            case NFC_ERROR:    stTxt = T(S_ERROR);   stCol = cfg::DANGER; break;
            default:           stTxt = T(S_READY);   stCol = cfg::MUTED; break;
        }
    }
    ui::setFont(&fonts::efontCN_12);
    ui::textRight(234, 18, stCol, stTxt);

    if (!nfc::ready()) {
        ui::cnBig(10, 48, cfg::DANGER, T(S_NFC_OFF));
        ui::cn(10, 72, cfg::MUTED, nfc::lastError());
        ui::hintPair(T(S_HINT_BACK), "");
        return;
    }

    // 收录模式常驻显示，不受上一帧的 card.present 干扰。
    // 没有超时：贴卡找位置本来就要时间，按 ENTER/空格/ESC 退出。
    if (cloneArmed) {
        drawTagGlyph();
        ui::cnBig(10, 38, cfg::ACCENT, T(S_WAIT_CARD));
        ui::cn(10, 60, cfg::TEXT, T(S_PLACE_TAG));
        ui::cn(10, 76, cfg::MUTED, T(S_AUTO_SAVE));
        // 轮流亮的小方块，告诉用户固件没卡死、一直在找
        for (int i = 0; i < 4; i++) {
            const uint16_t c = (((cloneTries / 2) + i) % 4 == 0) ? cfg::ACCENT : cfg::LINE;
            ui::fill(10 + i * 11, 96, 7, 7, c);
        }
        ui::cnf(62, 94, cfg::DIM, T(S_TRIES), (unsigned)cloneTries);
        ui::hintPair(T(S_HINT_WAIT), T(S_NO_TIMEOUT));
        return;
    }

    if (!card.present) {
        // Type B 卡在场（身份证/社保卡等）：只检测，不支持收录/模拟
        if (s_bcard.present) {
            drawTagGlyph();
            if (s_bcard.idCard) {
                ui::cnBig(10, 40, cfg::DANGER, "居民身份证");
                ui::cnf(10, 62, cfg::DIM, "ISO14443-B · PUPI %s", s_bcard.pupi);
                ui::cn(10, 80, cfg::WARN, "内容国密加密，仅支持检测");
                ui::cn(10, 96, cfg::DANGER, "破解·复制·冒用身份证属违法犯罪");
            } else {
                ui::cnBig(10, 40, cfg::MUTED, "ISO14443-B 卡");
                ui::cnf(10, 62, cfg::DIM, "PUPI %s", s_bcard.pupi);
                ui::text(10, 82, cfg::DIM, s_bcard.atqb);
                ui::cn(10, 98, cfg::MUTED, "Type B 仅检测（社保卡/电子护照等）");
            }
            ui::hintPair(T(S_HINT_BACK), "");
            return;
        }
        drawTagGlyph();
        ui::cnBig(10, 40, cfg::MUTED, T(S_PLACE_TAG_BIG));
        ui::cn(10, 62, cfg::MUTED, T(S_BACK_SIDE));
        ui::cn(10, 82, cfg::DIM, "MIFARE / NTAG (A) · 身份证 (B)");
        const ui::HintKey hk[] = {
            {"ENT", T(S_HK_SAVE)}, {"C", T(S_HK_BANK)}, {"SP", T(S_HK_RESCAN)}, {"ESC", T(S_HK_BACK)}};
        ui::hintKeys(hk, 4);
        return;
    }

    ui::setFont(&fonts::Font4);
    ui::text(6, 30, cfg::ACCENT, card.uid);

    ui::setFont(&fonts::Font2);
    ui::text(6, 62, cfg::TEXT, card.type);

    ui::setFont(&fonts::Font0);
    ui::textf(6, 84, cfg::MUTED, "ATQA %04X   SAK %02X   %u blk", card.atqa, card.sak, card.blocks);

    uint16_t nc = card.ndefTried ? (card.ndefCapable ? cfg::TEXT : cfg::DIM) : cfg::DIM;
    ui::setFont(&fonts::efontCN_12);
    if (card.ndefTried) ui::cnf(6, 98, nc, "%.28s", card.ndef);
    else ui::cn(6, 98, nc, card.ndefCapable ? T(S_D_READ) : T(S_NO_NDEF));

    if (strstr(card.type, "MIFARE Classic")) {
        // 经典卡没有 NDEF，主操作换成密钥破解
        const ui::HintKey hk[] = {{"M", "密钥/扇区"}, {"ENT", T(S_HK_SAVE)}, {"ESC", T(S_HK_BACK)}};
        ui::hintKeys(hk, 3);
    } else {
        const ui::HintKey hk[] = {
            {"ENT", T(S_HK_SAVE)}, {"D", T(S_HK_READ)}, {"ESC", T(S_HK_BACK)}};
        ui::hintKeys(hk, 3);
    }
}

// ── MIFARE Classic 页（读卡页按 M 进）───────────────────
// 矩阵一格一个扇区：灰=没打开，绿=已拿到 Key A 或 B，橙=正在试。
static bool     mfcBusy = false;
static uint32_t mfcT0 = 0;
static uint8_t  mfcCurSector = 0;

static void mfcTick(void*) {
    mfcCurSector = mfc::progress().sector;
    render(millis());
}

static int  s_wBlk = 0;   // 写卡进度：已写块数
static void mfcWTick(void*) {
    s_wBlk++;
    ui::setFont(&fonts::Font0);
    ui::textf(4, 114, cfg::ACCENT, "writing blk %d...", s_wBlk);
    ui::commit();
}

static void mfcEnter() {
    // 内存里已有数据（刚破解完，或 load 了存档）就直接进屏，不要 probe ——
    // probe 成功会用整结构覆盖 s_card，把存档的数据/密钥清空，
    // 「load 存档 → 贴目标卡 → W 写卡」这条链路就断了。
    if (!mfc::ready() && !mfc::probe()) {
        ui::toast(mfc::lastError(), cfg::DANGER);
        return;
    }
    mfcBusy = false;
    mfcCurSector = 0;
    screen = SCR_MFC;
    M5.Speaker.tone(2400, 25);
}

// ── 密钥提取（Detect Reader / mfkey32）────────────────────
// 模拟 Classic 卡让读卡器认证，mfkey32 数学恢复密钥。
// ENTER = 20 秒采集+自动求解+注入引擎；W = 把已有存档写空白卡（克隆收尾）。
static void enterDet() {
    screen = SCR_DET;
    M5.Speaker.tone(2400, 25);
}

static void drawDet() {
    ui::clear(cfg::BG);
    ui::statusBar(T(S_MENU_DET), "13.56MHz", rf.present(), nfc::ready(), batPct());

    if (!nfc::ready()) {
        ui::cnBig(10, 48, cfg::DANGER, T(S_NFC_OFF));
        ui::cn(10, 72, cfg::MUTED, nfc::lastError());
        ui::hintPair(T(S_HINT_BACK), "");
        return;
    }

    ui::cn(6, 20, cfg::MUTED, T(S_DET_DESC));
    ui::setFont(&fonts::Font0);
    ui::text(6, 34, cfg::TEXT, "UID 12:34:56:78 (Classic 1K)");

    uint16_t kn = 0;
    const auto* keys = nfc::mfcDetectKeys(kn);
    if (kn) {
        ui::cn(6, 48, cfg::OK, T(S_DET_INJECTED));
        for (uint16_t i = 0; i < kn && i < 4; ++i) {
            char ln[40];
            snprintf(ln, sizeof(ln), "s%-2d%c  %02X%02X%02X%02X%02X%02X",
                     keys[i].sector, keys[i].key,
                     keys[i].k[0], keys[i].k[1], keys[i].k[2],
                     keys[i].k[3], keys[i].k[4], keys[i].k[5]);
            ui::text(10, 64 + i * 11, cfg::TEXT, ln);
        }
        if (kn > 4) {
            char more[24];
            snprintf(more, sizeof(more), "... +%u", (unsigned)(kn - 4));
            ui::text(10, 64 + 4 * 11, cfg::MUTED, more);
        }
        ui::cn(6, 104, cfg::DIM, T(S_DET_CLONE));
    } else {
        ui::cn(6, 48, cfg::DIM, T(S_DET_NOKEY));
        ui::cn(6, 62, cfg::DIM, T(S_DET_CLONE));
    }

    ui::hintPair("ENTER 提取", T(S_HINT_BACK));
}

static void mfcCrack() {
    if (mfcBusy) return;
    if (!mfc::ready()) { ui::toast("没有卡，先按 R 重读", cfg::WARN); return; }
    mfcBusy = true;
    mfcT0 = millis();
    const int added = mfc::crackAll(mfcTick, nullptr);
    mfc::readAll();
    mfcBusy = false;
    char t[40];
    if (!mfc::ready()) {
        ui::toast("卡片已离开", cfg::DANGER);
        return;
    }
    snprintf(t, sizeof(t), "破解完成 +%d 扇区", added);
    ui::toast(t, added > 0 ? cfg::OK : cfg::WARN);
}

static void drawMfc() {
    ui::clear(cfg::BG);
    const auto& c = mfc::card();
    ui::statusBar("MIFARE", c.uid[0] ? c.uid : "Classic", rf.present(), nfc::ready(), batPct());

    if (!c.present) {
        ui::cnBig(10, 44, cfg::MUTED, "没有 Classic 卡");
        ui::cn(10, 70, cfg::DIM, "贴好卡后按 R 重读");
        ui::hintPair("R 重读卡片", "ESC 返回");
        return;
    }

    ui::setFont(&fonts::Font0);
    const int popA = __builtin_popcountll(c.haveA);
    const int popB = __builtin_popcountll(c.haveB);
    if (mfcBusy) {
        const auto& p = mfc::progress();
        ui::textf(4, 23, cfg::ACCENT, "扇区 %u/%u  密钥 %d/%d", p.sector + 1, c.sectors, p.keyIdx, p.keys);
    } else {
        ui::textf(4, 23, cfg::TEXT, "A%d B%d  已读 %d/%u 块", popA, popB,
                  [&] { int n = 0; for (int i = 0; i < c.blocks; i++) n += c.blkOk[i] ? 1 : 0; return n; }(),
                  c.blocks);
    }

    const int cols = (c.sectors > 32) ? 5 : 4;
    const int rows = (c.sectors + cols - 1) / cols;
    const int cellW = (cols == 5) ? 46 : 58;
    const int cellH = (rows > 4) ? 10 : 20;
    for (int s = 0; s < c.sectors; s++) {
        const int col = s % cols, row = s / cols;
        const int x = 3 + col * cellW, y = 33 + row * cellH;
        const bool a = (c.haveA >> s) & 1;
        const bool b = (c.haveB >> s) & 1;
        uint16_t bg = (a || b) ? cfg::OK : cfg::SURFACE2;
        if (mfcBusy && s == mfcCurSector) bg = cfg::ACCENT;
        ui::fill(x, y, cellW - 4, cellH - 2, bg);
        ui::textf(x + 5, y + (cellH > 14 ? 5 : 1), (a || b) ? cfg::BG : cfg::MUTED, "%02d", s);
    }

    if (mfcBusy) {
        ui::textf(4, 114, cfg::MUTED, "已用 %lus  请勿移卡", (unsigned long)((millis() - mfcT0) / 1000));
        ui::hint("破解中…");
    } else {
        ui::hintPair("ENTER 破解  S 存档  W 写卡", "R 重读");
    }
}

// ── CPU 卡（银行卡 / 交通联合公交卡）─────────────────────
// 只读未认证通道公开字段：应用列表 / 掩码卡号 / 有效期 / 电子现金余额。
// 读取时同步阻塞几秒，进屏先画"读取中"再调 read，读卡期间界面停住属正常。
static cpu::Info s_cpu;
static bool s_cpuBusy = false;

static void cpuEnter() {
    s_cpuBusy = true;
    screen = SCR_CPU;
    render(millis());                 // 先画出"读取中"
    cpu::read(s_cpu);
    s_cpuBusy = false;
    render(millis());
    M5.Speaker.tone(s_cpu.pan[0] || s_cpu.nApps ? 2400 : 600, 40);
}

static void drawCpu() {
    ui::clear(cfg::BG);
    ui::statusBar("CPU 卡", s_cpu.uid, rf.present(), nfc::ready(), batPct());

    if (!s_cpu.present) {
        ui::cnBig(10, 44, cfg::MUTED, s_cpu.err[0] ? s_cpu.err : "没有检测到卡");
        ui::cn(10, 70, cfg::DIM, "贴银行卡/交通联合卡后按 R 重读");
        const ui::HintKey hk[] = {{"R", "重读"}, {"ESC", T(S_HK_BACK)}};
        ui::hintKeys(hk, 2);
        return;
    }

    if (s_cpuBusy) {
        ui::cnBig(10, 52, cfg::ACCENT, "读取中…");
        ui::cn(10, 78, cfg::DIM, "请勿移卡（约 3~5 秒）");
        ui::hint("读取中…");
        return;
    }

    ui::setFont(&fonts::Font0);
    if (s_cpu.err[0] && s_cpu.pan[0] == 0 && s_cpu.nApps == 0) {
        // 卡在但读不了内容（非 EMV 应用等）
        ui::textf(4, 20, cfg::WARN, "%s", s_cpu.uid);
        ui::cn(4, 36, cfg::MUTED, s_cpu.err);
        ui::cn(4, 52, cfg::DIM, "可能是门禁卡 / UID 卡 / 其他 CPU 卡");
        if (s_cpu.t4) ui::cn(4, 66, cfg::DIM, "卡支持 T=4，但无支付应用");
        ui::cnf(4, 84, cfg::DIM, "串口 cpu 命令可看 DIAG 诊断");
    } else {
        if (s_cpu.brand[0]) {
            ui::textf(4, 20, cfg::ACCENT, "%s", s_cpu.brand);
        }
        if (s_cpu.pan[0]) {
            ui::textf(4, 36, cfg::TEXT, "%s", s_cpu.pan);
        }
        if (s_cpu.expiry[0]) {
            ui::cn(4, 52, cfg::MUTED, "有效期");
            ui::textf(60, 52, cfg::TEXT, "20%s", s_cpu.expiry);
        }
        if (s_cpu.hasBal) {
            ui::cn(4, 68, cfg::MUTED, "余额");
            char b[24];
            snprintf(b, sizeof(b), "¥%s", s_cpu.bal);
            ui::textf(60, 68, cfg::OK, "%s", b);
        }
        if (s_cpu.nApps > 0) {
            char cnt[32];
            snprintf(cnt, sizeof(cnt), "应用 %d 个:", s_cpu.nApps);
            ui::cn(4, 84, cfg::MUTED, cnt);
            for (int i = 0; i < s_cpu.nApps && i < 3; i++) {
                char row[42];
                snprintf(row, sizeof(row), "%s %s", s_cpu.apps[i].aid,
                         s_cpu.apps[i].label[0] ? s_cpu.apps[i].label : "");
                ui::textf(4, 98 + i * 12 - 2, cfg::DIM, "%s", row);
            }
        } else {
            ui::cn(4, 84, cfg::MUTED, "未找到 EMV 应用");
        }
    }
    const ui::HintKey hk[] = {{"R", "重读"}, {"ESC", T(S_HK_BACK)}};
    ui::hintKeys(hk, 2);
}

// ── 卡模拟 ───────────────────────────────────────────────
// 卡库列表：一张卡占一行，四个可见行，超出滚动。
// 只显示 UID 末三字节 —— 完整 7 字节塞不下，末三字节足够区分。
static void drawLib() {
    ui::clear(cfg::BG);
    char cnt[12];
    snprintf(cnt, sizeof(cnt), T(S_N_CARDS), libTotal());
    ui::statusBar(T(S_H_LIB), cnt, rf.present(), nfc::ready(), batPct());

    const int n = libTotal();
    const int nfcN = nfc::libCount();
    if (n == 0) {
        ui::cnBig(10, 44, cfg::MUTED, T(S_NO_CARDS));
        ui::cn(10, 68, cfg::DIM, T(S_GO_NFC));
        ui::hint(T(S_HINT_BACK));
        return;
    }

    constexpr int kPer = 4;
    if (libSel < 0) libSel = 0;
    if (libSel >= n) libSel = n - 1;
    if (libSel < libTop) libTop = libSel;
    if (libSel >= libTop + kPer) libTop = libSel - kPer + 1;
    if (libTop < 0) libTop = 0;

    for (int row = 0; row < kPer; row++) {
        const int i = libTop + row;
        if (i >= n) break;
        const int y = 17 + row * 22;
        const bool sel = (i == libSel);
        if (sel) ui::panel(4, y - 2, 232, 19, cfg::SURFACE2, cfg::ACCENT, 2);

        const uint16_t c = sel ? cfg::TEXT : cfg::MUTED;
        ui::textf(15, y, sel ? cfg::ACCENT : cfg::DIM, "%d", i + 1);

        if (i < nfcN) {
            const nfc::Tag* t = nfc::libGet(i);
            if (!t) continue;
            ui::textf(30, y, c, "%s", nfc::tagTypeName(t->typeCode));
            const int from = t->uidLen > 3 ? t->uidLen - 3 : 0;
            ui::textf(118, y, sel ? cfg::TEXT : cfg::DIM, "%02X:%02X:%02X", t->uid[from], t->uid[from + 1],
                      t->uid[from + 2]);
            ui::textfRight(232, y, sel ? cfg::TEXT : cfg::DIM, "%uB", (unsigned)t->userLen);
        } else {
            // MFC 存档：Classic + 存档名（名字超长截断，别压到右边）
            ui::textf(30, y, sel ? cfg::TEXT : cfg::DIM, "Classic");
            char nm[16];
            snprintf(nm, sizeof(nm), "%.13s", mfcLibNames[i - nfcN]);
            ui::textf(84, y, sel ? cfg::TEXT : cfg::DIM, "%s", nm);
            ui::textfRight(232, y, sel ? cfg::ACCENT : cfg::MUTED, "F完整");
        }

        if (i < nfcN && i == nfc::libCurrent()) {
            ui::text(4, y, cfg::OK, "*");   // 当前正在用的那张
        }
        if (i >= nfcN && nfc::mfcShellRunning()) {
            ui::text(4, y, cfg::OK, "*");   // Classic 壳模拟进行中
        }
    }

    // 一行放得下，就别拆左右两栏挤在一起
    if (libDelAsk) {
        const nfc::Tag* t = (libSel < nfcN) ? nfc::libGet(libSel) : nullptr;
        char line[64];
        snprintf(line, sizeof(line), T(S_DEL_ASK), libSel + 1,
                 t ? nfc::tagTypeName(t->typeCode) : "Classic");
        ui::fill(0, cfg::HINT_Y, cfg::W, cfg::HINT_H, cfg::DANGER);
        ui::cn(4, cfg::HINT_Y + 2, cfg::BG, line);
        return;
    }
    ui::hintPair(libSel >= nfcN ? T(S_HINT_LIB_MFC) : T(S_HINT_LIB), T(S_HINT_BACK));
}

// 模拟状态给中文，别让用户对着 "waiting for reader" 猜
static const char* emuStateCN(nfc::EmuState st) {
    switch (st) {
        case nfc::EmuState::Active: return T(S_EMU_ACTIVE);
        case nfc::EmuState::Ready:  return T(S_EMU_READY);
        case nfc::EmuState::Error:  return T(S_EMU_ERROR);
        default:                    return T(S_EMU_IDLE);
    }
}

static void drawEmu() {
    if (libOpen) { drawLib(); return; }

    ui::clear(cfg::BG);
    const bool shell = nfc::mfcShellRunning();
    const bool full  = nfc::mfcFullRunning();
    const bool on = nfc::emuRunning() || shell || full;
    const nfc::EmuState st = full ? (nfc::mfcFullActiveSession() ? nfc::EmuState::Active
                                                                : nfc::EmuState::Ready)
                             : shell ? (nfc::mfcShellActiveSession() ? nfc::EmuState::Active
                                                                    : nfc::EmuState::Ready)
                                     : nfc::emuState();
    ui::statusBar(T(S_MENU_EMU), on ? T(S_EMU_ON) : T(S_EMU_OFF), rf.present(), nfc::ready(), batPct());

    if (!nfc::ready()) {
        ui::cnBig(10, 48, cfg::DANGER, T(S_NFC_OFF));
        ui::cn(10, 72, cfg::MUTED, nfc::lastError());
        ui::hint(T(S_HINT_BACK));
        return;
    }

    const uint16_t ink = on ? cfg::ACCENT : cfg::LINE;

    // 卡片轮廓：双线圆角，比单线更有实物感
    const int cx = 8, cy = 24, cw = 56, ch = 50;
    ui::canvas.drawRoundRect(cx, cy, cw, ch, 5, ink);
    ui::canvas.drawRoundRect(cx + 2, cy + 2, cw - 4, ch - 4, 4, ink);

    // 居中的芯片 + 两侧引脚（照真实卡片的摆法）
    const int chipX = cx + 18, chipW = 20, chipY = cy + 8, chipH = 14;
    ui::fill(chipX, chipY, chipW, chipH, ink);
    for (int i = 0; i < 3; i++) {
        const int py = chipY + 3 + i * 4;
        ui::canvas.drawFastHLine(cx + 7, py, chipX - (cx + 7), ink);
        ui::canvas.drawFastHLine(chipX + chipW, py, (cx + cw - 7) - (chipX + chipW), ink);
    }
    // 磁条
    ui::canvas.drawFastHLine(cx + 8, cy + 32, cw - 16, ink);
    ui::canvas.drawFastHLine(cx + 8, cy + 37, cw - 24, ink);

    // RF 波纹：只在模拟运行时亮，三道轮流呼吸
    if (on) {
        const uint32_t phase = millis() / 260;
        for (int i = 0; i < 3; i++) {
            const int r = 6 + i * 5;
            const uint16_t c = (((phase + i) % 3) == 0) ? cfg::ACCENT : cfg::LINE;
            int px = 0, py = 0;
            for (int a = -55; a <= 55; a += 11) {
                const float rad = (float)a * 0.0174533f;
                const int x = cx + cw + 4 + (int)(r * cosf(rad));
                const int y = cy + ch / 2 + (int)(r * sinf(rad));
                if (a > -55) ui::canvas.drawLine(px, py, x, y, c);
                px = x;
                py = y;
            }
        }
    }

    // 右侧信息
    const int tx = 92;
    const bool cloned = nfc::cloneActive();
    ui::setFont(&fonts::Font2);
    if (full) {
        ui::text(tx, 25, cfg::TEXT, "Classic FULL");
    } else if (shell) {
        ui::text(tx, 25, cfg::TEXT, "Classic");
    } else {
        ui::text(tx, 25, on ? cfg::TEXT : cfg::MUTED,
                 cloned ? nfc::tagTypeName(nfc::cloneCurrent().typeCode) : "NTAG213");
    }

    ui::setFont(&fonts::Font0);
    ui::text(tx, 45, on ? cfg::TEXT : cfg::DIM,
             (shell || full) ? mfc::card().uid : nfc::emuUidText());
    if (full)
        ui::cnf(tx, 58, cfg::DIM, T(S_FULL_AUTH), (unsigned long)nfc::mfcFullAuths());
    else if (shell)
        ui::cnf(tx, 58, cfg::DIM, "握手 %lu 次", (unsigned long)nfc::mfcDetectAuthCount());
    else
        ui::cnf(tx, 58, cfg::DIM, T(S_HITS), (unsigned)nfc::emuHits());

    // 内容
    ui::cn(8, 76, cfg::MUTED, T(S_CONTENT));
    if (full) {
        ui::cnf(8, 90, cfg::TEXT, T(S_FULL_DATA),
                (unsigned long)nfc::mfcFullAuths(), (unsigned long)nfc::mfcFullReads());
    } else if (shell) {
        ui::cnf(8, 90, cfg::TEXT, "UID 壳模拟 · 数据区不可仿真");
    } else if (cloned) {
        // 克隆卡里是原始页数据，不是我们能读懂的 NDEF 字符串
        ui::cnf(8, 90, on ? cfg::TEXT : cfg::DIM, T(S_CLONE_BYTES),
                (unsigned)nfc::cloneCurrent().userLen);
    } else {
        ui::setFont(&fonts::Font0);
        ui::textf(8, 90, on ? cfg::TEXT : cfg::DIM, "%.34s", nfc::emuContentText());
    }

    // 状态点 + 文字
    uint16_t dot = cfg::DIM;
    if (on) {
        switch (st) {
            case nfc::EmuState::Active:  dot = cfg::OK; break;
            case nfc::EmuState::Ready:   dot = cfg::WARN; break;
            case nfc::EmuState::Error:   dot = cfg::DANGER; break;
            default:                     dot = cfg::ACCENT; break;
        }
    }
    // 内容行在 y=90（12px 字高到 102），状态行必须让开至少 13px：
    // 原来放 y=99 会和中文「克隆卡 504 字节」叠字，英文因为字形矮才没暴露。
    ui::canvas.fillCircle(12, 109, 3, dot);
    ui::cn(20, 103, on ? dot : cfg::DIM, emuStateCN(st));

    // 底部按键：W 写卡把选中的 Classic 存档写到实体卡；DEL 仍可用但不再占用提示位
    const ui::HintKey hk[] = {{"ENTER", T(S_HK_TOGGLE)}, {"L", T(S_H_LIB)}, {"W", T(S_HK_WRITE)},
                              {"B", T(S_HK_BUILTIN)}};
    ui::hintKeys(hk, 4);
}

// ── 信息 ─────────────────────────────────────────────────
static void infoRow(int y, const char* k, const char* v, uint16_t c) {
    ui::cn(10, y - 1, cfg::MUTED, k);
    ui::setFont(&fonts::efontCN_12);
    ui::textRight(232, y - 1, c, v);
}

// 9 行信息放不进 100px 内容区（9×12=108 > 100），做成滚动列表：
// ; . 上下滚（和菜单/帮助页同款翻页键），右缘滚动三角，最多同屏 8 行。
static const int INFO_N = 9;
static int infoTop = 0;
struct InfoRow { const char* k; char v[28]; uint16_t c; };

// MARCSTATE 的十六进制对用户没意义，映射成状态名（不认识的留 0xNN）。
// 枚举值照 CC1101 datasheet 的 MARCSTATE[4:0]，注意 0x10 之后是
// TXRX_SWITCH / TX / TX_END / RXTX_SWITCH 这一段，很容易整体写错一位。
static const char* marcName(uint8_t m) {
    switch (m) {
        case 0x00: return "SLEEP";
        case 0x01: return "IDLE";
        case 0x02: return "XOFF";
        case 0x05: return "MAN CAL";
        case 0x06: return "VCO ON";
        case 0x07: return "REG ON";
        case 0x08: return "START CAL";
        case 0x0A: return "FS LOCK";
        case 0x0B: return "IFADCON";
        case 0x0C: return "CAL DONE";
        case 0x0D: return "RX";
        case 0x0E: return "RX END";
        case 0x0F: return "RX RESET";
        case 0x10: return "TXRX SWAP";
        case 0x11: return "TX";
        case 0x12: return "TX END";
        case 0x13: return "RXTX SWAP";
        case 0x14: return "RXTX SPARE";
        default:   return nullptr;
    }
}

static void drawInfo() {
    ui::clear(cfg::BG);
    ui::statusBar(T(S_MENU_INFO), txAllowed ? T(S_TX_UNLOCKED) : T(S_TX_LOCKED), rf.present(), nfc::ready(), batPct());

    InfoRow rows[INFO_N];
    int n = 0;

    snprintf(rows[n].v, sizeof(rows[n].v), "v%s", cfg::FW_VERSION);
    rows[n].k = T(S_FW_VER); rows[n].c = cfg::TEXT; n++;
    if (rf.present()) snprintf(rows[n].v, sizeof(rows[n].v), T(S_OK_VER), cfg::FW_VERSION);
    else              snprintf(rows[n].v, sizeof(rows[n].v), T(S_NOT_FOUND));
    rows[n].k = "CC1101"; rows[n].c = rf.present() ? cfg::OK : cfg::DANGER; n++;
    // 单次读偶发错位：曾抓到过 0x11(TX) 而设备根本没在发射。
    // 连读三次取多数，顺便让 RSSI 那行用同一个值判断，免得两行自相矛盾。
    uint8_t m = rf.marcState();
    {
        const uint8_t b = rf.marcState(), c = rf.marcState();
        if (b == c && b != m) m = b;
    }
    {
        const char* nm = marcName(m);
        if (nm) snprintf(rows[n].v, sizeof(rows[n].v), "%s", nm);
        else    snprintf(rows[n].v, sizeof(rows[n].v), "0x%02X", m);
        // IDLE/TX END 这类"静止"状态用灰色，RX 这种"在工作"的用主色
        rows[n].k = T(S_RF_STATE);
        rows[n].c = (m == 0x0D) ? cfg::ACCENT : (nm ? cfg::MUTED : cfg::WARN);
        n++;
    }
    // RSSI 只在 RX 状态下有效；IDLE 时读出来是钳位值，显示成 n/a 免得像故障
    if (m == 0x0D) {
        snprintf(rows[n].v, sizeof(rows[n].v), "%d dBm", (int)rf.rssi());
        rows[n].k = "RSSI"; rows[n].c = cfg::TEXT; n++;
    } else {
        snprintf(rows[n].v, sizeof(rows[n].v), T(S_IDLE));
        rows[n].k = "RSSI"; rows[n].c = cfg::DIM; n++;
    }
    snprintf(rows[n].v, sizeof(rows[n].v), "%.2f MHz", CapCC1101::bandOf(band));
    rows[n].k = T(S_BAND); rows[n].c = cfg::TEXT; n++;
    snprintf(rows[n].v, sizeof(rows[n].v), "%s", txAllowed ? T(S_ARMED) : T(S_LOCKED));
    rows[n].k = T(S_H_TX); rows[n].c = txAllowed ? cfg::DANGER : cfg::OK; n++;
    snprintf(rows[n].v, sizeof(rows[n].v), "%s",
             !nfc::ready() ? T(S_ERROR) : (nfc::idOk() ? T(S_OK) : T(S_NO_ID)));
    rows[n].k = T(S_NFC_CHIP);
    rows[n].c = !nfc::ready() ? cfg::DANGER : (nfc::idOk() ? cfg::OK : cfg::WARN);
    n++;
    snprintf(rows[n].v, sizeof(rows[n].v), "%.2fV  %d%%",
             M5.Power.getBatteryVoltage() / 1000.0f, batPct());
    rows[n].k = T(S_BATTERY); rows[n].c = cfg::TEXT; n++;
    {
        uint32_t s = millis() / 1000;
        snprintf(rows[n].v, sizeof(rows[n].v), "%02lu:%02lu:%02lu", (unsigned long)(s / 3600),
                 (unsigned long)((s / 60) % 60), (unsigned long)(s % 60));
        rows[n].k = T(S_UPTIME); rows[n].c = cfg::TEXT; n++;
    }

    // 滚动窗口：同屏最多 8 行（y=20..115），底部提示条从 118 起，互不重叠
    constexpr int kPer = 8;
    if (infoTop > n - kPer) infoTop = (n > kPer) ? n - kPer : 0;
    if (infoTop < 0) infoTop = 0;
    int y = 20;
    for (int i = infoTop; i < infoTop + kPer && i < n; i++) {
        infoRow(y, rows[i].k, rows[i].v, rows[i].c);
        y += 12;
    }

    // 滚动指示：还有上/下页时在右缘画小三角
    if (infoTop > 0)
        ui::canvas.fillTriangle(230, 22, 236, 22, 233, 18, cfg::MUTED);
    if (infoTop + kPer < n)
        ui::canvas.fillTriangle(230, 112, 236, 112, 233, 116, cfg::MUTED);

    ui::hintPair(txAllowed ? T(S_HINT_INFO_LOCK) : T(S_HINT_INFO_UNLOCK), T(S_HINT_INFO_SCROLL));
}

// ── 渲染 ─────────────────────────────────────────────────
// 存档改名：Cardputer 只有英文键盘，所以名字只收 ASCII 可打印字符。
// 改名只写文件里的 NM= 行，SD 上的文件名保持「频段_码值.cap」不动。
static bool subRen = false;      // 是否处于改名输入态
static char subRenBuf[20];
static int  subRenLen = 0;

static const char* subBandName(int idx) {
    return CapCC1101::bandName((CapBand)capture::cardBand(idx));
}

static void subRenStart() {
    if (!capture::cardLabel(subLibSel, subRenBuf, sizeof(subRenBuf))) return;
    subRenLen = (int)strlen(subRenBuf);
    subRen = true;
}

static void subRenCommit() {
    subRenBuf[subRenLen] = 0;
    if (capture::cardRename(subLibSel, subRenBuf)) ui::toast(T(S_RENAMED), cfg::OK);
    else ui::toast(T(S_RENAME_FAIL), cfg::DANGER);
    subRen = false;
}

// DEL：先退一个字符，退光了再退出输入态
static void subRenBack() {
    if (subRenLen > 0) subRenBuf[--subRenLen] = 0;
    else subRen = false;
}

// ── NDEF 写卡（SCR_NDEFW）：读卡 → 看卡上内容 → 编辑 → 清空/写入 ──
// 页级自研读写（ndefReadCard/ndefWriteText/ndefErase），错误精确到页号。
// 写入内容像网址/tel/mailto/sms 就自动用 URI 记录，否则文本记录。
static uint8_t  ndStage    = 0;      // 0=等待读卡 1=已读卡（编辑态）
static char     ndCardName[26];     // 读到的卡型号（NTAG215 等）
static char     ndCardUid[26];      // 冒号分隔 UID
static uint16_t ndCardCap  = 0;     // 用户区字节数
static char     ndOld[136];         // 卡上现有 NDEF 内容（空 = 空白卡）
static bool     ndLocked  = false;  // 锁定位置位（不可写）
static char     ndMismatch[26];     // 非 NTAG 时记录贴的是什么型号，屏上提醒
static char     ndBuf1[56];         // 编辑框：要写入的内容
// 内容类型（0=自动 1=网址 2=文本 3=WiFi 4=电话 5=邮件 6=短信 7=名片）与
// 底部按钮焦点（0=类型 1=写入 2=清空，TAB 切换，ENTER 执行）
static const i18n::Str ND_TYPE[8] = {
    i18n::S_ND_T_AUTO, i18n::S_ND_T_URL, i18n::S_ND_T_TEXT, i18n::S_ND_T_WIFI,
    i18n::S_ND_T_TEL, i18n::S_ND_T_MAIL, i18n::S_ND_T_SMS, i18n::S_ND_T_VCARD};
static uint8_t ndType   = 0;
static uint8_t ndBtnSel = 1;

static void ndReset() {
    ndStage = 0;
    ndCardName[0] = ndCardUid[0] = ndMismatch[0] = 0;
    ndOld[0] = 0;
    ndCardCap = 0;
    ndLocked = false;
    ndBuf1[0] = 0;
    ndType = 0;
    ndBtnSel = 1;
}

static void enterNdefW() {
    ndReset();
    nfc::mfcRelease();   // 清残留会话，射频回到读卡模式
    screen = SCR_NDEFW;
}

// 第一步：读卡。没贴卡 / 不是 NTAG 都明确提示；读出卡上现有内容填进编辑框。
static void ndReadCard() {
    char tn[26] = {0}, uid[26] = {0}, content[136] = {0};
    uint16_t cap = 0;
    bool locked = false;
    ui::toast(T(S_ND_READING), cfg::ACCENT);
    render(millis());
    const bool ok = nfc::ndefReadCard(tn, sizeof(tn), uid, sizeof(uid), &cap,
                                      content, sizeof(content), &locked);
    render(millis());
    if (tn[0] == 0) {
        ndMismatch[0] = 0;
        ui::toast(T(S_ND_NO_CARD), cfg::WARN);
        return;
    }
    if (!ok) {
        // 卡在场但不是 NTAG 家族：屏上+弹窗双重提醒
        snprintf(ndMismatch, sizeof(ndMismatch), "%s", tn);
        char msg[64];
        snprintf(msg, sizeof(msg), T(S_ND_WRONG_KIND), tn);
        ui::toast(msg, cfg::DANGER);
        M5.Speaker.tone(600, 80);
        return;
    }
    snprintf(ndCardName, sizeof(ndCardName), "%s", tn);
    snprintf(ndCardUid, sizeof(ndCardUid), "%s", uid);
    ndCardCap = cap;
    snprintf(ndOld, sizeof(ndOld), "%s", content);
    ndLocked = locked;
    ndMismatch[0] = 0;
    ndStage = 1;
    // 编辑框预填卡上现有内容：直接改=覆盖写入；空白卡=直接写入
    snprintf(ndBuf1, sizeof(ndBuf1), "%s", content);
    ndBtnSel = 1;
    if (locked) {
        ui::toast(T(S_ND_CARD_LOCKED), cfg::WARN);
        M5.Speaker.tone(600, 80);
    } else {
        ui::toast(T(S_ND_READ_OK), cfg::OK);
        M5.Speaker.tone(2200, 25);
    }
}

// DEL 退格：编辑框删最后一个字符
static void ndBack() {
    const int len = (int)strlen(ndBuf1);
    if (len > 0) ndBuf1[len - 1] = 0;
}

// ENTER 执行当前选中按钮：类型钮=切到下一类型；写入/清空=执行
static void ndEnter() {
    if (ndStage == 0) { ndReadCard(); return; }
    if (ndBtnSel == 0) {
        // 类型循环切换；双字段类型弹一次格式说明（内容里用英文逗号分隔）
        ndType = (ndType + 1) % 8;
        if (ndType == 3) ui::toast(T(S_ND_FMT_WIFI), cfg::ACCENT);
        else if (ndType == 5) ui::toast(T(S_ND_FMT_MAIL), cfg::ACCENT);
        else if (ndType == 6) ui::toast(T(S_ND_FMT_SMS), cfg::ACCENT);
        else if (ndType == 7) ui::toast(T(S_ND_FMT_VCARD), cfg::ACCENT);
        return;
    }

    bool ok;
    if (ndBtnSel == 2) {                          // 清空
        ui::toast(T(S_ND_ERASING), cfg::ACCENT);
        render(millis());
        ok = nfc::ndefErase();
    } else {                                      // 写入：按类型分字段
        if (ndBuf1[0] == 0) {
            ui::toast(T(S_ND_BUF_EMPTY), cfg::WARN);
            return;
        }
        // 双字段类型用英文逗号分隔（WiFi=SSID,密码 邮件=地址,主题
        // 短信=号码,正文 名片=姓名,电话），其余类型整串当第一个字段
        char a[56] = {0}, b[56] = {0};
        const char* comma = (ndType == 3 || ndType == 5 || ndType == 6 || ndType == 7)
                                ? strchr(ndBuf1, ',') : nullptr;
        if (comma) {
            snprintf(a, sizeof(a), "%.*s", (int)(comma - ndBuf1), ndBuf1);
            snprintf(b, sizeof(b), "%s", comma + 1);
        } else {
            snprintf(a, sizeof(a), "%s", ndBuf1);
        }
        if ((ndType == 3 || ndType == 5 || ndType == 6 || ndType == 7) && a[0] == 0) {
            ui::toast(T(S_ND_NEED_FIRST), cfg::WARN);
            return;
        }
        ui::toast(T(S_ND_WRITING), cfg::ACCENT);
        render(millis());
        ok = nfc::ndefWriteKind(ndType, a, b);
    }
    render(millis());
    if (ok) {
        // 写完重读一次卡，页面立即反映新内容
        char tn[26] = {0}, uid[26] = {0}, content[136] = {0};
        uint16_t cap = 0;
        bool locked = false;
        nfc::ndefReadCard(tn, sizeof(tn), uid, sizeof(uid), &cap, content, sizeof(content), &locked);
        snprintf(ndOld, sizeof(ndOld), "%s", content);
        snprintf(ndBuf1, sizeof(ndBuf1), "%s", content);
        ui::toast(ndBtnSel == 2 ? T(S_ND_ERASED) : T(S_ND_DONE), cfg::OK);
        M5.Speaker.tone(2800, 40);
    } else {
        ui::toast(nfc::lastError(), cfg::DANGER);
        M5.Speaker.tone(500, 100);
    }
}

// CAPTURE 屏按 L 打开的存档列表
static void drawSubLib() {
    ui::clear(cfg::BG);
    ui::statusBar(T(S_MENU_CAPTURE), T(S_LIB_TITLE), rf.present(), nfc::ready(), batPct());

    if (!capture::cardReady()) {
        ui::cn(10, 56, cfg::DANGER, T(S_NO_SD));
        ui::hint(T(S_HINT_BACK));
        return;
    }

    const int n = capture::cardCount();
    if (n <= 0) {
        ui::cn(10, 56, cfg::MUTED, T(S_LIB_EMPTY_SD));
        ui::hint(T(S_HINT_BACK));
        return;
    }

    ui::setFont(&fonts::Font0);
    const int rows = 6, rowH = 14;
    if (subLibSel < subLibTop) subLibTop = subLibSel;
    if (subLibSel >= subLibTop + rows) subLibTop = subLibSel - rows + 1;

    for (int i = 0; i < rows && subLibTop + i < n; i++) {
        const int idx = subLibTop + i;
        const int y = 22 + i * rowH;
        const bool cur = (idx == subLibSel);
        if (cur) ui::fill(2, y - 1, 236, rowH - 1, cfg::ACCENT);

        char lb[24], code[12];
        capture::cardLabel(idx, lb, sizeof(lb));
        capture::cardCode(idx, code, sizeof(code));

        const uint16_t ink  = cur ? cfg::BG : cfg::TEXT;
        const uint16_t dim  = cur ? cfg::BG : cfg::DIM;
        ui::textf(5, y, dim, "%d", idx + 1);
        // 名字占左边，右边还要留「频段 码值」的位置（约 10 个半角宽）
        const bool cjk = hasHighByte(lb);
        cutUtf8(lb, cjk ? 12 : 18);
        if (cjk) ui::cn(16, y, ink, lb);
        else ui::text(16, y, ink, lb);
        if (code[0] && strcmp(code, "--")) {
            ui::textfRight(233, y, dim, "%s %s", subBandName(idx), code);
        } else {
            ui::textfRight(233, y, dim, "%s RAW", subBandName(idx));
        }
    }

    if (subDelAsk) {
        // 删除确认：把要删的那条一起显示，红条替掉底部提示，不遮列表
        char nm[24];
        capture::cardLabel(subLibSel, nm, sizeof(nm));
        cutUtf8(nm, hasHighByte(nm) ? 6 : 10);
        char line[64];
        snprintf(line, sizeof(line), T(S_DEL_ASK), subLibSel + 1, nm);
        ui::fill(0, cfg::HINT_Y, cfg::W, cfg::HINT_H, cfg::DANGER);
        ui::cn(4, cfg::HINT_Y + 2, cfg::BG, line);
        return;
    }
    if (subRen) {
        // 输入条压在底部两行上，不影响上面的列表定位
        ui::fill(2, 108, 236, 13, cfg::SURFACE2);
        char line[30];
        snprintf(line, sizeof(line), "%-16s_", subRenBuf);
        ui::text(5, 110, cfg::ACCENT, line);
        ui::hint(T(S_RENAME_HINT));
    } else {
        ui::hint(T(S_LIB_OPEN));
    }
}

// NDEF 写卡屏：空闲态是 2×4 类型网格；输入态显示当前字段和已输内容
static void drawNdefW() {
    ui::clear(cfg::BG);
    ui::statusBar(T(S_MENU_NDEF), rf.present() ? "RF" : "NO RF", rf.present(), nfc::ready(), batPct());

    // ── 第一步：读卡 ──
    if (ndStage == 0) {
        ui::cn(6, 22, cfg::TEXT, T(S_ND_STEP1));
        ui::cn(6, 40, cfg::DIM, T(S_ND_STEP1_TIP));
        if (ndMismatch[0]) {
            ui::cn(6, 60, cfg::DANGER, T(S_ND_NOTNTAG));
            ui::cn(6, 74, cfg::DANGER, ndMismatch);
            ui::cn(6, 92, cfg::DIM, T(S_ND_RETRY));
        } else {
            ui::cn(6, 60, cfg::ACCENT, T(S_ND_PRESS_RD));
        }
        ui::hint(T(S_ND_HINT_RD));
        return;
    }

    // ── 第二步：卡信息 + 卡上内容 + 编辑框 + 按钮 ──
    // 紧凑排版（屏幕 128 高，提示条在 118）：所有元素互不重叠
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "%s  %s", ndCardName, ndCardUid);
    ui::setFont(&fonts::Font0);
    ui::text(6, 16, cfg::OK, hdr);
    ui::cnf(232, 16, cfg::DIM, "%uB", (unsigned)ndCardCap);

    // 卡片现有内容
    ui::cn(6, 30, cfg::DIM, T(S_ND_CONTENT));
    char clipped[64];
    snprintf(clipped, sizeof(clipped), "%s", ndOld[0] ? ndOld : T(S_ND_EMPTY));
    if (strlen(clipped) > 38) { clipped[36] = 0; strcat(clipped, ".."); }
    ui::text(64, 30, ndOld[0] ? cfg::TEXT : cfg::MUTED, clipped);

    // 锁定警示
    if (ndLocked) ui::cn(6, 44, cfg::DANGER, T(S_ND_LOCKED));

    // 编辑框
    ui::panel(4, 58, 232, 22, cfg::SURFACE, cfg::LINE, 3);
    char line[60];
    snprintf(line, sizeof(line), "%s_", ndBuf1);
    ui::text(10, 65, cfg::TEXT, line);

    // 三个按钮（TAB 循环切换，ENTER 执行）：类型 / 写入 / 清空
    ui::panel(4, 86, 76, 17, ndBtnSel == 0 ? cfg::SURFACE2 : cfg::SURFACE,
              ndBtnSel == 0 ? cfg::ACCENT : cfg::LINE, 3);
    char tl[20];
    snprintf(tl, sizeof(tl), T(S_ND_TYPE), TV(ND_TYPE[ndType]));
    ui::cn(10, 89, ndBtnSel == 0 ? cfg::TEXT : cfg::MUTED, tl);
    ui::panel(86, 86, 72, 17, ndBtnSel == 1 ? cfg::ACCENT : cfg::SURFACE,
              ndBtnSel == 1 ? cfg::ACCENT : cfg::LINE, 3);
    ui::cn(86 + 18, 89, ndBtnSel == 1 ? cfg::INK : cfg::MUTED, T(S_ND_WRITE));
    ui::panel(164, 86, 72, 17, ndBtnSel == 2 ? cfg::DANGER : cfg::SURFACE,
              ndBtnSel == 2 ? cfg::DANGER : cfg::LINE, 3);
    ui::cn(164 + 18, 89, ndBtnSel == 2 ? cfg::INK : cfg::MUTED, T(S_ND_ERASE));
    ui::hint(T(S_ND_HINT_MAIN));
}

static void render(uint32_t now) {
    switch (screen) {
        case SCR_MENU:    drawMenu();    break;
        case SCR_CAPTURE: if (subLibOpen) drawSubLib(); else drawCapture(); break;
        case SCR_SCAN:    drawScan();    break;
        case SCR_NFC:     drawNfc();     break;
        case SCR_EMU:     drawEmu();     break;
        case SCR_DET:     drawDet();     break;
        case SCR_NDEFW:   drawNdefW();   break;
        case SCR_INFO:    drawInfo();    break;
        case SCR_HELP:    drawHelp();    break;
        case SCR_MFC:     drawMfc();     break;
        case SCR_CPU:     drawCpu();     break;
    }
    ui::drawToast(now);
    ui::commit();
}

// ── 动作 ─────────────────────────────────────────────────
static void enterCapture() {
    screen = SCR_CAPTURE;
    // 保留上次的信号，从菜单来回切换不该丢掉
    if (capture::armed()) capture::disarm();
    rf.setBand(band);
    rf.idle();
}

static void enterScan() {
    screen = SCR_SCAN;
    if (capture::armed()) capture::disarm();
    rf.enterOokRx();
    memset(scanVal, -120, sizeof(scanVal));
    memset(scanPeak, -120, sizeof(scanPeak));
    memset(scanHit, 0, sizeof(scanHit));
    scanFloor = -100;
    sweepCount = 0;
    scanTop = -120;
    scanIdx = 0;
    scanTopF = 0;
    scanState = 0;
    scanDue = 0;
    scanHold = 0;
    scanRun = true;
    scanAt = 0;
}

static void leaveScan() {
    scanRun = false;
}

static void enterNfc() {
    // 读卡和模拟共用同一颗芯片的两种模式，互斥。以前进读卡屏只在轮询条件里
    // 加了 !emuRunning()，模拟一开着屏幕就永远空白，看着像"扫不出卡"。
    // 直接停掉，并说清楚为什么。
    if (nfc::emuRunning()) {
        nfc::emuStop();
        ui::toast(T(S_STOPPED_FOR_NFC), cfg::WARN);
    }
    if (nfc::mfcShellRunning()) nfc::mfcShellStop();   // Classic 壳同样独占芯片
    if (nfc::mfcFullRunning())  nfc::mfcFullStop();    // 完整模拟也是独占
    screen = SCR_NFC;
    card = nfc::Card{};
    s_bcard = nfc::CardB{};
    s_bCnt = s_bMiss = 0;
    nfcSt = nfc::ready() ? NFC_IDLE : NFC_ERROR;
    nfcAt = 0;
}

static void enterEmu() {
    libOpen = false;   // 重新进屏回到主视图，别留着上次的列表
    screen = SCR_EMU;
    if (capture::armed()) capture::disarm();
    rf.idle();
}

static void openScreen(uint8_t idx) {
    switch (idx) {
        case 0: enterCapture(); break;
        case 1: enterScan(); break;
        case 2: enterNfc(); break;
        case 3: enterEmu(); break;
        case 4: enterDet(); break;
        case 5: enterNdefW(); break;
        case 6: infoTop = 0; screen = SCR_INFO; break;
        case 7: helpFrom = SCR_MENU; helpPage = 0; screen = SCR_HELP; break;
    }
}

// H：任意界面一键帮助，再按 H 或 ESC 原路返回。帮助屏只是叠一层绘制，
// 不动 RF / 模拟 / 收录状态，所以返回时不需要重新进屏、也不能走 leaveScreen 的清理。
static void toggleHelp() {
    if (screen == SCR_HELP) screen = helpFrom;
    else { helpFrom = screen; helpPage = 0; screen = SCR_HELP; }
}

static void leaveScreen() {
    if (screen == SCR_HELP) { screen = helpFrom; return; }
    // 改名输入态：DEL 先退输入态，别直接关列表（否则改一半就被踢出去）
    if (subRen) { subRen = false; return; }
    // 卡库列表是 EMULATE 屏里的一层，先关层而不是退屏
    if (libOpen) {
        libOpen = false;
        libDelAsk = false;
        return;
    }
    if (screen == SCR_CAPTURE && subLibOpen) {
        subLibOpen = false;
        subDelAsk = false;
        return;
    }
    if (screen == SCR_CAPTURE && capture::armed()) capture::disarm();
    if (screen == SCR_SCAN) leaveScan();
    if (screen == SCR_NFC) {
        card = nfc::Card{};
        cloneArmed = false;   // 离开就读卡屏，别再挂着等待态
    }
    if (screen == SCR_MFC) nfc::mfcRelease();   // 交还射频，否则读卡页选不中卡
    if (screen == SCR_DET) nfc::mfcRelease();   // 提取后可能残留认证会话，同样交还
    if (screen == SCR_NDEFW) nfc::mfcRelease(); // 写卡后交还射频
    // 模拟（含 Classic 壳）是独占 RF 的，离开必须停掉，否则 NFC 读卡页会失效
    if (screen == SCR_EMU) { nfc::emuStop(); nfc::mfcShellStop(); nfc::mfcFullStop(); }
    screen = SCR_MENU;
    rf.setBand(band);
    rf.idle();
}

static void setBand(CapBand b) {
    band = b;
    if (capture::armed()) capture::disarm();
    rf.setBand(b);
    if (screen == SCR_SCAN) {
        memset(scanVal, -120, sizeof(scanVal));
        memset(scanPeak, -120, sizeof(scanPeak));
        scanTop = -120;
        scanIdx = 0;
        scanFloor = -100;
        sweepCount = 0;
        scanTopF = 0;
        rf.enterOokRx();
    }
    saveSettings();
}

static void toggleLearn() {
    if (capture::armed()) {
        capture::disarm();
        const auto& d = capture::decoded();
        if (d.ok) {
            capture::save();
            ui::toast(T(S_CAPTURE_DONE), cfg::OK);
            M5.Speaker.tone(2200, 30);
        } else if (capture::hasData()) {
            ui::toast(T(S_GOT_RAW), cfg::WARN);
        } else {
            ui::toast(T(S_NO_SIG), cfg::DANGER);
        }
    } else {
        capture::clear();
        capLabel[0] = 0;      // 重新采集，之前载入的那条名字就作废了
        capture::arm();
        M5.Speaker.tone(1200, 20);
    }
}

static void doReplay() {
    if (!txAllowed) {
        ui::toast(T(S_TX_LOCK_HINT), cfg::WARN);
        return;
    }
    if (!capture::hasData()) {
        ui::toast(T(S_NOTHING_REPLAY), cfg::WARN);
        return;
    }
    bool ok = capture::replay(true);
    ui::toast(ok ? T(S_REPLAYED) : capture::replayHint(), ok ? cfg::OK : cfg::DANGER);
}

static void pollNfc() {
    nfcSt = NFC_SCANNING;
    bool found = nfc::scan(card);
    nfcSt = found ? NFC_FOUND : NFC_IDLE;
    if (found) {
        nfcMisses = 0;
        s_bcard = nfc::CardB{};   // A 卡优先，清掉 Type B 显示
        s_bCnt = s_bMiss = 0;
        M5.Speaker.tone(2600, 25);
        return;
    }

    // 连续扫不到就怀疑芯片自己的状态，而不是"没卡"。
    // ST25R3916 被反复切模式、SPI 偶发错位后可能卡在发不出去的中间态，
    // 表现就是"NFC 有时失灵，重启才好"。这里每 8 次落空重初始化一次，
    // 几百毫秒的代价换掉一个重启。
    if (++nfcMisses >= 8) {
        nfcMisses = 0;
        nfc::recover();
    }
}

// 把手上这张卡整张抄下来，之后想模拟就模拟它。
// 读卡和模拟共用同一组 SPI、同一颗芯片，所以必须先停模拟才能读。
// 进入收录模式：常驻等卡，没有超时，按 ENTER / 空格 / ESC 随时退出。
// 读卡和模拟共用同一颗芯片，所以先停模拟。
static void enterCloneMode() {
    if (nfc::emuRunning()) nfc::emuStop();
    cloneArmed = true;
    cloneScanAt = 0;
    cloneTries = 0;
    card = nfc::Card{};
    s_bcard = nfc::CardB{};
    s_bCnt = s_bMiss = 0;
    nfcSt = NFC_SCANNING;
    nfcAt = 0;
    ui::toast(T(S_PLACE_AUTO), cfg::ACCENT);
}

static void cancelCloneMode() {
    cloneArmed = false;
    nfcSt = NFC_IDLE;
    nfcAt = millis() + 400;
    ui::toast(T(S_CANCELLED), cfg::MUTED);
}

// 主循环每 180ms 调一次：一次握手把卡整片抄下来。
// 没扫到卡是最正常的中间状态，不提示、不退出，让用户可以慢慢挪位置；
// 只有「卡在但读不了」这种硬错误才说清楚原因并收工。
static void cloneStep() {
    ++cloneTries;

    nfc::Tag t{};
    if (!nfc::clonePoll(t)) {
        const char* e = nfc::lastError();
        if (e && e[0]) {
            if (strstr(e, "not clonable")) {
                cloneArmed = false;
                ui::toast(T(S_MIFARE_NO), cfg::DANGER);
            } else if (strstr(e, "not supported")) {
                cloneArmed = false;
                ui::toast(T(S_TAG_UNSUPPORTED), cfg::DANGER);
            } else if (strstr(e, "read failed")) {
                cloneArmed = false;
                ui::toast(T(S_READ_FAIL), cfg::WARN);
            }
        }
        // 找了很久还没有，重初始化一次芯片，免得用户以为要按 RESET
        if (cloneTries % 60 == 0) nfc::recover();
        return;
    }

    if (!nfc::cloneApply(t)) {
        cloneArmed = false;
        ui::toast(nfc::lastError(), cfg::DANGER);
        return;
    }

    // cloneSave 内部会 libAdd + 把这张设为当前卡 + 写 NVS。
    // 别直接 libAdd：那样 cur 还是旧值，列表里没有 * 标记，开机也不会恢复。
    const bool saved = nfc::cloneSave();
    const int cur = nfc::libCurrent();

    cloneArmed = false;
    nfcSt = NFC_FOUND;
    nfcAt = millis();

    // 收录完把卡片信息留在屏幕上，用户一眼能看到收了什么
    card = nfc::Card{};
    card.present = true;
    snprintf(card.uid, sizeof(card.uid), "%s", nfc::emuUidText());
    snprintf(card.type, sizeof(card.type), "%s", nfc::tagTypeName(t.typeCode));
    card.atqa = t.atqa;
    card.sak = t.sak;
    card.blocks = (uint16_t)(t.userLen / 4 + 4);
    card.ndefCapable = false;

    if (!saved) {
        ui::toast(strstr(nfc::lastError(), "full") ? T(S_LIB_FULL) : T(S_SAVE_FAIL), cfg::WARN);
    } else {
        char msg[48];
        snprintf(msg, sizeof(msg), T(S_SAVED_N), cur + 1, nfc::libCount());
        ui::toast(msg, cfg::OK);
    }
    M5.Speaker.tone(3200, 45);
}

static void toggleEmu() {
    if (nfc::mfcFullRunning()) {    // Classic 完整模拟归 ENTER 开关管
        nfc::mfcFullStop();
        ui::toast(T(S_EMU_STOPPED), cfg::MUTED);
        return;
    }
    if (nfc::mfcShellRunning()) {   // Classic 壳模拟也归 ENTER 开关管
        nfc::mfcShellStop();
        ui::toast(T(S_EMU_STOPPED), cfg::MUTED);
        return;
    }
    if (nfc::emuRunning()) {
        nfc::emuStop();
        ui::toast(T(S_EMU_STOPPED), cfg::MUTED);
    } else if (nfc::emuStart()) {
        ui::toast(T(S_EMU_STARTED), cfg::OK);
        M5.Speaker.tone(2000, 25);
    } else {
        ui::toast(nfc::lastError(), cfg::DANGER);
    }
}

// ── 按键 ─────────────────────────────────────────────────
static void runMfcHunt(uint32_t secs);   // 前置声明：onEnter(SCR_DET) 在定义前调用

static void onEnter() {
    if (subDelAsk) {
        // 二次确认通过：真正删除
        const int n = capture::cardCount();
        if (subLibSel >= 0 && subLibSel < n) {
            capture::cardDelete(subLibSel);
            if (subLibSel >= capture::cardCount() && subLibSel > 0) subLibSel--;
            ui::toast(T(S_DELETED), cfg::WARN);
            M5.Speaker.tone(600, 25);
        }
        subDelAsk = false;
        return;
    }
    if (subRen) { subRenCommit(); return; }
    if (subLibOpen) {
        // 列表里 ENTER = 把这条存档载入缓冲区，接着就能按 R 重放
        if (capture::cardLoad(subLibSel)) {
            subLibOpen = false;
            band = (CapBand)capture::data().band;
            rf.setBand(band);
            capture::cardLabel(subLibSel, capLabel, sizeof(capLabel));
            char msg[56];
            snprintf(msg, sizeof(msg), "%s %s %sMHz", T(S_LOADED_SD), capLabel, CapCC1101::bandName(band));
            ui::toast(msg, cfg::OK);
        } else {
            ui::toast(T(S_READ_FAIL), cfg::DANGER);
        }
        return;
    }
    if (libDelAsk) {
        // 二次确认通过：真正删卡
        const int n = nfc::libCount();
        if (libSel >= 0 && libSel < n) {
            const bool wasCur = (libSel == nfc::libCurrent());
            nfc::libRemove(libSel);
            nfc::libPersist();
            if (libSel >= nfc::libCount() && libSel > 0) libSel--;
            if (wasCur && nfc::emuRunning()) {   // 删掉的正是正在模拟的那张
                nfc::emuStop();
                nfc::emuStart();
            }
            ui::toast(T(S_DELETED), cfg::WARN);
            M5.Speaker.tone(600, 25);
        }
        libDelAsk = false;
        return;
    }
    if (libOpen) {
        // 列表里 ENTER = 用这张卡
        const int nfcN = nfc::libCount();
        if (libSel < nfcN) {
            if (nfc::libSelect(libSel)) {
                const bool was = nfc::emuRunning();
                if (was) { nfc::emuStop(); nfc::emuStart(); }   // 换内存后要让芯片重读
                libOpen = false;
                emuKind = 1;   // NTAG 存档
                char msg[24];
                snprintf(msg, sizeof(msg), T(S_USING_CARD), libSel + 1);
                ui::toast(msg, cfg::OK);
            } else {
                ui::toast(nfc::lastError(), cfg::DANGER);
            }
        } else if (nfc::emuRunning() || nfc::mfcFullRunning()) {
            // NTAG / Classic 壳 / Classic 完整模拟共用芯片，互斥
            ui::toast("先停止当前模拟(ENTER)", cfg::WARN);
        } else {
            // MFC 存档：载入 → 用存档 UID 起 Classic 壳模拟
            const int mi = libSel - nfcN;
            if (mi >= mfcLibN || !mfc::load(mi)) {
                ui::toast("存档载入失败", cfg::DANGER);
            } else if (nfc::mfcShellRunning()) {
                nfc::mfcShellStop();   // 换卡前先停掉旧的
            }
            uint8_t uid[7] = {0};
            const int ul = parseUidHex(mfc::card().uid, uid, 7);
            if (ul < 4) {
                ui::toast("存档里没有可用 UID", cfg::DANGER);
            } else if (nfc::mfcShellStart(uid)) {
                libOpen = false;
                emuKind = 2;   // Classic 存档
                ui::toast("Classic 壳模拟中(仅UID)", cfg::OK);
                M5.Speaker.tone(2000, 25);
            } else {
                ui::toast(nfc::lastError(), cfg::DANGER);
            }
        }
        return;
    }
    if (screen == SCR_MENU) {
        openScreen(menuSel);
    } else if (screen == SCR_CAPTURE) {
        toggleLearn();
    } else if (screen == SCR_NFC) {
        // 统一语义：ENTER 就是本屏主操作（收录 / 取消收录）
        if (cloneArmed) cancelCloneMode();
        else enterCloneMode();
    } else if (screen == SCR_MFC) {
        mfcCrack();
    } else if (screen == SCR_DET) {
        runMfcHunt(20);   // ENTER：20 秒采集 + 自动求解 + 密钥注入引擎
    } else if (screen == SCR_NDEFW) {
        ndEnter();        // 选类型 / 输入字段 / 收工写卡，全在 ndEnter 里
    } else if (screen == SCR_EMU) {
        toggleEmu();
    } else if (screen == SCR_SCAN) {
        scanRun = !scanRun;
    }
}

static void onSpace() {
    switch (screen) {
        case SCR_MENU:    openScreen(menuSel); break;
        case SCR_CAPTURE: toggleLearn(); break;
        case SCR_SCAN:    scanRun = !scanRun; break;
        case SCR_NFC:     if (cloneArmed) cancelCloneMode(); else pollNfc(); break;
        case SCR_EMU:     if (!libOpen) toggleEmu(); break;
        default: break;
    }
}

static void onChar(char c) {
    // 改名输入态优先吃掉所有字符：这时候 H（帮助）、G（切语言）、数字（切频段）
    // 都必须当普通字母进名字，否则根本打不出 "help" 这种名字。
    if (subRen) {
        if (c == ';' || c == '.') return;                  // 方向键别当字符
        if (c >= 0x20 && c < 0x7f && subRenLen < (int)sizeof(subRenBuf) - 1) {
            subRenBuf[subRenLen++] = c;
            subRenBuf[subRenLen] = 0;
        }
        return;
    }
    // NDEF 已读卡：字符全部进编辑框
    if (screen == SCR_NDEFW && ndStage == 1) {
        const int len = (int)strlen(ndBuf1);
        if (c >= 0x20 && c < 0x7f && len < 54) { ndBuf1[len] = c; ndBuf1[len + 1] = 0; }
        return;
    }
    if (c == ' ') return;

    // H 全局优先：任何界面都能一键看帮助，再按一次或 ESC 原路返回
    if (c == 'h' || c == 'H') { toggleHelp(); return; }

    // G 全局：中英界面一键切换，写 NVS，重启后保持
    if (c == 'g' || c == 'G') { toggleLang(); return; }

    // 数字键：菜单里是直选，其它界面是切频段
    if (c >= '1' && c <= '8') {
        if (screen == SCR_MENU) {
            menuSel = c - '1';
            openScreen(menuSel);
        } else if (screen == SCR_INFO || screen == SCR_HELP || screen == SCR_DET) {
            // 无效，保持安静
        } else if (screen != SCR_EMU) {
            // EMU 页跟 sub-GHz 无关，别把频段也改了
            if (c <= '4') setBand((CapBand)(c - '1'));
        }
        return;
    }

    switch (screen) {
        case SCR_MENU:
            if (c == ';') menuSel = (menuSel + MENU_N - 1) % MENU_N;
            else if (c == '.') menuSel = (menuSel + 1) % MENU_N;
            break;

        case SCR_CAPTURE:
            if (subLibOpen) {
                const int n = capture::cardCount();
                // 确认态里任何字符键都算取消（ENTER/DEL 在上面已经先处理了）
                if (subDelAsk) { subDelAsk = false; break; }
                if (c == ';' && n > 0) subLibSel = (subLibSel + n - 1) % n;
                else if (c == '.' && n > 0) subLibSel = (subLibSel + 1) % n;
                else if (c == 'l' || c == 'L') { subLibOpen = false; subDelAsk = false; }
                else if (c == 'n' || c == 'N') subRenStart();
                else if ((c == 'd' || c == 'D') && n > 0) {
                    // 只进入确认态，不真删；ENTER 才删
                    subDelAsk = true;
                    M5.Speaker.tone(900, 15);
                }
                break;
            }
            if (c == 'r' || c == 'R') { if (!capture::armed()) doReplay(); }
            else if (c == 'c' || c == 'C') { capture::clear(); capLabel[0] = 0; }
            else if (c == 's' || c == 'S') {
                // 存到 SD 卡（多条并存，不再只留 NVS 那一份）
                if (!capture::hasData()) ui::toast(T(S_NOTHING_REPLAY), cfg::WARN);
                else if (!capture::cardReady()) ui::toast(T(S_NO_SD), cfg::DANGER);
                else if (capture::cardSave()) ui::toast(T(S_SAVED_SD), cfg::OK);
                else ui::toast(T(S_SAVE_FAIL_SD), cfg::DANGER);
            } else if (c == 'l' || c == 'L') {
                capture::cardBegin();
                subLibSel = 0;
                subLibTop = 0;
                subLibOpen = true;
            } else if (c == ';') setBand((CapBand)((band + 3) % 4));
            else if (c == '.') setBand((CapBand)((band + 1) % 4));
            break;

        case SCR_SCAN:
            if (c == 'c' || c == 'C') {
                memset(scanPeak, -120, sizeof(scanPeak));
                memset(scanHit, 0, sizeof(scanHit));
                scanTop = -120;
            } else if (c == ';') setBand((CapBand)((band + 3) % 4));
            else if (c == '.') setBand((CapBand)((band + 1) % 4));
            break;

        case SCR_NFC:
            if (c == 'd' || c == 'D') {
                if (card.present) {
                    nfc::readNdef(card);
                    M5.Speaker.tone(3000, 25);
                }
            } else if (c == 'k' || c == 'K') {
                // 兼容老习惯；界面上已经统一成 ENTER，不再宣传这个字母键
                if (cloneArmed) cancelCloneMode();
                else enterCloneMode();
            } else if (c == 'm' || c == 'M') {
                // Classic 专属：进扇区矩阵 / 字典破解页。
                // mfc::ready() = 内存里已有卡数据（刚破解过或 load 了存档），
                // 这时即使没贴卡也放行 —— 写卡流程「load 存档 → 贴目标卡 → W」
                // 需要先空手进 MFC 页。
                if ((card.present && strstr(card.type, "MIFARE Classic")) || mfc::ready()) mfcEnter();
                else if (card.present) ui::toast("不是 Classic 卡", cfg::WARN);
                else ui::toast(T(S_WAIT_CARD), cfg::WARN);
            } else if (c == 'c' || c == 'C') {
                // CPU 卡（银行卡 / 交通联合）：进卡信息页并自动读取
                cpuEnter();
            }
            break;

        case SCR_CPU:
            if (s_cpuBusy) break;
            if (c == 'r' || c == 'R') {
                cpuEnter();
            }
            break;

        case SCR_MFC:
            if (mfcBusy) break;
            if (c == 'r' || c == 'R') {
                if (mfc::probe()) ui::toast("已重读卡片", cfg::OK);
                else ui::toast(mfc::lastError(), cfg::DANGER);
            } else if (c == 's' || c == 'S') {
                if (mfc::save("")) ui::toast("已存档到 SD", cfg::OK);
                else ui::toast(mfc::lastError(), cfg::DANGER);
            } else if (c == 'w' || c == 'W') {
                // 克隆：把内存里的卡数据（刚破解的或 load 的存档）写回实体卡。
                // 块 0（UID）不写、trailer 不写 —— 访问位写错会锁死目标卡。
                // 目标类型不符时 writeAll 会给出明确报错（目标卡无响应/写失败）。
                if (!mfc::ready()) {
                    ui::toast("没有卡数据，先破解或 load", cfg::WARN);
                    break;
                }
                mfcBusy = true;
                mfcT0 = millis();
                s_wBlk = 0;
                const int wr = mfc::writeAll(false, mfcWTick, nullptr);
                mfcBusy = false;
                render(millis());
                if (wr > 0) ui::toast("写卡完成", cfg::OK);
                else ui::toast(mfc::lastError(), cfg::DANGER);
            } else if (c == 'e' || c == 'E') {
                // 完整模拟：用当前卡数据 + 每扇区密钥起 Crypto1 卡模拟，
                // 让读卡器做真认证并读扇区（区别于只读 UID 的壳模拟）。
                if (!mfc::ready()) {
                    ui::toast("没有卡数据，先破解或 load", cfg::WARN);
                    break;
                }
                if (nfc::mfcShellRunning()) nfc::mfcShellStop();
                if (nfc::emuRunning()) nfc::emuStop();
                uint8_t fuid[7] = {0};
                const int ful = parseUidHex(mfc::card().uid, fuid, 7);
                if (ful < 4) {
                    ui::toast("存档里没有可用 UID", cfg::DANGER);
                    break;
                }
                if (nfc::mfcFullStart(fuid)) {
                    screen = SCR_EMU;
                    emuKind = 2;
                    libOpen = false;
                    ui::toast(T(S_FULL_STARTED), cfg::OK);
                    M5.Speaker.tone(2400, 25);
                } else {
                    ui::toast(nfc::lastError(), cfg::DANGER);
                }
            }
            break;

        case SCR_DET:
            // K 快捷键直达这里；本屏无字符键
            break;

        case SCR_NDEFW:
            if (c == 'r' || c == 'R') { ndStage = 0; ndMismatch[0] = 0; ndReadCard(); }
            break;

        case SCR_HELP: {
            const int np = helpPages();
            if (c == ';') helpPage = (helpPage + np - 1) % np;
            else if (c == '.') helpPage = (helpPage + 1) % np;
            break;
        }

        case SCR_EMU:
            // 列表打开时独占按键，别让 N/U/B 这些把状态搞乱
            if (libOpen) {
                const int n = libTotal();
                const int nfcN = nfc::libCount();
                // 确认态：任何字符键都取消（ENTER/DEL 已在上层处理）
                if (libDelAsk) { libDelAsk = false; break; }
                if (n <= 0) {
                    if (c == 'l' || c == 'L') libOpen = false;
                    break;
                }
                if (c == ';') libSel = (libSel + n - 1) % n;
                else if (c == '.') libSel = (libSel + 1) % n;
                else if (c == 'l' || c == 'L') { libOpen = false; libDelAsk = false; }
                else if ((c == 'd' || c == 'D') && libSel < nfcN) {
                    libDelAsk = true;      // 只进确认态，ENTER 才真删（MFC 存档不能在这删）
                    M5.Speaker.tone(900, 15);
                } else if ((c == 'f' || c == 'F') && libSel >= nfcN) {
                    // 从 Classic 存档启动完整模拟：先载入存档，再用存档数据起状态机
                    if (nfc::emuRunning()) nfc::emuStop();
                    if (nfc::mfcShellRunning()) nfc::mfcShellStop();
                    if (nfc::mfcFullRunning()) nfc::mfcFullStop();
                    const int mi = libSel - nfcN;
                    if (mi >= mfcLibN || !mfc::load(mi)) {
                        ui::toast("存档载入失败", cfg::DANGER);
                        break;
                    }
                    uint8_t fuid[7] = {0};
                    const int ful = parseUidHex(mfc::card().uid, fuid, 7);
                    if (ful < 4) {
                        ui::toast("存档里没有可用 UID", cfg::DANGER);
                        break;
                    }
                    if (nfc::mfcFullStart(fuid)) {
                        libOpen = false;
                        emuKind = 2;
                        ui::toast(T(S_FULL_STARTED), cfg::OK);
                        M5.Speaker.tone(2400, 25);
                    } else {
                        ui::toast(nfc::lastError(), cfg::DANGER);
                    }
                }
                break;
            }

            if (c == 'l' || c == 'L') {
                // 打开卡库列表，光标停在当前这张上；同时刷新 MFC 存档名缓存
                libOpen = true;
                libSel = nfc::libCurrent() > 0 ? nfc::libCurrent() : 0;
                libTop = 0;
                mfcLibN = capture::cardReady() ? mfc::list(mfcLibNames, 8) : 0;
                if (libSel >= libTotal()) libSel = 0;
            } else if (c == 'n' || c == 'N') {
                // 克隆模式下内容来自真卡原始页，改内置 NDEF 不会生效，直接说清楚
                if (nfc::cloneActive()) {
                    ui::toast(T(S_CLONE_MODE), cfg::WARN);
                } else {
                    nfc::emuCycleContent();
                    ui::toast(nfc::emuContentText(), cfg::ACCENT);
                }
            } else if (c == 'u' || c == 'U') {
                if (nfc::cloneActive()) {
                    ui::toast(T(S_CLONE_MODE), cfg::WARN);
                } else {
                    nfc::emuRandomUid();   // 换一张"新卡"，免得两次读是同一个号
                    ui::toast(nfc::emuUidText(), cfg::ACCENT);
                }
            } else if (c == 'b' || c == 'B') {
                const bool was = nfc::emuRunning();
                nfc::cloneDisable();   // 回内置 NDEF；存档留着，L 能取回来
                emuKind = 0;           // 内置 NDEF 没有可写存档
                if (was) {
                    nfc::emuStop();
                    nfc::emuStart();
                }
                ui::toast(T(S_BACK_BUILTIN), cfg::ACCENT);
            } else if (c == 'w' || c == 'W') {
                // 写卡按 emuKind 分流：NTAG 存档走页写回，Classic 存档走
                // mfc::writeAll。写入前 targetDetect 验证目标家族，不符直接
                // 提示"卡片不对应"，绝不硬写（Classic 流程套 NTAG 会没反应）。
                if (nfc::emuRunning()) {
                    ui::toast("先停止当前模拟(ENTER)", cfg::WARN);
                    break;
                }
                if (emuKind == 1) {
                    // ── NTAG 存档 → 实体 NTAG 卡 ──
                    const nfc::Tag* t = (nfc::libCurrent() >= 0) ? nfc::libGet(nfc::libCurrent()) : nullptr;
                    if (!t || !t->valid || !t->userLen) {
                        ui::toast("没有 NTAG 存档，先在卡库(L)选一张", cfg::WARN);
                        break;
                    }
                    char tn[26];
                    const nfc::TgtKind k = nfc::targetDetect(tn, sizeof(tn));
                    if (k == nfc::TgtKind::None) {
                        ui::toast("目标卡无响应，贴上要写的卡", cfg::DANGER);
                        break;
                    }
                    if (k != nfc::TgtKind::NTAG) {
                        char msg[64];
                        snprintf(msg, sizeof(msg), "卡片不对应:载入NTAG 贴的是%s", tn);
                        ui::toast(msg, cfg::DANGER);
                        break;
                    }
                    ui::toast("贴 NTAG 卡,写卡中...", cfg::ACCENT);
                    render(millis());
                    const bool ok = nfc::ntagWriteArchive(*t);
                    render(millis());
                    if (ok) {
                        ui::toast("写卡完成", cfg::OK);
                        M5.Speaker.tone(2800, 40);
                    } else {
                        ui::toast(nfc::lastError(), cfg::DANGER);
                    }
                } else if (emuKind == 2 && mfc::ready()) {
                    // ── Classic 存档 → 实体 CUID/M1 卡 ──
                    char tn[26];
                    const nfc::TgtKind k = nfc::targetDetect(tn, sizeof(tn));
                    if (k == nfc::TgtKind::None) {
                        ui::toast("目标卡无响应，贴上要写的卡", cfg::DANGER);
                        break;
                    }
                    if (k != nfc::TgtKind::Classic) {
                        char msg[64];
                        snprintf(msg, sizeof(msg), "卡片不对应:载入Classic 贴的是%s", tn);
                        ui::toast(msg, cfg::DANGER);
                        break;
                    }
                    const bool wasShell = nfc::mfcShellRunning();
                    const bool wasFull  = nfc::mfcFullRunning();
                    uint8_t suid[7] = {0};
                    if (wasShell || wasFull) {
                        parseUidHex(mfc::card().uid, suid, 7);
                        if (wasShell) nfc::mfcShellStop();   // 写卡要用读卡器模式
                        if (wasFull)  nfc::mfcFullStop();
                    }
                    ui::toast("贴空白卡,写卡中...", cfg::ACCENT);
                    mfcBusy = true;
                    mfcT0 = millis();
                    s_wBlk = 0;
                    const int wr = mfc::writeAll(false, mfcWTick, nullptr);
                    mfcBusy = false;
                    render(millis());
                    if (wr > 0) {
                        ui::toast("写卡完成", cfg::OK);
                        M5.Speaker.tone(2800, 40);
                    } else {
                        ui::toast(mfc::lastError(), cfg::DANGER);
                    }
                    if (wasShell && suid[0]) nfc::mfcShellStart(suid);   // 还原写卡前状态
                    if (wasFull  && suid[0]) nfc::mfcFullStart(suid);
                } else {
                    ui::toast("先在卡库(L)选一张存档", cfg::WARN);
                }
            }
            break;

        case SCR_INFO:
            if (c == ';' || c == '.') {
                // 信息页滚动：行数多于一屏时上下翻（drawInfo 里钳制边界）
                if (c == ';' && infoTop > 0) infoTop--;
                else if (c == '.') infoTop++;
            } else if (c == 't' || c == 'T') {
                txAllowed = !txAllowed;
                saveSettings();
                ui::toast(txAllowed ? T(S_TX_ARM_ANT) : T(S_TX_LOCKED), txAllowed ? cfg::WARN : cfg::OK);
            } else if (c == 'c' || c == 'C') {
                capture::clear();
                ui::toast(T(S_CAP_CLEARED), cfg::MUTED);
            }
            break;
    }
}

// ── MFC 密钥提取（Detect Reader）入口 ────────────────────
// 主菜单第 5 项 / 顶层快捷键 K 进入，ENTER 触发；与串口 "mfc hunt" 同一条路径。
// 自治模式：采集 → 写 SD → 自动求解 → 密钥注入 mfc 引擎 → 密钥写 SD。
static void runMfcHunt(uint32_t secs) {
    capture::cardBegin();   // 先挂 SD（射频启动前挂载，避免 SPI 总线冲突）
    Serial.printf("MFC hunt %lus (hotkey): capture -> SD -> auto solve\n",
                  (unsigned long)secs);
    bool ok = nfc::mfcDetectRun(secs, nullptr);
    if (!ok) {
        Serial.printf("ERR mfc hunt detect: %s\n", nfc::lastError());
        ui::toast("提取失败：没抓到认证对", cfg::DANGER);
        return;
    }
    nfc::mfcDetectSaveSD();
    const bool solved = nfc::mfcDetectAutoSolveSD();
    if (solved) {
        const int inj = nfc::mfcDetectInjectKeys();
        char t[56];
        snprintf(t, sizeof(t), "密钥已注入 x%d，已存入字典", inj);
        ui::toast(t, cfg::OK);
        Serial.println("MFC hunt done. Files: /caplab/mfc_cap.txt /caplab/mfc_key.txt");
    } else {
        ui::toast("求解失败，原始数据已存 SD", cfg::WARN);
    }
    render(millis());
}

static void handleKeys() {
    if (!M5Cardputer.Keyboard.isPressed()) return;

    auto st = M5Cardputer.Keyboard.keysState();

    // 诊断：记录最近一次按键事件，串口 stat 里能看到
    snprintf(g_lastKey, sizeof(g_lastKey), "d%d s%d e%d t%d w%d", (int)st.del, (int)st.space,
             (int)st.enter, (int)st.tab, (int)st.word.size());

    // ESC：全局返回。本键盘没有物理 ESC 键，用左上角 ` 键（标准键盘 ESC 的
    // 位置）和 OPT 键共同实现。DEL 只负责删除，两者职责彻底分开。
    bool esc = st.opt;
    for (auto c : st.word) if (c == '`') esc = true;
    if (esc) {
        if (subDelAsk) { subDelAsk = false; delSwallowUntil = millis() + 250; return; }
        if (libDelAsk) { libDelAsk = false; delSwallowUntil = millis() + 250; return; }
        if (subRen) { subRen = false; return; }   // 输入态先退出输入，再按一次才返回
        if (screen != SCR_MENU) leaveScreen();
        return;
    }

    if (st.del) {
        // 取消确认后 250ms 内的 DEL 一律吞掉：确认态里按 DEL 只是"取消"，
        // 不该顺带把列表也关掉（键盘库对同一次按键会给出两条事件）
        if ((int32_t)(millis() - delSwallowUntil) < 0) return;
        if (subDelAsk) { subDelAsk = false; delSwallowUntil = millis() + 250; return; }
        if (libDelAsk) { libDelAsk = false; delSwallowUntil = millis() + 250; return; }
        if (subRen) { subRenBack(); return; }
        if (screen == SCR_NDEFW && ndStage == 1) { ndBack(); return; }   // 编辑态：退格
        return;   // DEL 只删除；返回一律用 ESC
    }
    if (st.enter) { onEnter(); return; }
    if (st.space) {
        if (subRen) {
            if (subRenLen < (int)sizeof(subRenBuf) - 1) {
                subRenBuf[subRenLen++] = ' ';
                subRenBuf[subRenLen] = 0;
            }
            return;
        }
        if (screen == SCR_NDEFW && ndStage == 1) {   // 空格也是合法内容（URL/文本常有）
            const int len = (int)strlen(ndBuf1);
            if (len < 54) { ndBuf1[len] = ' '; ndBuf1[len + 1] = 0; }
            return;
        }
        onSpace();
        return;
    }
    if (st.tab && screen == SCR_NDEFW && ndStage == 1) {
        ndBtnSel = (ndBtnSel + 1) % 3;   // TAB 在 类型 / 写入 / 清空 三个按钮间循环
        return;
    }

    for (auto c : st.word) {
        // 快捷键 K：顶层直达「密钥提取」（Detect Reader）。
        // H 已被全局帮助占用，不能再用；重命名输入态下不触发避免误按。
        if ((c == 'k' || c == 'K') && !subRen && screen == SCR_MENU) {
            enterDet();
            return;
        }
        onChar(c);
    }
}

// ── 串口调试协议 ─────────────────────────────────────────
static const char* B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint8_t* s_rle = nullptr;

static void cmdSnap() {
    render(millis());
    size_t n = 0;
    const uint8_t* raw = ui::framebuffer(n);
    const uint16_t* px = (const uint16_t*)raw;
    const size_t total = (size_t)cfg::W * cfg::H;

    // 波形密集时游程会很多，缓冲一次性分配 100KB（本机无 PSRAM，走内部 RAM）
    const size_t cap = 100000;
    if (!s_rle) {
        s_rle = (uint8_t*)malloc(cap);
        if (!s_rle) {
            Serial.println("ERR snap nomem");
            return;
        }
    }

    // RLE：界面大片纯色，压缩后只有 2~8KB，USB CDC 也不会丢
    size_t k = 0;
    size_t i = 0;
    while (i < total && k + 3 <= cap) {
        uint16_t c = px[i];
        size_t run = 1;
        while (i + run < total && px[i + run] == c && run < 255) run++;
        s_rle[k++] = (uint8_t)run;
        s_rle[k++] = (uint8_t)(c & 0xFF);
        s_rle[k++] = (uint8_t)(c >> 8);
        i += run;
    }

    Serial.printf("SNAP %d %d RLE %u\n", cfg::W, cfg::H, (unsigned)(k / 3));

    char out[180];
    size_t o = 0;
    for (size_t j = 0; j < k; j += 3) {
        uint32_t v = (uint32_t)s_rle[j] << 16;
        if (j + 1 < k) v |= (uint32_t)s_rle[j + 1] << 8;
        if (j + 2 < k) v |= (uint32_t)s_rle[j + 2];
        out[o++] = B64[(v >> 18) & 63];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = B64[(v >> 6) & 63];
        out[o++] = B64[v & 63];
        if (o >= 176) {
            Serial.write((const uint8_t*)out, o);
            o = 0;
        }
    }
    if (o) Serial.write((const uint8_t*)out, o);
    Serial.flush();
    Serial.println();
}

// ── MIFARE Classic 串口命令 ──────────────────────────────
static uint8_t mfcSectorOf(uint8_t blk) {
    return (blk < 128) ? (uint8_t)(blk / 4) : (uint8_t)(32 + (blk - 128) / 16);
}

static void mfcPrintCard(const char* tag) {
    const auto& c = mfc::card();
    int rd = 0;
    for (int i = 0; i < c.blocks; i++) rd += c.blkOk[i] ? 1 : 0;
    Serial.printf("OK mfc %s %s uid=%s atqa=%04X sak=%02X sectors=%u blocks=%u bytes=%u keysA=%u keysB=%u read=%d\n",
                  tag, c.type, c.uid, c.atqa, c.sak, c.sectors, c.blocks, c.bytes,
                  (unsigned)__builtin_popcountll(c.haveA), (unsigned)__builtin_popcountll(c.haveB), rd);
}

static void mfcPrintKeys() {
    const auto& c = mfc::card();
    char a[13], b[13];
    for (int s = 0; s < c.sectors; s++) {
        const bool ha = (c.haveA >> s) & 1;
        const bool hb = (c.haveB >> s) & 1;
        if (!ha && !hb) continue;
        if (ha) snprintf(a, sizeof(a), "%02X%02X%02X%02X%02X%02X", c.keyA[s][0], c.keyA[s][1], c.keyA[s][2],
                         c.keyA[s][3], c.keyA[s][4], c.keyA[s][5]);
        if (hb) snprintf(b, sizeof(b), "%02X%02X%02X%02X%02X%02X", c.keyB[s][0], c.keyB[s][1], c.keyB[s][2],
                         c.keyB[s][3], c.keyB[s][4], c.keyB[s][5]);
        Serial.printf("MFC K%02d A=%s B=%s\n", s, ha ? a : "--------", hb ? b : "--------");
    }
}

static void mfcShow(int from, int to) {
    const auto& c = mfc::card();
    if (to > c.blocks) to = c.blocks;
    for (int b = from; b < to; b++) {
        if (!c.blkOk[b]) {
            Serial.printf("MFC B%03d --\n", b);
            continue;
        }
        const uint8_t* p = c.data + (size_t)b * 16;
        Serial.printf("MFC B%03d ", b);
        for (int i = 0; i < 16; i++) Serial.printf("%02X", p[i]);
        Serial.println();
    }
}

static void cmdMfc(const char* arg) {
    char sub[16] = "";
    const char* rest = nullptr;
    if (arg && *arg) {
        snprintf(sub, sizeof(sub), "%s", arg);
        char* sp = strchr(sub, ' ');
        if (sp) *sp = 0;
        rest = arg + strlen(sub);
        while (*rest == ' ') rest++;
        if (!*rest) rest = nullptr;
    }

    if (!strcmp(sub, "detect")) {
        // mfc detect [秒] [uidhex] —— 模拟 Classic 卡收集读卡器认证对（Detect Reader）
        uint32_t secs = 45;
        uint8_t uid[4] = {0x12, 0x34, 0x56, 0x78};
        if (rest) {
            char tmp[24];
            snprintf(tmp, sizeof(tmp), "%s", rest);
            char* sp = strchr(tmp, ' ');
            if (sp) *sp = 0;
            secs = (uint32_t)atoi(tmp);
            if (!secs) secs = 45;
            if (sp) {
                uint32_t u = (uint32_t)strtoul(sp + 1, nullptr, 16);
                uid[0] = u >> 24; uid[1] = u >> 16; uid[2] = u >> 8; uid[3] = u;
            }
        }
        Serial.printf("MFC detect %lus uid=%02X%02X%02X%02X start. Tap reader repeatedly.\n",
                      (unsigned long)secs, uid[0], uid[1], uid[2], uid[3]);
        bool ok = nfc::mfcDetectRun(secs, uid);
        if (!ok) Serial.printf("ERR mfc detect: %s\n", nfc::lastError());
        return;
    }

    if (!strcmp(sub, "hunt")) {
        // mfc hunt [秒] —— 自治模式：采集→写 SD→自动求解→密钥写 SD，全程无需电脑
        uint32_t secs = 20;
        if (rest) {
            secs = (uint32_t)atoi(rest);
            if (!secs) secs = 20;
        }
        capture::cardBegin();   // 先挂 SD（射频启动前挂载，避免 SPI 总线冲突）
        Serial.printf("MFC hunt %lus: capture -> SD -> auto solve\n", (unsigned long)secs);
        bool ok = nfc::mfcDetectRun(secs, nullptr);
        if (!ok) {
            Serial.printf("ERR mfc hunt detect: %s\n", nfc::lastError());
            return;
        }
        nfc::mfcDetectSaveSD();
        nfc::mfcDetectAutoSolveSD();
        Serial.println("MFC hunt done. Files: /caplab/mfc_cap.txt /caplab/mfc_key.txt");
        return;
    }

    if (!strcmp(sub, "detectstat")) {
        // 查看 detect 计数器（不重新采集）
        uint16_t n = 0;
        nfc::mfcDetectPairs(n);
        Serial.printf("DETECT auth=%lu nrar=%lu pairs=%u\n",
                      (unsigned long)nfc::mfcDetectAuthCount(),
                      (unsigned long)nfc::mfcDetectNrArCount(), n);
        return;
    }

    if (!strcmp(sub, "detectdump")) {
        // 打印采集到的原始 pair 数据（PC 端真值校验用）
        uint16_t n = 0;
        const nfc::DetectPair* ps = nfc::mfcDetectPairs(n);
        Serial.printf("DUMP n=%u cuid=%08lX\n", n,
                      (unsigned long)(n ? ps[0].cuid : 0));
        for (uint16_t i = 0; i < n; ++i)
            Serial.printf("PAIR s%u %c %08lX %08lX %08lX %08lX %08lX %08lX\n",
                          ps[i].sector, ps[i].key, (unsigned long)ps[i].nt0,
                          (unsigned long)ps[i].nr0, (unsigned long)ps[i].ar0,
                          (unsigned long)ps[i].nt1, (unsigned long)ps[i].nr1,
                          (unsigned long)ps[i].ar1);
        return;
    }

    if (!strcmp(sub, "detectdbg")) {
        // mfc detectdbg on|off —— 帧级诊断日志
        if (rest && !strcmp(rest, "off")) nfc::mfcDetectDbg(false);
        else nfc::mfcDetectDbg(true);
        Serial.printf("detect dbg=%s\n", rest && !strcmp(rest, "off") ? "off" : "on");
        return;
    }

    if (!strcmp(sub, "solve")) {
        // mfc solve —— 对已收集的认证对跑 mfkey32 求解
        uint16_t n = 0;
        const nfc::DetectPair* ps = nfc::mfcDetectPairs(n);
        if (!n) {
            Serial.println("ERR mfc solve: no pairs (run mfc detect first)");
            return;
        }
        // 两阶段：先用正序 cuid 跑完全部组合，全失败再换反序
        // （cuid 对本卡是固定的：正序错则所有组合都无解，无需逐对尝试）
        const uint32_t c = ps[0].cuid;
        const uint32_t cands[2] = {c,
            ((c & 0x000000FFu) << 24) | ((c & 0x0000FF00u) << 8) |
            ((c & 0x00FF0000u) >> 8)  | ((c & 0xFF000000u) >> 24)};
        bool anyOk = false;
        uint64_t key = 0;
        for (int phase = 0; phase < 2 && !anyOk; ++phase) {
            Serial.printf("== SOLVE phase %d cuid=%08lX, %u pairs ==\n",
                          phase + 1, (unsigned long)cands[phase], (unsigned)n);
            for (uint16_t i = 0; i < n && !anyOk; ++i) {
                mfk::Params p{cands[phase], ps[i].nt0, ps[i].nr0, ps[i].ar0,
                              ps[i].nt1, ps[i].nr1, ps[i].ar1};
                char tagbuf[28];
                snprintf(tagbuf, sizeof(tagbuf), "p%u/%u c%d", i + 1,
                         (unsigned)n, phase + 1);
                Serial.printf("SOLVE try %s\n", tagbuf);
                const uint32_t t0 = millis();
                const bool ok = mfk::solve(p, key, tagbuf);
                Serial.printf("SOLVE Sec %u key%c %s key=%012llX (%lums)\n",
                              ps[i].sector, ps[i].key, ok ? "OK" : "FAIL",
                              (unsigned long long)key,
                              (unsigned long)(millis() - t0));
                if (ok) anyOk = true;
            }
        }
        Serial.printf("SOLVE done %s\n", anyOk ? "" : "(all fail)");
        return;
    }

    if (!strcmp(sub, "selftest")) {
        // mfc selftest —— 求解器闭环 + 卡侧 Crypto1 数学自测（完整模拟前置验证）
        nfc::mfcDetectSelfTest();
        mfk::emuSelfTest();
        return;
    }

    if (!strcmp(sub, "emu")) {
        // mfc emu on/off —— 串口启停完整模拟；无参数打印认证/读写计数
        if (rest && (!strcmp(rest, "on") || !strcmp(rest, "start"))) {
            uint8_t euid[7] = {0};
            const int n = parseUidHex(mfc::card().uid, euid, 7);
            const bool started = (n >= 4) && nfc::mfcFullStart(euid);
            Serial.printf("MFULL start uid=%s parsed=%d -> %s\n",
                          mfc::card().uid, n, started ? "OK" : nfc::lastError());
        } else if (rest && (!strcmp(rest, "off") || !strcmp(rest, "stop"))) {
            nfc::mfcFullStop();
            Serial.println("MFULL stopped");
        } else {
            Serial.printf("MFULL running=%d session=%d auth=%lu read=%lu write=%lu fail=%lu\n",
                          (int)nfc::mfcFullRunning(), (int)nfc::mfcFullActiveSession(),
                          (unsigned long)nfc::mfcFullAuths(), (unsigned long)nfc::mfcFullReads(),
                          (unsigned long)nfc::mfcFullWrites(), (unsigned long)nfc::mfcFullFails());
        }
        return;
    }

    if (!sub[0] || !strcmp(sub, "info")) {
        if (!mfc::probe()) {
            Serial.printf("ERR mfc: %s\n", mfc::lastError());
            return;
        }
        mfcPrintCard("info");
        return;
    }

    if (!strcmp(sub, "stat")) {
        // 只读内存，不碰射频：load 了存档之后用它看卡信息
        if (!mfc::ready()) {
            Serial.println("ERR mfc stat: empty");
            return;
        }
        mfcPrintCard("stat");
        return;
    }

    if (!strcmp(sub, "reset")) {
        // 清掉内存里的卡（存档不受影响），回到"什么都没读"的状态
        mfc::reset();
        Serial.println("OK mfc reset");
        return;
    }

    if (!strcmp(sub, "dict")) {
        // mfc dict [block] [A|B]
        uint8_t blk = 0;
        bool useB = false;
        if (rest) {
            blk = (uint8_t)atoi(rest);
            const char* p = strchr(rest, ' ');
            if (p && (p[1] == 'b' || p[1] == 'B' || p[1] == '1')) useB = true;
        }
        if (!mfc::ready()) {
            if (!mfc::probe()) {
                Serial.printf("ERR mfc probe: %s\n", mfc::lastError());
                return;
            }
        }
        uint8_t key[6];
        const uint32_t t0 = millis();
        const int idx = mfc::dictFind(blk, useB, key);
        if (idx < 0) {
            Serial.printf("ERR mfc dict blk=%u key%c: %s (%lums)\n", blk, useB ? 'B' : 'A', mfc::lastError(),
                          (unsigned long)(millis() - t0));
            return;
        }
        Serial.printf("OK mfc dict blk=%u key%c= %02X%02X%02X%02X%02X%02X  idx=%d  %lums\n", blk, useB ? 'B' : 'A',
                      key[0], key[1], key[2], key[3], key[4], key[5], idx, (unsigned long)(millis() - t0));
        return;
    }

    if (!strcmp(sub, "crack")) {
        if (!mfc::ready()) {
            Serial.println("ERR mfc crack: no card, run 'mfc info' first");
            return;
        }
        const uint32_t t0 = millis();
        const int added = mfc::crackAll();
        Serial.printf("OK mfc crack added=%d keysA=%u keysB=%u %lums\n", added,
                      (unsigned)__builtin_popcountll(mfc::card().haveA),
                      (unsigned)__builtin_popcountll(mfc::card().haveB), (unsigned long)(millis() - t0));
        mfcPrintKeys();
        return;
    }

    if (!strcmp(sub, "read")) {
        if (!mfc::ready()) {
            Serial.println("ERR mfc read: no card");
            return;
        }
        const bool ok = mfc::readAll();
        int got = 0;
        for (int i = 0; i < mfc::card().blocks; i++) got += mfc::card().blkOk[i] ? 1 : 0;
        Serial.printf("%s mfc read blocks=%d/%u keysB=%u\n", ok ? "OK" : "ERR", got,
                      mfc::card().blocks, (unsigned)__builtin_popcountll(mfc::card().haveB));
        return;
    }

    if (!strcmp(sub, "keys")) {
        if (!mfc::ready()) {
            Serial.println("ERR mfc keys: no card");
            return;
        }
        mfcPrintKeys();
        return;
    }

    if (!strcmp(sub, "show")) {
        if (!mfc::ready()) {
            Serial.println("ERR mfc show: no card");
            return;
        }
        int from = 0, to = 1 << 20;
        if (rest) {
            from = atoi(rest);
            const char* p = strchr(rest, ' ');
            to = p ? atoi(p + 1) : from + 16;
        }
        mfcShow(from, to);
        return;
    }

    if (!strcmp(sub, "write")) {
        // mfc write <blk> <32 hex>
        if (!rest) {
            Serial.println("ERR mfc write: usage");
            return;
        }
        const int blk = atoi(rest);
        const char* p = strchr(rest, ' ');
        if (blk < 0 || blk >= mfc::card().blocks || !p) {
            Serial.println("ERR mfc write: bad block");
            return;
        }
        while (*p == ' ') p++;
        if (strlen(p) < 32) {
            Serial.println("ERR mfc write: need 32 hex chars");
            return;
        }
        uint8_t buf[16];
        for (int i = 0; i < 16; i++) {
            char h[3] = {p[i * 2], p[i * 2 + 1], 0};
            buf[i] = (uint8_t)strtol(h, nullptr, 16);
        }
        const auto& c = mfc::card();
        const uint8_t sec = mfcSectorOf((uint8_t)blk);
        if (sec >= c.sectors) {
            Serial.println("ERR mfc write: bad sector");
            return;
        }
        bool ok = false;
        if ((c.haveA >> sec) & 1) ok = mfc::writeBlock((uint8_t)blk, buf, c.keyA[sec], false);
        if (!ok && ((c.haveB >> sec) & 1)) ok = mfc::writeBlock((uint8_t)blk, buf, c.keyB[sec], true);
        Serial.printf("%s mfc write blk=%d sec=%u\n", ok ? "OK" : "ERR", blk, sec);
        return;
    }

    if (!strcmp(sub, "writeall")) {
        // 用已 load 的存档 + 已破解密钥把数据写回实体卡。
        // 参数 t = 连 trailer（访问位/密钥块）一起写，有锁死风险，默认不写。
        const bool withTrailers = rest && (rest[0] == 't' || rest[0] == 'T');
        const int r = mfc::writeAll(withTrailers);
        Serial.printf("%s mfc writeall n=%d%s\n", r > 0 ? "OK" : "ERR", r,
                      withTrailers ? " trailers=1" : "");
        return;
    }

    if (!strcmp(sub, "save")) {
        char nm[32] = "";
        if (rest) snprintf(nm, sizeof(nm), "%s", rest);
        const bool ok = mfc::save(nm);
        Serial.printf("%s mfc save%s%s\n", ok ? "OK" : "ERR", nm[0] ? " " : "", nm[0] ? nm : "");
        return;
    }

    if (!strcmp(sub, "export")) {
        Serial.printf("%s mfc export\n", mfc::exportMfd() ? "OK" : "ERR");
        return;
    }

    if (!strcmp(sub, "list")) {
        static char names[24][40];
        const int n = mfc::list(names, 24);
        Serial.printf("MFC list n=%d\n", n);
        for (int i = 0; i < n; i++) Serial.printf("MFC %d %s\n", i + 1, names[i]);
        return;
    }

    if (!strcmp(sub, "load")) {
        const int i = rest ? atoi(rest) - 1 : 0;
        const bool ok = mfc::load(i);
        Serial.printf("%s mfc load %d %s\n", ok ? "OK" : "ERR", i + 1, ok ? mfc::card().uid : mfc::lastError());
        return;
    }

    if (!strcmp(sub, "del")) {
        const int i = rest ? atoi(rest) - 1 : 0;
        Serial.printf("%s mfc del %d\n", mfc::del(i) ? "OK" : "ERR", i + 1);
        return;
    }

    if (!strcmp(sub, "sdkeys")) {
        Serial.printf("OK mfc sdkeys +%d total=%d\n", mfc::dictLoadSd(), mfc::dictCount());
        return;
    }

    if (!strcmp(sub, "bench")) {
        if (!mfc::ready()) {
            Serial.println("ERR mfc bench: no card");
            return;
        }
        mfc::bench(rest ? atoi(rest) : 50);
        return;
    }

    if (!strcmp(sub, "fake")) {
        // 无卡调试：在内存里造一张 1K 卡，后续 save/load/verify 都不碰射频
        mfc::fake();
        Serial.printf("OK mfc fake %s sectors=%u blocks=%u\n", mfc::card().type, mfc::card().sectors,
                      mfc::card().blocks);
        return;
    }

    if (!strcmp(sub, "verify")) {
        const int bad = mfc::verify();
        if (bad < 0) {
            Serial.println("ERR mfc verify: not a 1K card");
            return;
        }
        Serial.printf("%s mfc verify blocks=%u bad=%d\n", bad ? "ERR" : "OK", mfc::card().blocks, bad);
        return;
    }

    Serial.println("ERR mfc: info|stat|reset|dict|crack|read|keys|show|write|save|export|list|load|del|sdkeys|bench|fake|verify");
}

static void cmdStat() {
    const auto& d = capture::data();
    const auto& dec = capture::decoded();
    Serial.printf("STAT fw=%s lang=%s screen=%d band=%s tx=%d cc=%d ver=0x%02X marc=0x%02X rssi=%d nfc=%d nfcid=%u/%u batt=%d%% %.2fV\n",
                  cfg::FW_VERSION, i18n::isEn() ? "en" : "zh", (int)screen, CapCC1101::bandName(band), (int)txAllowed, (int)rf.present(),
                  rf.chipVersion(),
                  rf.marcState(), (int)rf.rssi(), (int)nfc::ready(), nfc::idType(), nfc::idRev(), batPct(),
                  M5.Power.getBatteryVoltage() / 1000.0f);
    Serial.printf("CAP n=%u armed=%d ok=%d text=%s kind=%s T=%u rep=%u min=%u max=%u total=%lu\n",
                  d.n, (int)capture::armed(), (int)dec.ok, dec.text, dec.kind, dec.base_us, dec.repeats,
                  capture::minUs(), capture::maxUs(), (unsigned long)capture::totalUs());
    Serial.printf("DBG up=%lus key=[%s] dis=%u raw=%lu arm=%lums\n", (unsigned long)(millis() / 1000), g_lastKey,
                  capture::disarmCount(), (unsigned long)capture::rawEdges(), (unsigned long)capture::armedMs());
    if (card.present) {
        Serial.printf("CARD uid=%s type=%s atqa=%04X sak=%02X blk=%u ndef=%s\n", card.uid, card.type,
                      card.atqa, card.sak, card.blocks, card.ndef);
    }
}

static void cmdHelp() {
    Serial.println("CMDS: help stat snap ui <menu|capture|scan|nfc|emu|info|help> band <315|433|868|915>");
    Serial.println("      learn stop clear replay tx <on|off> nfc [def|v] emu [on|off|text <s>|uid <hex>]");
    Serial.println("      clone [run|off|list|use <n>|del <n>|load|stat|test|bak|unbak|fake]");
    Serial.println("      mfc hunt [秒]   # 自治密钥提取：采集→SD→自动求解（结果 /caplab/mfc_*.txt；快捷键 H = hunt 20s）");
    Serial.println("      mfc [info|stat|reset|dict <blk> <A|B>|crack|read|keys|show|write|save|list|load|del|bench|fake|verify]");
    Serial.println("      selftest demo loop scan save load key <c> lang [zh|en] reboot");
    Serial.println("      nfc [v|b|def] cpu [apdu <hex>] mfc [writeall [t]]");
    Serial.println("      cpu [apdu <hex>]   # CPU 卡（银行卡/交通联合）：读应用列表/掩码卡号/余额");
    Serial.println("      sdcard savelib lib [use|del|name] <n> [名字] trim   # SD 存档 / 改名 / 裁有效帧");
    Serial.println("      rfreg rfsrc rfsw <0-3> rfdiag [315|433|868|915] rfwr <reg> <val> rfprof   # sub-GHz 诊断");
    Serial.println("      rssi [ms] watch [ms] scanlog [sec] bandcmp [sec]   # 定频/扫描/多频段对照");
    Serial.println("      probe <MHz> [ms]                                   # 单频点驻留测量（复核扫描峰）");
    Serial.println("      kbstat kbwatch [sec]                               # 键盘诊断（按键无反应时用）");
}

// ── sub-GHz 诊断（输出统一以 RFD/RFREG/RFC 开头，方便整段贴回来）──
static const char* gdo0Name(uint8_t v) {
    switch (v) {
        case 0x2E: return "high-Z";
        case 0x0D: return "async-data";
        case 0x3F: return "CLK_XOSC/192";
        default:   return "other";
    }
}

static void rfDiagRegs() {
    Serial.printf("RFD fw=%s band=%s ver=0x%02X part=0x%02X marc=0x%02X rssi=%d\n",
                  cfg::FW_VERSION, CapCC1101::bandName(band), rf.chipVersion(),
                  rf.readReg(0x30), rf.marcState(), (int)rf.rssi());
    const struct { uint8_t a; const char* n; } regs[] = {
        {CC_IOCFG2, "IOCFG2"}, {CC_IOCFG1, "IOCFG1"}, {CC_IOCFG0, "IOCFG0"},
        {CC_PKTCTRL0, "PKTCTRL0"}, {CC_MDMCFG4, "MDMCFG4"}, {CC_MDMCFG3, "MDMCFG3"},
        {CC_MDMCFG2, "MDMCFG2"}, {CC_FREQ2, "FREQ2"}, {CC_FREQ1, "FREQ1"}, {CC_FREQ0, "FREQ0"},
        {CC_AGCCTRL2, "AGCCTRL2"}, {CC_AGCCTRL1, "AGCCTRL1"}, {CC_AGCCTRL0, "AGCCTRL0"},
        {CC_MCSM0, "MCSM0"}, {CC_FREND0, "FREND0"},
    };
    for (uint8_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        Serial.printf("RFREG %-9s=%02X\n", regs[i].n, rf.readReg(regs[i].a));
    }
    Serial.printf("RFREG GDO0SRC =%s\n", gdo0Name(rf.readReg(CC_IOCFG0)));
    Serial.printf("RFREG PROFILE pkt=%02X iocfg0=%02X %s\n", rf.profilePktCtrl0(), rf.profileIocfg0(),
                  (rf.profilePktCtrl0() == 0x32 && rf.profileIocfg0() == 0x0D) ? "OK" : "FAIL(配置没进芯片)");
}

// GDO0 输出源对比：同一颗芯片依次输出「高阻 / 异步数据 / 135k 时钟」各采 200ms。
// 如果三种情况的边沿数不一样，说明 GDO0 链路和中断都是好的，问题在射频侧；
// 如果「异步数据」档也稳定出 27 万边沿/秒，说明芯片根本没进异步接收。
static void rfClkTest() {
    if (capture::armed()) capture::disarm();
    rf.enterOokRx();
    const uint8_t cfgs[3] = {0x2E, 0x0D, 0x3F};
    for (uint8_t i = 0; i < 3; i++) {
        rf.writeReg(CC_IOCFG0, cfgs[i]);
        delay(30);
        uint32_t raw = 0; uint16_t v = 0, mn = 0, mx = 0;
        capture::diagSample(200, &raw, &v, &mn, &mx);
        Serial.printf("RFC iocfg0=%02X(%-12s) edges=%lu valid=%u min=%u max=%u\n",
                      cfgs[i], gdo0Name(cfgs[i]), (unsigned long)raw, v, mn, mx);
    }
    rf.writeReg(CC_IOCFG0, 0x0D);
    rf.enterOokRx();
}

// 4 种开关组合 × 4 档前端增益，各采 250ms：边沿率跟谁相关，一眼就能看出来。
static void rfSweep(CapBand b) {
    if (capture::armed()) capture::disarm();
    rf.setBand(b);
    rf.enterOokRx();
    Serial.printf("RFD sweep fw=%s band=%s ver=0x%02X\n", cfg::FW_VERSION, CapCC1101::bandName(b), rf.chipVersion());
    const uint8_t agcs[4] = {0x03, 0x13, 0x23, 0x33};   // 0x03=最大增益 … 0x33=最小 LNA 增益
    for (uint8_t ai = 0; ai < 4; ai++) {
        for (uint8_t s = 0; s < 4; s++) {
            rf.enterOokRx();                 // profile 会把 AGCCTRL2 写回 0x03，每轮必须重设
            rf.writeReg(CC_AGCCTRL2, agcs[ai]);
            rf.forceRfSw((uint8_t)(s >> 1), (uint8_t)(s & 1));
            delay(50);
            uint32_t raw = 0; uint16_t v = 0, mn = 0, mx = 0;
            capture::diagSample(250, &raw, &v, &mn, &mx);
            Serial.printf("RFD sw=%u%u agc=%02X edges=%lu valid=%u min=%u max=%u rssi=%d marc=%02X\n",
                          s >> 1, s & 1, agcs[ai], (unsigned long)raw, v, mn, mx,
                          (int)rf.rssi(), rf.marcState());
        }
    }
    Serial.println("RFD done: edges 大且 valid=0 → 前端在抖/芯片在出时钟；edges≈0 → 该组合安静");
    rf.setBand(b);
    rf.enterOokRx();
}

static void rfSwOne(int s) {
    if (capture::armed()) capture::disarm();
    rf.enterOokRx();
    rf.forceRfSw((uint8_t)((s >> 1) & 1), (uint8_t)(s & 1));
    delay(50);
    uint32_t raw = 0; uint16_t v = 0, mn = 0, mx = 0;
    capture::diagSample(300, &raw, &v, &mn, &mx);
    Serial.printf("OK rfsw=%d%d edges=%lu valid=%u min=%u max=%u rssi=%d marc=%02X\n",
                  (s >> 1) & 1, s & 1, (unsigned long)raw, v, mn, mx, (int)rf.rssi(), rf.marcState());
}

// 单寄存器写入验证：绕开 profile 数组，直接写一个寄存器再看读回值。
static void rfWriteOne(uint8_t reg, uint8_t val) {
    uint8_t before = rf.readReg(reg);
    rf.writeReg(reg, val);
    delayMicroseconds(300);
    uint8_t after = rf.readReg(reg);
    Serial.printf("RFW %02X: before=%02X write=%02X after=%02X %s\n",
                  reg, before, val, after, after == val ? "OK" : "FAIL");
}

// 定位 profile 为什么不生效：单写 -> enterOokRx 整表 -> 停一会儿再看是否被改回
static void rfProfileProbe() {
    if (capture::armed()) capture::disarm();
    rf.idle();
    rfWriteOne(CC_IOCFG0, 0x0D);
    rfWriteOne(CC_PKTCTRL0, 0x32);
    rfWriteOne(CC_MDMCFG4, 0x67);

    rf.enterOokRx();
    Serial.printf("RFP after enterOokRx: IOCFG0=%02X PKTCTRL0=%02X MDMCFG4=%02X MDMCFG2=%02X MCSM0=%02X marc=%02X\n",
                  rf.readReg(CC_IOCFG0), rf.readReg(CC_PKTCTRL0), rf.readReg(CC_MDMCFG4),
                  rf.readReg(CC_MDMCFG2), rf.readReg(CC_MCSM0), rf.marcState());
    delay(300);
    Serial.printf("RFP +300ms:           IOCFG0=%02X PKTCTRL0=%02X marc=%02X\n",
                  rf.readReg(CC_IOCFG0), rf.readReg(CC_PKTCTRL0), rf.marcState());
    delay(1500);
    Serial.printf("RFP +1.8s:            IOCFG0=%02X PKTCTRL0=%02X marc=%02X\n",
                  rf.readReg(CC_IOCFG0), rf.readReg(CC_PKTCTRL0), rf.marcState());
}

// 定频测 RSSI：芯片停在当前频段接收，连续采样 ms 毫秒并打印。
// 用来判断「按遥控时 RSSI 到底变不变」——变说明前端和 RSSI 都正常，
// 不变才说明是射频侧问题。
// 单频点驻留测量：把芯片定到任意频率停一会儿，看这个点到底有没有信号。
// 频谱扫描每个通道只停 5ms，容易被 PLL 稳定过程/瞬时干扰带偏；
// 这里停几百毫秒取 min/max/avg，用来复核「扫描图上那个峰是真的还是假象」。
static void rfProbe(float mhz, int ms) {
    if (capture::armed()) capture::disarm();
    rf.enterOokRx();
    delay(5);
    rf.strobe(CC_SIDLE);
    delay(2);
    rf.setFrequencyMHz(mhz);
    rf.strobe(CC_SRX);
    delay(10);                       // PLL 校准 + AGC 建立

    int8_t mn = 0, mx = -120;
    int32_t acc = 0, cnt = 0;
    uint32_t t0 = millis();
    while ((int32_t)(millis() - t0) < ms) {
        int8_t v = rf.rssi();
        if (v > mx) mx = v;
        if (!mn || v < mn) mn = v;
        acc += v;
        cnt++;
        delay(10);
    }
    Serial.printf("PROBE f=%.3fMHz min=%d max=%d avg=%d span=%d marc=%02X n=%ld\n",
                  mhz, mn, mx, (int)(acc / (cnt ? cnt : 1)), mx - mn, rf.marcState(), (long)cnt);
    rf.enterOokRx();                 // 回到本频段
}

static void rfRssiHold(int ms) {
    if (capture::armed()) capture::disarm();
    rf.enterOokRx();
    delay(30);

    int8_t mn = 0, mx = -120;
    int32_t acc = 0, cnt = 0;
    uint32_t t0 = millis();
    int8_t last = -120;
    while ((int32_t)(millis() - t0) < ms) {
        int8_t v = rf.rssi();
        if (v > mx) mx = v;
        if (!mn || v < mn) mn = v;
        acc += v;
        cnt++;
        if (v != last) {
            Serial.printf("RSSI t=%lums now=%d\n", (unsigned long)(millis() - t0), v);
            last = v;
        }
        delay(25);
    }
    Serial.printf("RSSI done min=%d max=%d avg=%d span=%d marc=%02X\n",
                  mn, mx, (int)(acc / (cnt ? cnt : 1)), mx - mn, rf.marcState());
    rf.idle();
}

// 定频 RSSI 时间序列：每 250ms 打一行窗口峰值。
// 用来判断「按住遥控时 RSSI 到底动不动」——不需要卡时机，事后看哪一行跳起来即可。
static void rfRssiWatch(int ms) {
    if (capture::armed()) capture::disarm();
    rf.enterOokRx();
    delay(80);

    int8_t gmax = -120;
    uint32_t atMax = 0;
    uint32_t t0 = millis(), w0 = t0;
    int8_t wp = -120;
    while ((int32_t)(millis() - t0) < ms) {
        int8_t v = rf.rssi();
        if (v > wp) wp = v;
        if (v > gmax) { gmax = v; atMax = millis() - t0; }
        if ((uint32_t)(millis() - w0) >= 250) {
            Serial.printf("W t=%5lums peak=%d\n", (unsigned long)(w0 - t0), wp);
            w0 = millis();
            wp = -120;
        }
        delay(3);
    }
    Serial.printf("WATCH done f=%.2f max=%d at=%lums marc=%02X\n",
                  CapCC1101::bandOf(band), gmax, (unsigned long)atMax, rf.marcState());
    rf.idle();
}

// 扫描 N 秒并打印每个频点的峰值：不管按遥控的时机，事后看哪个频点起来了。
static void rfScanLog(int sec) {
    if (capture::armed()) capture::disarm();
    rf.enterOokRx();
    for (int i = 0; i < SCAN_CH; i++) { scanVal[i] = -120; scanPeak[i] = -120; scanHit[i] = 0; }
    scanTop = -120;
    scanIdx = 0;
    scanFloor = -100;
    sweepCount = 0;
    scanTopF = 0;
    scanState = 0;
    scanDue = 0;
    scanHold = 0;

    uint32_t t0 = millis();
    (void)0;
    while ((int32_t)(millis() - t0) < sec * 1000) {
        scanTick(millis());
        delay(1);
    }

    const float span = 1.6f;
    float center = CapCC1101::bandOf(band);
    Serial.printf("SCANLOG band=%s floor=%d top=%d sweeps=%d\n",
                  CapCC1101::bandName(band), scanFloor, scanTop, sweepCount);
    for (int i = 0; i < SCAN_CH; i++) {
        float f = center - span / 2 + (float)i * span / (SCAN_CH - 1);
        Serial.printf("  %.3f MHz  last=%d peak=%d\n", f, (int)scanVal[i], (int)scanPeak[i]);
    }
    rf.enterOokRx();   // 扫描把芯片切在某个频点，恢复成频段中心继续用
}

// 三频段轮转对照：每 0.5s 换一个频段，记录各频段出现过的最高 RSSI。
// 用来回答「433 的遥控会不会让 868 有反应」——按键时机无关，同一段时间内三个频段都被测到。
static void rfBandCmp(int sec) {
    if (capture::armed()) capture::disarm();
    int8_t mx[BAND_COUNT];
    for (int i = 0; i < BAND_COUNT; i++) mx[i] = -120;

    // 四个频段轮流停一会儿，读「当前实际生效」的 FREQ 寄存器、RF_SW 状态和 RSSI。
    // 没有信号源也能判断：频率写对没有、PLL 有没有锁上（marc=0D 才是 RX）、
    // 前端开关是不是该频段该有的组合、噪声底是不是合理（-120 说明根本没接进前端）。
    const CapBand order[4] = {BAND_315, BAND_433, BAND_868, BAND_915};
    uint8_t fr[BAND_COUNT][3];
    uint8_t iocfg2[BAND_COUNT];
    uint8_t marc[BAND_COUNT];
    uint8_t sw0[BAND_COUNT];
    for (int i = 0; i < BAND_COUNT; i++) {
        fr[i][0] = fr[i][1] = fr[i][2] = 0;
        iocfg2[i] = marc[i] = sw0[i] = 0;
    }

    int k = 0;
    uint32_t t0 = millis();
    uint32_t lastDraw = 0;
    while ((int32_t)(millis() - t0) < sec * 1000) {
        CapBand b = order[k % 4];
        rf.setBand(b);
        rf.enterOokRx();
        delay(15);
        fr[b][0] = rf.readReg(CC_FREQ2);
        fr[b][1] = rf.readReg(CC_FREQ1);
        fr[b][2] = rf.readReg(CC_FREQ0);
        iocfg2[b] = rf.readReg(CC_IOCFG2);
        marc[b] = rf.marcState();
        sw0[b] = (uint8_t)digitalRead(CAP_PIN_RF_SW0);
        int8_t v = -120;
        for (int i = 0; i < 5; i++) {
            delay(40);
            int8_t s = rf.rssi();
            if (s > v) v = s;
        }
        if (v > mx[b]) mx[b] = v;
        k++;
        uint32_t now = millis();
        if (now - lastDraw >= 40) { lastDraw = now; render(now); }
    }
    Serial.printf("BANDCMP 315=%-4d 433=%-4d 868=%-4d 915=%-4d (cycles=%d)\n",
                  mx[BAND_315], mx[BAND_433], mx[BAND_868], mx[BAND_915], k);
    for (int i = 0; i < 4; i++) {
        CapBand b = order[i];
        uint32_t raw = ((uint32_t)fr[b][0] << 16) | ((uint32_t)fr[b][1] << 8) | fr[b][2];
        float mhz = raw * 26.0f / 65536.0f;
        Serial.printf("BANDFREQ %s rssi=%-4d reg=%02X%02X%02X %.2fMHz sw0=%u sw1=%s marc=%02X %s\n",
                      CapCC1101::bandName(b), mx[b], fr[b][0], fr[b][1], fr[b][2], mhz,
                      (unsigned)sw0[b], iocfg2[b] == CC_GDO_HW1 ? "high" : "low",
                      marc[b], marc[b] == 0x0D ? "RX-OK" : "NOT-RX");
    }
    rf.setBand(band);
    rf.enterOokRx();
}

// 波形指纹：用来对比「刚采集的缓冲」和「从存档载入的缓冲」是否逐段一致。
// chg 应该等于 n-1（电平严格交替）；小于 n-1 说明 harvest 合并过毛刺，
// 这种波形按 l0^(i&1) 推电平会整段反相——正是「载入后重放没反应」的根因验证点。
static void cmdFinger() {
    const auto& d = capture::data();
    uint32_t sum = 0, chg = 0, h = 2166136261u;
    for (uint16_t i = 0; i < d.n; i++) {
        sum += d.dur[i];
        if (i && d.lvl[i] != d.lvl[i - 1]) chg++;
        h = (h ^ (uint32_t)d.dur[i]) * 16777619u;
        h = (h ^ (uint32_t)(d.lvl[i] & 1)) * 16777619u;
    }
    Serial.printf("FINGER n=%u sum=%lu chg=%lu alt=%d h=%08lX\n", d.n,
                  (unsigned long)sum, (unsigned long)chg,
                  (d.n > 1 && chg == (uint32_t)(d.n - 1)) ? 1 : 0,
                  (unsigned long)h);
}

static void cliExec(char* line) {
    // 不用 strtok：它只切出第一个词，"emu text hello world" 的 arg 会只剩 "text"，
    // 后面 strncmp(arg, "text ", 5) 永远匹配不上 —— 这个命令以前其实一直没生效过。
    char* cmd = line;
    while (*cmd == ' ' || *cmd == '\t') ++cmd;
    char* arg = cmd;
    while (*arg && *arg != ' ' && *arg != '\t') ++arg;
    if (*arg) {
        *arg++ = '\0';
        while (*arg == ' ' || *arg == '\t') ++arg;
        if (!*arg) arg = nullptr;
    } else {
        arg = nullptr;
    }
    if (!*cmd) return;

    if (!strcmp(cmd, "help")) {
        cmdHelp();
    } else if (!strcmp(cmd, "stat")) {
        cmdStat();
    } else if (!strcmp(cmd, "kbstat")) {
        // 键盘诊断：ok=芯片在不在 / pin=INT 引脚电平 / int=INT_STAT / ev=最后一次事件
        if (!g_kb) { Serial.println("ERR kb"); return; }
        KbDiag d = g_kb->diag();
        Serial.printf("KB ok=%d pin=%d int=0x%02X ev=0x%02X n=%u events=%lu cleared=%lu reinit=%lu last=[%s]\n",
                      (int)d.ok, d.pin, d.intstat, d.ev,
                      (unsigned)M5Cardputer.Keyboard.keyList().size(),
                      (unsigned long)d.events, (unsigned long)d.cleared, (unsigned long)d.reinit, g_lastKey);
    } else if (!strncmp(cmd, "kbwatch", 7)) {
        // 现场取证：kbwatch 8 然后按几下键盘，串口会逐条打印事件
        int sec = arg ? atoi(arg) : 6;
        if (sec <= 0 || sec > 30) sec = 6;
        uint32_t t0 = millis();
        uint32_t lastEv = g_kb ? g_kb->diag().events : 0;
        Serial.printf("KBW start %ds (press keys now)\n", sec);
        while (millis() - t0 < (uint32_t)sec * 1000) {
            M5.update();
            M5Cardputer.Keyboard.updateKeyList();
            KbDiag d = g_kb->diag();
            if (d.events != lastEv) {
                lastEv = d.events;
                Serial.printf("KBW ev=0x%02X n=%u ok=%d int=0x%02X\n", d.ev,
                              (unsigned)M5Cardputer.Keyboard.keyList().size(), (int)d.ok, d.intstat);
            }
            delay(5);
        }
        Serial.printf("KBW done n=%u events=%lu\n", (unsigned)M5Cardputer.Keyboard.keyList().size(),
                      (unsigned long)(g_kb ? g_kb->diag().events : 0));
    } else if (!strcmp(cmd, "snap")) {
        cmdSnap();
    } else if (!strcmp(cmd, "ui")) {
        if (!arg) { Serial.println("ERR arg"); return; }
        if (!strcmp(arg, "menu")) { screen = SCR_MENU; }
        else if (!strcmp(arg, "capture")) { enterCapture(); }
        else if (!strcmp(arg, "scan")) { enterScan(); }
        else if (!strcmp(arg, "nfc")) { enterNfc(); }
        else if (!strcmp(arg, "emu")) { enterEmu(); }
        else if (!strcmp(arg, "info")) { infoTop = 0; screen = SCR_INFO; }
        else if (!strcmp(arg, "help")) { helpFrom = SCR_MENU; screen = SCR_HELP; }
        else if (!strcmp(arg, "mfc")) { screen = SCR_MFC; }
        Serial.printf("OK ui=%s\n", arg);
    } else if (!strcmp(cmd, "lang")) {
        // 不带参数=查询，带 zh/en=设置；和 G 键共用同一份 NVS 设置
        if (arg) {
            if (!strcmp(arg, "zh")) i18n::setEn(false);
            else if (!strcmp(arg, "en")) i18n::setEn(true);
            else { Serial.println("ERR lang"); return; }
            saveSettings();
        }
        Serial.printf("OK lang=%s\n", i18n::isEn() ? "en" : "zh");
    } else if (!strcmp(cmd, "band")) {
        if (!arg) { Serial.println("ERR arg"); return; }
        int mhz = atoi(arg);
        CapBand b = mhz == 315 ? BAND_315 : (mhz == 433 ? BAND_433 : (mhz == 868 ? BAND_868 : BAND_915));
        setBand(b);
        Serial.printf("OK band=%s\n", CapCC1101::bandName(b));
    } else if (!strcmp(cmd, "rfreg")) {
        rfDiagRegs();
    } else if (!strcmp(cmd, "rfsrc")) {
        rfClkTest();
    } else if (!strcmp(cmd, "rfsw")) {
        if (!arg) { Serial.println("ERR arg"); return; }
        rfSwOne(atoi(arg));
    } else if (!strcmp(cmd, "rfdiag")) {
        CapBand b = band;
        if (arg) {
            int mhz = atoi(arg);
            b = mhz == 315 ? BAND_315 : (mhz == 433 ? BAND_433 : (mhz == 868 ? BAND_868 : BAND_915));
        }
        rfSweep(b);
    } else if (!strcmp(cmd, "rssi")) {
        rfRssiHold(arg ? atoi(arg) : 8000);
    } else if (!strcmp(cmd, "probe")) {
        // probe <MHz> [ms]：单频点驻留测 RSSI，用来复核扫描图上的峰
        if (!arg) { Serial.println("ERR arg"); return; }
        char* p = arg;
        float mhz = strtof(p, &p);
        int ms = (*p) ? atoi(p) : 400;
        if (mhz < 300 || mhz > 930) { Serial.println("ERR freq"); return; }
        if (ms < 50 || ms > 8000) ms = 400;
        rfProbe(mhz, ms);
    } else if (!strcmp(cmd, "watch")) {
        rfRssiWatch(arg ? atoi(arg) : 15000);
    } else if (!strcmp(cmd, "scanlog")) {
        s_nr = arg && strstr(arg, "nr");
        rfScanLog(arg ? atoi(arg) : 10);
    } else if (!strcmp(cmd, "bandcmp")) {
        rfBandCmp(arg ? atoi(arg) : 20);
    } else if (!strcmp(cmd, "rfwr")) {
        if (!arg) { Serial.println("ERR arg"); return; }
        char* p = arg;
        uint8_t reg = (uint8_t)strtoul(p, &p, 16);
        uint8_t val = (uint8_t)strtoul(p, &p, 16);
        rfWriteOne(reg, val);
    } else if (!strcmp(cmd, "rfprof")) {
        rfProfileProbe();
    } else if (!strcmp(cmd, "learn")) {
        // learn [MHz]：可选指定频点，用来听谐波之类的非标准频率
        float mhz = arg ? (float)atof(arg) : 0.0f;
        if (!capture::armed()) { capture::clear(); capture::arm(mhz); }
        Serial.println("OK learning");
    } else if (!strcmp(cmd, "stop")) {
        capture::disarm();
        cmdStat();
    } else if (!strcmp(cmd, "clear")) {
        capture::clear();
        Serial.println("OK cleared");
    } else if (!strcmp(cmd, "replay")) {
        bool ok = capture::replay(txAllowed);
        Serial.printf("%s replay %s\n", ok ? "OK" : "ERR", ok ? "" : capture::replayHint());
    } else if (!strcmp(cmd, "tx")) {
        txAllowed = arg && !strcmp(arg, "on");
        saveSettings();
        Serial.printf("OK tx=%d\n", (int)txAllowed);
    } else if (!strcmp(cmd, "emu")) {
        const char* sub = arg;
        if (!sub || !*sub || !strcmp(sub, "on")) {
            bool ok = nfc::emuStart();
            if (ok) screen = SCR_EMU;   // 切到模拟页，屏幕上看得到状态
            // 克隆模式下 content 是内置 NDEF 的残留，真实来源是克隆摘要
            Serial.printf("%s emu on uid=%s src=%s err=%s\n", ok ? "OK" : "ERR", nfc::emuUidText(),
                          nfc::cloneActive() ? nfc::cloneSummary() : nfc::emuContentText(), nfc::lastError());
        } else if (!strcmp(sub, "off")) {
            nfc::emuStop();
            Serial.println("OK emu off");
        } else if (!strcmp(sub, "next")) {
            if (nfc::cloneActive()) {
                Serial.println("ERR emu next: clone mode (content follows the real tag, use 'clone off')");
            } else {
                nfc::emuCycleContent();
                Serial.printf("OK emu content=%s\n", nfc::emuContentText());
            }
        } else if (!strncmp(sub, "text ", 5)) {
            if (nfc::cloneActive()) {
                Serial.println("ERR emu text: clone mode (use 'clone off' for builtin NDEF)");
            } else {
                bool ok = nfc::emuSetContent(sub + 5);
                Serial.printf("%s emu content=%s\n", ok ? "OK" : "ERR", nfc::emuContentText());
            }
        } else if (!strncmp(sub, "uid ", 4)) {
            if (nfc::cloneActive()) {
                Serial.println("ERR emu uid: clone mode (UID comes from the real tag, use 'clone off')");
            } else {
                bool ok = nfc::emuSetUid(sub + 4);
                Serial.printf("%s emu uid=%s\n", ok ? "OK" : "ERR", nfc::emuUidText());
            }
        } else if (!strcmp(sub, "rnd")) {
            if (nfc::cloneActive()) {
                Serial.println("ERR emu rnd: clone mode (UID comes from the real tag, use 'clone off')");
            } else {
                nfc::emuRandomUid();
                Serial.printf("OK emu uid=%s\n", nfc::emuUidText());
            }
        } else if (!strcmp(sub, "dump")) {
            nfc::emuDump();
        } else {
            // 默认当查询。hits 是"被贴几次"，frames 是底层帧数，两个一起看才好判断
            Serial.printf("EMU running=%d state=%s hits=%u frames=%lu uid=%s src=%s\n",
                          (int)nfc::emuRunning(), nfc::emuStateName(), nfc::emuHits(),
                          (unsigned long)nfc::emuFrames(), nfc::emuUidText(),
                          nfc::cloneActive() ? nfc::cloneSummary() : nfc::emuContentText());
            nfc::emuRegDebug();
        }
    } else if (!strcmp(cmd, "clone")) {
        // clone          读手上这张卡并保存（之后 SPACE 模拟它）
        // clone run      读完立刻开始模拟
        // clone off      回到内置 NDEF
        // clone load     从 NVS 取出上次存的
        // clone stat     当前状态
        const char* sub = arg;
        if (!sub || !*sub) {
            const bool wasEmu = nfc::emuRunning();
            if (wasEmu) nfc::emuStop();
            nfc::Tag t{};
            // cloneRead 内部已有约 3 秒读卡窗口。只补一轮，覆盖"命令发完才去拿卡"。
            bool got = nfc::cloneRead(t);
            if (!got) got = nfc::cloneRead(t);
            if (!got) {
                Serial.printf("ERR clone read: %s\n", nfc::lastError());
            } else if (!nfc::cloneApply(t)) {
                Serial.printf("ERR clone apply: %s\n", nfc::lastError());
            } else {
                const bool saved = nfc::cloneSave();
                Serial.printf("OK clone type=%s uid=%s len=%u saved=%d md5=%02X%02X%02X%02X\n",
                              nfc::tagTypeName(t.typeCode), nfc::emuUidText(), (unsigned)t.userLen, (int)saved,
                              t.user[0], t.user[1], t.user[2], t.user[3]);
            }
        } else if (!strcmp(sub, "run")) {
            nfc::Tag t{};
            if (nfc::emuRunning()) nfc::emuStop();
            if (!nfc::cloneRead(t) || !nfc::cloneApply(t)) {
                Serial.printf("ERR clone: %s\n", nfc::lastError());
            } else {
                nfc::cloneSave();
                const bool ok = nfc::emuStart();
                screen = SCR_EMU;
                Serial.printf("%s clone run type=%s uid=%s len=%u\n", ok ? "OK" : "ERR",
                              nfc::tagTypeName(t.typeCode), nfc::emuUidText(), (unsigned)t.userLen);
            }
        } else if (!strcmp(sub, "off")) {
            nfc::cloneDisable();   // 退出克隆模式，但存档留着
            if (nfc::emuRunning()) {
                nfc::emuStop();
                nfc::emuStart();   // 重开一次才会回到内置 NDEF
            }
            Serial.printf("OK clone off mode=builtin uid=%s\n", nfc::emuUidText());
        } else if (!strcmp(sub, "load")) {
            const bool ok = nfc::cloneLoad();
            Serial.printf("%s clone load %s\n", ok ? "OK" : "ERR",
                          ok ? nfc::cloneSummary() : nfc::lastError());
        } else if (!strcmp(sub, "list")) {
            const int n = nfc::libCount();
            Serial.printf("LIB n=%d cur=%d\n", n, nfc::libCurrent() + 1);
            for (int i = 0; i < n; i++) {
                const nfc::Tag* t = nfc::libGet(i);
                if (!t) continue;
                const int from = t->uidLen > 4 ? t->uidLen - 4 : 0;
                Serial.printf("  %d%s %-10s %02X%02X%02X%02X %uB\n", i + 1,
                              (i == nfc::libCurrent()) ? "*" : " ", nfc::tagTypeName(t->typeCode),
                              t->uid[from], t->uid[from + 1], t->uid[from + 2], t->uid[from + 3],
                              (unsigned)t->userLen);
            }
        } else if (!strncmp(sub, "use ", 4)) {
            const int i = atoi(sub + 4) - 1;
            if (nfc::libSelect(i)) {
                nfc::libPersist();
                if (nfc::emuRunning()) {
                    nfc::emuStop();
                    nfc::emuStart();   // 换内存后芯片要重新读一次
                }
                Serial.printf("OK clone use #%d %s\n", i + 1, nfc::cloneSummary());
            } else {
                Serial.printf("ERR clone use: %s\n", nfc::lastError());
            }
        } else if (!strncmp(sub, "del ", 4)) {
            const int i = atoi(sub + 4) - 1;
            const bool wasCur = (i == nfc::libCurrent());
            if (!nfc::libRemove(i)) {
                Serial.printf("ERR clone del: %s\n", nfc::lastError());
            } else {
                nfc::libPersist();
                if (wasCur && nfc::emuRunning()) {
                    nfc::emuStop();
                    nfc::emuStart();
                }
                Serial.printf("OK clone del #%d left=%d\n", i + 1, nfc::libCount());
            }
        } else if (!strncmp(sub, "fake", 4)) {
            // 调试用：造几张合成卡塞进库，验证列表布局和滚动。
            // 真卡不够时用，`clone del <n>` 可以删掉。
            static const uint8_t kNdef[] = {0x03, 0x10, 0xD1, 0x01, 0x0C, 0x55, 0x04,
                                            'f',  'a',  'k',  'e',  '.',  'c',  'o',
                                            'm',  '/',  0x31, 0xFE};
            int added = 0;
            for (int k = 0; k < 3; k++) {
                nfc::Tag t{};
                t.valid = true;
                t.typeCode = nfc::typeCodeNTAG213();
                t.uidLen = 7;
                t.uid[0] = 0x04;
                t.uid[1] = 0xFA;
                t.uid[2] = 0xCE;
                t.uid[3] = 0x01;
                t.uid[4] = 0x02;
                t.uid[5] = 0x03;
                t.uid[6] = (uint8_t)(k + 1);
                t.atqa = 0x0044;
                memcpy(t.user, kNdef, sizeof(kNdef));
                t.userLen = 144;
                if (nfc::libAdd(t) >= 0) added++;
            }
            nfc::libPersist();
            Serial.printf("OK clone fake added=%d n=%d\n", added, nfc::libCount());
        } else if (!strcmp(sub, "bak")) {
            const bool ok = nfc::libBackupCurrent();
            Serial.printf("%s clone bak %s\n", ok ? "OK" : "ERR", ok ? "" : nfc::lastError());
        } else if (!strcmp(sub, "unbak")) {
            const bool ok = nfc::libRestoreBackup();
            Serial.printf("%s clone unbak %s n=%d\n", ok ? "OK" : "ERR",
                          ok ? nfc::cloneSummary() : nfc::lastError(), nfc::libCount());
        } else if (!strcmp(sub, "test")) {
            const bool ok = nfc::cloneSelfTest();
            Serial.printf("%s clone test\n", ok ? "OK" : "FAIL");
        } else {
            const nfc::Tag& c = nfc::cloneCurrent();
            Serial.printf("CLONE active=%d stored=%d type=%s uid=%s len=%u sum=%s\n",
                          (int)nfc::cloneActive(), (int)nfc::cloneStored(),
                          nfc::cloneActive() ? nfc::tagTypeName(c.typeCode) : "-",
                          nfc::cloneActive() ? nfc::emuUidText() : "-",
                          nfc::cloneActive() ? (unsigned)c.userLen : 0u, nfc::cloneSummary());

            // 只回前 64 字节：整张卡 504/888 字节一次打完，
            // 主机没在读的话会把 USB CDC 缓冲灌满，固件卡死在 printf 里。
            if (nfc::cloneActive() && c.userLen) {
                const uint16_t show = c.userLen > 64 ? 64 : c.userLen;
                Serial.print("  user area:");
                for (uint16_t i = 0; i < show; i++) {
                    if ((i % 16) == 0) Serial.printf("\n  %04X:", i);
                    Serial.printf(" %02X", c.user[i]);
                }
                if (c.userLen > show) Serial.printf(" ...(+%u)", (unsigned)(c.userLen - show));
                Serial.println();
            }
        }
    } else if (!strcmp(cmd, "nfc")) {
        // 模拟会占用芯片的被动目标模式，此时 scan 必然失败 —— 自动让位并说明
        if (nfc::emuRunning()) {
            nfc::emuStop();
            Serial.println("(emulation stopped for scan)");
        }
        if (arg && (arg[0] == 'b' || arg[0] == 'B')) {
            // 手动 Type B 探测：贴身份证/社保卡后跑 nfc b，直接看硬件响应
            nfc::CardB b;
            const bool ok = nfc::scanB(b);
            if (ok) {
                Serial.printf("OK nfc b idcard=%d pupi=%s atqb=%s\n", (int)b.idCard, b.pupi, b.atqb);
            } else {
                Serial.printf("ERR nfc b: %s\n", nfc::lastError());
            }
            return;
        }
        if (arg && !strncmp(arg, "emutest", 7)) {
            // nfc emutest [1|2|3] —— parity 透传验证（Phase 0），手机当读卡器
            uint8_t v = 1;
            const char* p = strchr(arg, ' ');
            if (p && p[1] >= '1' && p[1] <= '3') v = p[1] - '0';
            Serial.printf("EMU-TEST v%u start. Use phone NFC Tools, tag the device.\n", v);
            const bool ok = nfc::emuTest(v);
            if (!ok) Serial.printf("ERR emutest: %s\n", nfc::lastError());
            return;
        }
        const bool wantV = (arg && !strcmp(arg, "v"));
        const bool found = wantV ? nfc::scanV(card) : nfc::scan(card);
        Serial.printf("%s nfc present=%d uid=%s type=%s atqa=%04X sak=%02X blk=%u ndefcap=%d\n",
                      found ? "OK" : "ERR", (int)card.present, card.uid, card.type, card.atqa, card.sak,
                      card.blocks, (int)card.ndefCapable);
        if (found && !wantV && arg && !strcmp(arg, "def")) {
            nfc::readNdef(card);
            Serial.printf("OK ndef=%s\n", card.ndef);
        }
    } else if (!strcmp(cmd, "cpu")) {
        // cpu              读 CPU 卡（银行卡/交通联合）：应用列表+掩码卡号+余额
        // cpu apdu <hex>   手动发一条 APDU（需先跑一次 cpu 激活）
        if (arg && !strncmp(arg, "apdu ", 5)) {
            char out[1200];
            cpu::apduHex(arg + 5, out, sizeof(out));
            Serial.println(out);
            return;
        }
        const uint32_t t0 = millis();
        const bool ok = cpu::read(s_cpu);
        Serial.printf("%s cpu %lu ms\n", ok ? "OK" : "ERR", (unsigned long)(millis() - t0));
        if (s_cpu.present) {
            Serial.printf("CARD uid=%s atqa=%04X sak=%02X t4=%d\n", s_cpu.uid, s_cpu.atqa, s_cpu.sak, s_cpu.t4);
            Serial.printf("APPS n=%d", s_cpu.nApps);
            for (int i = 0; i < s_cpu.nApps; i++)
                Serial.printf(" [%s%s%s]", s_cpu.apps[i].aid, s_cpu.apps[i].label[0] ? " " : "",
                              s_cpu.apps[i].label);
            Serial.println();
            if (s_cpu.brand[0]) Serial.printf("BRAND %s\n", s_cpu.brand);
            if (s_cpu.pan[0]) Serial.printf("PAN %s\n", s_cpu.pan);
            if (s_cpu.expiry[0]) Serial.printf("EXP %s\n", s_cpu.expiry);
            if (s_cpu.hasBal) Serial.printf("BAL %s\n", s_cpu.bal);
        }
        if (s_cpu.err[0]) Serial.printf("INFO %s\n", s_cpu.err);
        if (cpu::diag()[0]) Serial.printf("DIAG %s\n", cpu::diag());
        return;
    } else if (!strcmp(cmd, "mfc")) {
        cmdMfc(arg);
    } else if (!strcmp(cmd, "rst")) {
        // 诊断：上次复位原因。1=上电 2=软件 3=panic 4/5=看门狗 6=WDT 7=欠压
        Serial.printf("OK rst reason=%d\n", (int)esp_reset_reason());
        return;
    } else if (!strcmp(cmd, "reboot")) {
        // 软重启：验证存档/NVS 落盘用，USB CDC 不断开也能继续用
        Serial.println("OK reboot");
        Serial.flush();
        delay(150);
        ESP.restart();
    } else if (!strcmp(cmd, "selftest")) {
        capture::selfTest();
    } else if (!strcmp(cmd, "demo")) {
        capture::demoFill();
        cmdStat();
    } else if (!strcmp(cmd, "loop")) {
        capture::loopbackTest();
    } else if (!strcmp(cmd, "scan")) {
        // 把 32 个通道的实测值打出来，用来确认扫描是逐通道独立测量的
        Serial.printf("SCAN ch=%d top=%d run=%d state=0x%02X\n", SCAN_CH, scanTop,
                      (int)scanRun, rf.marcState());
        for (int i = 0; i < SCAN_CH; i += 8) {
            Serial.print("  ");
            for (int j = 0; j < 8 && i + j < SCAN_CH; j++)
                Serial.printf("%5d", (int)scanVal[i + j]);
            Serial.println();
        }
    } else if (!strcmp(cmd, "save")) {
        Serial.printf("%s save\n", capture::save() ? "OK" : "ERR");
    } else if (!strcmp(cmd, "sdcard")) {
        capture::cardBegin();
        Serial.printf("OK sd=%d n=%d\n", (int)capture::cardReady(), capture::cardCount());
    } else if (!strcmp(cmd, "savelib")) {
        Serial.printf("%s savelib n=%u\n", capture::cardSave() ? "OK" : "ERR", capture::data().n);
    } else if (!strcmp(cmd, "trim")) {
        bool ok = capture::trim();
        Serial.printf("%s trim n=%u reps=%u code=%s\n", ok ? "OK" : "SKIP",
                      capture::data().n, capture::decoded().repeats, capture::decoded().text);
    } else if (!strcmp(cmd, "capfinger")) {
        cmdFinger();
    } else if (!strcmp(cmd, "lib")) {
        // lib              列存档
        // lib use <n>      载入第 n 条
        // lib del <n>      删第 n 条
        if (!arg) {
            capture::cardRefresh();
            Serial.printf("LIB n=%d sd=%d\n", capture::cardCount(), (int)capture::cardReady());
            char nm[40], lb[24], cd[12];
            for (int i = 0; i < capture::cardCount(); i++) {
                capture::cardName(i, nm, sizeof(nm));
                capture::cardLabel(i, lb, sizeof(lb));
                capture::cardCode(i, cd, sizeof(cd));
                Serial.printf("LIB %d %s  [%s]  %s %s\n", i + 1, nm, lb,
                              CapCC1101::bandName((CapBand)capture::cardBand(i)), cd);
            }
        } else if (!strncmp(arg, "name ", 5)) {
            // lib name <n> <新名字>    （空名字 = 恢复默认，用文件名当显示名）
            int i = atoi(arg + 5) - 1;
            const char* sp = strchr(arg + 5, ' ');
            const char* nm = sp ? sp + 1 : "";
            bool ok = capture::cardRename(i, nm);
            Serial.printf("%s lib name %d = \"%s\"\n", ok ? "OK" : "ERR", i + 1, nm);
        } else if (!strncmp(arg, "use ", 4)) {
            int i = atoi(arg + 4) - 1;
            bool ok = capture::cardLoad(i);
            // 载入后把频段跟着切过去，否则重放会用错频段（CLI 和界面要走同一条路）
            if (ok) { band = (CapBand)capture::data().band; rf.setBand(band); }
            Serial.printf("%s lib use %d n=%u band=%s\n", ok ? "OK" : "ERR", i + 1,
                          capture::data().n, CapCC1101::bandName(band));
        } else if (!strncmp(arg, "del ", 4)) {
            int i = atoi(arg + 4) - 1;
            Serial.printf("%s lib del %d\n", capture::cardDelete(i) ? "OK" : "ERR", i + 1);
        } else {
            Serial.println("ERR lib [use|del] <n>");
        }
    } else if (!strcmp(cmd, "load")) {
        bool ok = capture::load();
        Serial.printf("%s load n=%u\n", ok ? "OK" : "ERR", capture::data().n);
    } else if (!strcmp(cmd, "key")) {
        if (!arg) { Serial.println("ERR arg"); return; }
        // 也接受特殊键名，方便脚本走完整套 UI 流程
        if (!strcmp(arg, "enter")) onEnter();
        else if (!strcmp(arg, "space")) onSpace();
        else if (!strcmp(arg, "del")) {
            // 和物理 DEL 走同一套语义：确认态里只取消，不退屏
            if (subDelAsk) { subDelAsk = false; delSwallowUntil = millis() + 250; }
            else if (libDelAsk) { libDelAsk = false; delSwallowUntil = millis() + 250; }
            else if (subRen) subRenBack();
            else leaveScreen();
        }
        else onChar(arg[0]);
        Serial.printf("OK key=%s\n", arg);
    } else {
        Serial.printf("ERR unknown %s\n", cmd);
    }
}

static void cliPoll() {
    static char buf[96];
    static uint8_t len = 0;
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\r') continue;
        if (c == '\n') {
            buf[len] = 0;
            if (len) cliExec(buf);
            len = 0;
            continue;
        }
        if (len < sizeof(buf) - 1) buf[len++] = c;
    }
}

// ── 主流程 ───────────────────────────────────────────────
void setup() {
    // M5Unified 与 M5UnitUnified 各装一次 GPIO ISR 服务，第二次会打一条
    // 无害的 ESP_LOG 错误。屏蔽 gpio 这个 tag，保证串口输出只剩我们的协议文本。
    esp_log_level_set("gpio", ESP_LOG_NONE);

    auto cfg = M5.config();
    // 键盘不用官方那套：它靠 TCA8418 的 INT 引脚中断，中断一断键盘就整体失灵
    // （主循环/串口/屏幕都正常，看起来像"假死"）。这里换成主动轮询，
    // 并且把丢掉的抬起事件清理掉，见 kbpoll.cpp。
    M5Cardputer.begin(cfg, false);
    g_kb = new PollKeyboardReader();
    M5Cardputer.Keyboard.begin(std::unique_ptr<KeyboardReader>(g_kb));
    if (M5Cardputer.Display.height() > M5Cardputer.Display.width()) {
        M5Cardputer.Display.setRotation(1);
    }
    M5Cardputer.Display.setBrightness(110);
    M5Cardputer.Display.fillScreen(cfg::BG);

    Serial.begin(115200);
    delay(120);

    loadSettings();   // 先读回语言，启动画面也要跟着切换
    ui::begin();
    drawSplash(T(S_BOOT_POWER));

    Serial.printf("[boot] ADVCapmod v%s lang=%s rst=%d\n", cfg::FW_VERSION, i18n::isEn() ? "en" : "zh",
                  (int)esp_reset_reason());
    rf.begin();
    Serial.printf("[boot] cc1101 ver=0x%02X ok=%d\n", rf.chipVersion(), (int)rf.present());

    bool nfcOk = nfc::begin();
    Serial.printf("[boot] nfc ready=%d id=%u/%u idok=%d err=%s\n", (int)nfcOk, nfc::idType(),
                  nfc::idRev(), (int)nfc::idOk(), nfc::lastError());

    rf.setBand(band);

    capture::begin(&rf);
    bool loaded = capture::load();
    Serial.printf("[boot] capture loaded=%d n=%u\n", (int)loaded, capture::data().n);

    // SD 卡挂在同一路 SPI 上，必须在 CC1101 初始化之后；挂不上只是没有存档功能
    capture::cardBegin();
    Serial.printf("[boot] sd=%d codes=%d\n", (int)capture::cardReady(), capture::cardCount());

    // M 破解的字典 = 内置 2511 条 + SD 追加（/caplab/mfkeys.txt，含密钥提取写入的）
    if (capture::cardReady()) {
        Serial.printf("[boot] mfc sd dict +%d total=%d\n", mfc::dictLoadSd(), mfc::dictCount());
    }

    // 克隆卡住在 NVS 里，重启后自动回到上次的模式（`clone off` 过的不会回来）
    if (nfc::cloneRestore()) {
        Serial.printf("[boot] clone restored type=%s uid=%s len=%u\n",
                      nfc::tagTypeName(nfc::cloneCurrent().typeCode), nfc::emuUidText(),
                      (unsigned)nfc::cloneCurrent().userLen);
    }

    drawSplash(nfcOk ? T(S_BOOT_READY) : T(S_BOOT_NFC_OFF));
    delay(350);

    screen = SCR_MENU;
    Serial.println("READY");
    cmdHelp();
}

// 模拟时手机贴在背面，用户看不见屏幕，所以用声音报告进度。
// 三种事件频率拉开距离，避免和之前那声混在一起听不清：
//   读卡器靠近     1400Hz 短促
//   完成一次读取   2800Hz 稍长（优先，会盖掉上面那声）
static void emuFeedback() {
    static uint8_t  prevSt = 255;
    static uint16_t prevHits = 0;
    static uint32_t prevSess = 0;

    const uint8_t  st = (uint8_t)nfc::emuState();
    const uint16_t hits = nfc::emuHits();
    const uint32_t sess = nfc::emuSession();

    // 新一轮模拟开始：先把基线对齐，否则上一轮的 hits 会让这一轮第一次读取不响
    if (sess != prevSess) {
        prevSess = sess;
        prevSt = st;
        prevHits = hits;
        return;
    }

    if (hits > prevHits) {
        M5.Speaker.tone(1400, 35);   // 读卡器来了
    } else if (st == (uint8_t)nfc::EmuState::Waiting && prevSt != (uint8_t)nfc::EmuState::Waiting) {
        M5.Speaker.tone(2800, 60);   // 读完 / 手机拿开了
    } else if (st == (uint8_t)nfc::EmuState::Error) {
        M5.Speaker.tone(600, 120);
    }

    prevSt = st;
    prevHits = hits;
}

void loop() {
    M5Cardputer.update();
    // begin(cfg,false) 之后 M5Cardputer.update() 不再碰键盘，这里自己驱动。
    // 轮询式读取器一次把 FIFO 排空，主循环卡顿时也不会丢事件。
    M5Cardputer.Keyboard.updateKeyList();
    if (M5Cardputer.Keyboard.isChange()) {          // isChange() 会改内部基线，只能问一次
        M5Cardputer.Keyboard.updateKeysState();
        handleKeys();
    }
    cliPoll();

    uint32_t now = millis();

    // 采集：一直监听，直到解出完整帧或用户手动停止。
    // 以前是「静音 400ms / 缓冲满 / 10 秒超时」就收工并提示"只有噪声"，
    // 用户必须反复按遥控碰运气。现在改成常驻监听：
    //   · 解出帧 -> 立即冻结结果、自动存档
    //   · 缓冲满 -> 丢掉最老的 40% 继续听（compactBuffer）
    //   · 只有检测到前端自激（天线没接/开关没切，20 万边沿每秒）才提示一次，但不停止
    {
        static uint16_t lastEdges = 0;
        static uint32_t lastSniff = 0;
        static bool     noiseWarned = false;
        if (capture::armed()) {
            uint16_t e = capture::liveEdges();
            if (e != lastEdges) lastEdges = e;

            uint32_t ms = capture::armedMs();

            if (!noiseWarned && ms > 1200 && e < 8 &&
                (capture::rawEdges() * 1000 / ms) > 200000) {
                noiseWarned = true;
                ui::toast(T(S_NOISE_ONLY_ANT), cfg::DANGER);
            }

            bool got = false;
            if (now - lastSniff >= 60) {
                lastSniff = now;
                got = capture::sniffDecode();
            }

            if (got) {
                capture::disarmKeep();        // 冻结结果，别再来一遍
                capture::save();
                capture::cardSave();          // 同时落一份到 SD，方便以后翻出来重放
                ui::toast(T(S_CAPTURE_DONE), cfg::OK);
                M5.Speaker.tone(2200, 30);
            } else if (capture::bufferFull()) {
                capture::compactBuffer();     // 缓冲满：丢最老的，继续监听
            }
        } else {
            lastEdges = 0;
            noiseWarned = false;
        }
    }

    const bool scanOwnsDraw = (screen == SCR_SCAN && scanRun);   // 扫描时刷屏由 scanTick 对齐
    if (scanOwnsDraw) scanTick(now);

    if (screen == SCR_NFC && !nfc::emuRunning()) {
        if (cloneArmed) {
            // 常驻收录：每 180ms 做一次「选卡 + 读全片」的单次握手。
            // 没有超时，贴卡找位置要多久都行；读不到就 silently 继续等。
            if (now - cloneScanAt > 180) {
                cloneScanAt = now;
                cloneStep();
            }
        } else {
            // 扫到卡后会停在 NFC_FOUND 不再轮询，卡拿走了屏幕还挂着旧信息。
            // 停 4 秒后清空重扫：既不会刚显示就被抹掉，又能感知换卡/拿开。
            if (nfcSt == NFC_FOUND && now - nfcAt > 4000) {
                card = nfc::Card{};
                nfcSt = NFC_IDLE;
            }
            if (nfcSt == NFC_IDLE && now - nfcAt > 900) {
                nfcAt = now;
                pollNfc();
                // A 扫不到时低频试 Type B（身份证/社保卡）：模式切换要重配
                // 寄存器、等场起振，不能高频，攒 4 轮（≈3.6s）试一次。
                if (nfcSt == NFC_IDLE) {
                    if (++s_bCnt >= 6) {   // ≈6s 一次：B 探测要切模式，频率高会拖慢 A 轮询
                        s_bCnt = 0;
                        nfc::CardB b;
                        if (nfc::scanB(b)) {
                            s_bcard = b;
                            s_bMiss = 0;
                        } else if (++s_bMiss >= 3) {
                            s_bcard = nfc::CardB{};   // 卡拿走了，清掉显示
                            s_bMiss = 0;
                        }
                        // B 探测切过模式，下一轮 A 扫描可能落空一次——别让它
                        // 累积进 recover()（芯片重初始化），否则感觉就是"不灵敏"
                        nfcMisses = 0;
                    }
                }
            }
        }
    }

    // 模拟状态机必须高频轮询：读卡器发完帧后留给卡回答的窗口很短。
    // 但动画不用跟着跑，还是 30fps。串口起的模拟也要能跑，所以不限定屏幕。
    if (nfc::emuRunning()) {
        nfc::emuUpdate();
        emuFeedback();
        if (now - lastFrame >= 33) {
            lastFrame = now;
            render(now);
        }
        delay(1);
        return;
    }

    // Classic 完整模拟：AUTH nt 应答延迟敏感，同样高频轮询
    if (nfc::mfcFullRunning()) {
        nfc::mfcFullUpdate();
        if (now - lastFrame >= 33) {
            lastFrame = now;
            render(now);
        }
        delay(0);
        return;
    }

    // Classic UID 壳模拟：同样的高频轮询要求（AUTH nt 应答延迟敏感）
    if (nfc::mfcShellRunning()) {
        nfc::mfcShellUpdate();
        if (now - lastFrame >= 33) {
            lastFrame = now;
            render(now);
        }
        delay(0);
        return;
    }

    if (!scanOwnsDraw && now - lastFrame >= 33) {
        lastFrame = now;
        render(now);
    }

    delay(2);
}
