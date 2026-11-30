#include "capture.h"
#include "i18n.h"
#include <Preferences.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <driver/rmt.h>
#include <SD.h>
#include <SPI.h>

namespace capture {

static CapCC1101* s_rf = nullptr;

// ── 中断采集缓冲（放 DRAM，ISR 里只做赋值，绝不调用函数）─────
static volatile uint16_t isr_cnt = 0;
static volatile uint16_t isr_dur[CAP_MAX_SEG];
static volatile uint8_t  isr_lvl[CAP_MAX_SEG];
static volatile uint32_t isr_last = 0;
static volatile uint8_t  isr_cur = 0;
static volatile bool     isr_full = false;
static volatile uint32_t isr_raw = 0;      // 所有边沿（含被丢弃的噪声），用于评估中断负载
static uint32_t          isr_armAt = 0;

static CaptureData s_data;
static Decoded     s_dec;
static bool        s_armed = false;
static uint16_t    s_disarmCount = 0;

static uint16_t s_off = 0;   // analyze() 的解析起点（只解缓冲后半段时用）
static uint16_t s_min = 0, s_max = 0;
static uint32_t s_total = 0;

// analyze() 解出的那一帧符号序列。抽成全局是为了让「裁剪有效帧」能按同一帧模板
// 去缓冲里数重复、定起止位置，不用把匹配逻辑抄两遍（抄了就会两边不一致）。
static uint8_t  s_best[64];
static uint8_t  s_bestLen = 0;

static char s_hint[40] = "";

static void IRAM_ATTR gdoISR() {
    uint32_t now = micros();
    uint32_t d = now - isr_last;
    isr_last = now;
    isr_raw++;

    // 噪声尖峰：没接天线时前端会自激出 ~250kHz 方波（脉宽仅几微秒），
    // 真实遥控脉冲都在 100us 以上，所以这里直接丢，只跟电平不记账。
    if (d < 90) {
        isr_cur = (uint8_t)gpio_get_level((gpio_num_t)CAP_PIN_GDO0);
        return;
    }

    uint16_t i = isr_cnt;
    if (i < CAP_MAX_SEG) {
        isr_dur[i] = (d > CAP_DUR_CLAMP) ? CAP_DUR_CLAMP : (uint16_t)d;
        isr_lvl[i] = isr_cur;
        isr_cur = (uint8_t)gpio_get_level((gpio_num_t)CAP_PIN_GDO0);
        isr_cnt = i + 1;
    } else {
        isr_full = true;
    }
}

// ── 采集后处理 ───────────────────────────────────────────

// 丢弃第 0 段（attach 到首个边沿之间的空档没有意义），并把 <24us 的毛刺并进下一段
static void harvest() {
    uint16_t n = isr_cnt;
    if (n > CAP_MAX_SEG) n = CAP_MAX_SEG;

    static uint16_t td[CAP_MAX_SEG];
    static uint8_t  tl[CAP_MAX_SEG];
    uint16_t m = 0;
    for (uint16_t i = 1; i < n && m < CAP_MAX_SEG; i++) {
        td[m] = isr_dur[i];
        tl[m] = isr_lvl[i];
        m++;
    }

    uint16_t k = 0;
    for (uint16_t i = 0; i < m; i++) {
        if (i + 1 < m && td[i] < 24) {
            uint32_t sum = (uint32_t)td[i + 1] + td[i];
            td[i + 1] = (sum > CAP_DUR_CLAMP) ? CAP_DUR_CLAMP : (uint16_t)sum;
            continue;
        }
        s_data.dur[k] = td[i];
        s_data.lvl[k] = tl[i];
        k++;
    }
    s_data.n = k;
    s_data.band = s_rf ? (uint8_t)s_rf->band() : (uint8_t)BAND_433;
}

static int cmpU16(const void* a, const void* b) {
    return (int)(*(const uint16_t*)a) - (int)(*(const uint16_t*)b);
}

// 把时长换算成符号：0=短 1=长 2=超长(帧间隔)
static inline int clsOf(uint16_t d, uint16_t T) {
    if (d < (uint32_t)T * 18 / 10) return 0;
    if (d < (uint32_t)T * 50 / 10) return 1;
    return 2;
}

// 从 s 开始是不是 s_best 记下的那一帧（N 个位 => 2N 段）。
// 数重复次数、定位有效帧起止都用它，保证「认帧」的标准只有一份。
static bool frameAt(uint16_t s, uint8_t N, uint16_t T, const uint8_t* best) {
    const uint16_t n = s_data.n;
    if ((uint32_t)s + (uint32_t)N * 2 > n) return false;
    if (s_data.lvl[s] != 1) return false;
    for (uint8_t k = 0; k < N; k++) {
        int x = clsOf(s_data.dur[s + k * 2], T);
        int y = clsOf(s_data.dur[s + k * 2 + 1], T);
        if (x == 2 || y == 2) return false;
        uint8_t sym = (x != y) ? (uint8_t)(x == 0 ? 0 : 1) : (uint8_t)(x == 0 ? 2 : 3);
        if (sym != best[k]) return false;
    }
    return true;
}

void analyze() {
    s_dec = Decoded{};
    s_min = 0;
    s_max = 0;
    s_total = 0;

    const uint16_t n = s_data.n;
    if (n < 4) {
        strcpy(s_dec.kind, "empty");
        return;
    }

    for (uint16_t i = s_off; i < n; i++) {
        uint16_t d = s_data.dur[i];
        s_total += d;
        if (s_min == 0 || d < s_min) s_min = d;
        if (d > s_max) s_max = d;
    }

    // 基准 T：取 60..2500us 的时长，排序后 15% 分位，再用邻域均值精修
    static uint16_t v[CAP_MAX_SEG];
    uint16_t c = 0;
    for (uint16_t i = s_off; i < n; i++) {
        uint16_t d = s_data.dur[i];
        if (d >= 60 && d <= 2500) v[c++] = d;
    }
    if (c < 6) {
        strcpy(s_dec.kind, "raw");
        return;
    }
    qsort(v, c, sizeof(uint16_t), cmpU16);

    uint16_t T = v[(uint32_t)c * 15 / 100];
    if (T < 60) T = 60;
    uint32_t sum = 0;
    uint16_t cnt = 0;
    for (uint16_t i = 0; i < c; i++) {
        if (v[i] > (uint32_t)T * 85 / 100 && v[i] < (uint32_t)T * 115 / 100) {
            sum += v[i];
            cnt++;
        }
    }
    if (cnt) T = (uint16_t)(sum / cnt);
    s_dec.base_us = T;

    // 扫出最长的一段「高-低」配对序列
    s_bestLen = 0;
    uint16_t i = s_off;
    while (i + 1 < n) {
        if (s_data.lvl[i] != 1) { i++; continue; }
        int a = clsOf(s_data.dur[i], T);
        int b = clsOf(s_data.dur[i + 1], T);
        if (a == 2 || b == 2) { i++; continue; }

        uint8_t syms[64];
        uint16_t len = 0, j = i;
        while (j + 1 < n && len < 64) {
            int x = clsOf(s_data.dur[j], T);
            int y = clsOf(s_data.dur[j + 1], T);
            if (x == 2 || y == 2) break;
            if (x != y) {
                syms[len++] = (x == 0) ? 0 : 1;          // 短长=0 长短=1
            } else if (x == 0) {
                syms[len++] = 2;                          // 短短=浮动位
            } else {
                break;                                    // 长长=非法，帧结束
            }
            j += 2;
        }
        if (len > s_bestLen) {
            s_bestLen = (uint8_t)len;
            memcpy(s_best, syms, len);
        }
        i = (j > i) ? j : i + 1;
    }

    // 全同符号说明只是噪声在重复，不是真码，宁可认「raw」也别骗人
    if (s_bestLen >= 12) {
        uint8_t n0 = (s_bestLen >= 24) ? 24 : 12;
        bool uniform = true;
        for (uint8_t k = 1; k < n0; k++) {
            if (s_best[k] != s_best[0]) {
                uniform = false;
                break;
            }
        }
        if (uniform) s_bestLen = 0;
    }

    if (s_bestLen >= 24) {
        // 24bit PWM（EV1527 / PT2262 的纯二进制帧）
        uint32_t val = 0;
        bool clean = true;
        for (uint8_t k = 0; k < 24; k++) {
            if (s_best[k] == 2) clean = false;
            val = (val << 1) | (s_best[k] == 1 ? 1u : 0u);
        }
        s_dec.value = val;
        s_dec.bits = 24;
        s_dec.ok = true;
        s_dec.tri = !clean;
        s_dec.repeats = (uint8_t)(s_bestLen / 24);
        if (clean) {
            snprintf(s_dec.text, sizeof(s_dec.text), "%06X", (unsigned)val);
            strcpy(s_dec.kind, "PWM24");
        } else {
            // 含浮动位就按 12 位三态显示
            for (uint8_t k = 0; k < 12; k++) {
                s_dec.text[k] = (s_best[k] == 0) ? '0' : (s_best[k] == 1 ? '1' : 'F');
            }
            s_dec.text[12] = 0;
            s_dec.bits = 12;
            strcpy(s_dec.kind, "TRI12");
        }
    } else if (s_bestLen >= 12) {
        for (uint8_t k = 0; k < 12; k++) {
            s_dec.text[k] = (s_best[k] == 0) ? '0' : (s_best[k] == 1 ? '1' : 'F');
        }
        s_dec.text[12] = 0;
        s_dec.bits = 12;
        s_dec.ok = true;
        s_dec.repeats = (uint8_t)(s_bestLen / 12);
        strcpy(s_dec.kind, "TRI12");
    } else {
        strcpy(s_dec.kind, s_max > (uint32_t)s_min * 6 ? "framed" : "raw");
    }

    // 重复次数：帧与帧之间有同步间隔，不能只看连续段，得全缓冲扫一遍
    if (s_dec.ok) {
        const uint8_t N = (s_dec.bits == 24) ? 24 : 12;
        uint8_t reps = 0;
        for (uint16_t s = s_off; (uint32_t)s + (uint32_t)N * 2 <= n; s++) {
            if (frameAt(s, N, T, s_best)) reps++;
        }
        s_dec.repeats = reps ? reps : 1;

        // 有效性门槛：真实遥控一按会连着发很多帧（实测 EV1527 能到 27 次），
        // 而环境噪声凑出来的"码"在整段缓冲里只会出现一次。
        // 没有这道门槛，常驻监听会被噪声立刻误触发（rep=1 的假 TRI12）。
        const uint8_t need = (s_dec.bits == 12) ? 3 : 2;
        if (s_dec.repeats < need) {
            s_dec.ok = false;
            strcpy(s_dec.kind, "raw");
        }
    }
}

// ── 有效帧裁剪 ───────────────────────────────────────────
// 缓冲里绝大部分是环境噪声：315 实测 n=1173、总长 1.15s，而真码只有 rep=2
// （T=218us 的 PWM24，一帧才 15.7ms）。整段原样发出去有两个坏处：
//   1) 发射要 1 秒多，而廉价超外差接收模块的 AGC 会被前面那串噪声打饱和，
//      等真码到了反而收不到——这才是「采得到、发不动」的典型原因；
//   2) 存档跟着变成几十 KB，载入也慢。
// 这里把缓冲收窄成「首帧前的那个帧间隔 → 末帧结束」，只留干净的部分。
static bool trimToFrames() {
    if (!s_dec.ok || s_bestLen == 0) return false;
    const uint8_t  N = (s_dec.bits == 24) ? 24 : 12;
    const uint16_t need = (uint16_t)N * 2;
    const uint16_t T = s_dec.base_us ? s_dec.base_us : 300;
    if (s_data.n < need) return false;

    uint16_t first = 0xFFFF, lastEnd = 0;
    for (uint16_t s = 0; (uint32_t)s + need <= s_data.n; s++) {
        if (!frameAt(s, N, T, s_best)) continue;
        if (first == 0xFFFF) first = s;
        lastEnd = (uint16_t)(s + need);
    }
    if (first == 0xFFFF || lastEnd <= first) return false;

    // 首帧前面那段帧间隔（低电平、比一个长符号还长）留着：
    // 接收端需要一点静默才好重新对齐，直接顶着噪声进码容易丢第一帧
    uint16_t start = first;
    if (first > 0) {
        uint16_t p = (uint16_t)(first - 1);
        if (s_data.lvl[p] == 0 && s_data.dur[p] >= (uint32_t)T * 4) start = p;
    }
    if (start == 0 && lastEnd >= s_data.n) return false;   // 本来就已经是干净的

    const uint16_t oldN = s_data.n;
    uint16_t m = 0;
    for (uint16_t i = start; i < lastEnd; i++, m++) {
        s_data.dur[m] = s_data.dur[i];
        s_data.lvl[m] = s_data.lvl[i];
    }
    s_data.n = m;
    s_off = 0;
    const Decoded keep = s_dec;   // 裁完再解一次，万一边界切坏了也别把结果弄丢
    analyze();
    if (!s_dec.ok) s_dec = keep;
    Serial.printf("[trim] %u -> %u seg reps=%u code=%s\n", oldN, s_data.n,
                  s_dec.repeats, s_dec.text);
    return true;
}

bool trim() { return trimToFrames(); }

// ── 对外 ─────────────────────────────────────────────────

void begin(CapCC1101* drv) {
    s_rf = drv;
    s_data.n = 0;
    s_dec = Decoded{};
}

void arm(float mhzOverride) {
    if (!s_rf || s_armed) return;
    isr_cnt = 0;
    isr_full = false;
    isr_raw = 0;
    isr_last = micros();
    isr_armAt = isr_last;
    isr_cur = (uint8_t)digitalRead(CAP_PIN_GDO0);

    s_rf->enterOokRx();
    if (mhzOverride >= 300.0f && mhzOverride <= 930.0f) {
        // 频段默认频点之外的点（比如 433 的二次谐波 867.84）。放在 attachInterrupt
        // 之前做，改频引起的 GDO0 抖动不会被记进缓冲。
        s_rf->setFrequencyMHz(mhzOverride);
        s_rf->strobe(CC_SRX);
        delay(3);                       // 等 PLL 重新校准
        isr_last = micros();
        isr_armAt = isr_last;
        isr_cur = (uint8_t)digitalRead(CAP_PIN_GDO0);
        Serial.printf("[arm] freq=%.3fMHz\n", mhzOverride);
    }
    attachInterrupt(digitalPinToInterrupt(CAP_PIN_GDO0), gdoISR, CHANGE);
    s_armed = true;
}

void disarm() {
    if (!s_armed) return;
    s_disarmCount++;
    detachInterrupt(digitalPinToInterrupt(CAP_PIN_GDO0));
    s_armed = false;
    if (s_rf) s_rf->idle();
    harvest();
    analyze();
    if (s_dec.ok) trimToFrames();
}

bool armed() { return s_armed; }
uint16_t disarmCount() { return s_disarmCount; }
uint16_t liveEdges() { return isr_cnt; }
uint32_t rawEdges() { return isr_raw; }
uint32_t armedMs() { return s_armed ? (micros() - isr_armAt) / 1000 : 0; }
bool bufferFull() { return isr_full; }

void diagSample(uint32_t ms, uint32_t* raw, uint16_t* valid, uint16_t* minD, uint16_t* maxD) {
    if (s_armed) disarm();

    isr_cnt = 0;
    isr_full = false;
    isr_raw = 0;
    isr_last = micros();
    isr_cur = (uint8_t)digitalRead(CAP_PIN_GDO0);

    attachInterrupt(digitalPinToInterrupt(CAP_PIN_GDO0), gdoISR, CHANGE);
    uint32_t t0 = millis();
    while (millis() - t0 < ms) delay(1);
    detachInterrupt(digitalPinToInterrupt(CAP_PIN_GDO0));

    uint16_t n = isr_cnt;
    if (n > CAP_MAX_SEG) n = CAP_MAX_SEG;

    uint16_t mn = 0, mx = 0;
    for (uint16_t i = 1; i < n; i++) {   // 第 0 段是 attach 到首个边沿的空档，不计
        uint16_t d = isr_dur[i];
        if (!mn || d < mn) mn = d;
        if (d > mx) mx = d;
    }
    if (raw) *raw = isr_raw;
    if (valid) *valid = (n > 1) ? (uint16_t)(n - 1) : 0;
    if (minD) *minD = mn;
    if (maxD) *maxD = mx;
}

const CaptureData& data() { return s_data; }
const Decoded& decoded() { return s_dec; }
bool hasData() { return s_data.n >= 4; }
uint16_t minUs() { return s_min; }
uint16_t maxUs() { return s_max; }
uint32_t totalUs() { return s_total; }

void clear() {
    if (s_armed) disarm();
    s_data.n = 0;
    s_dec = Decoded{};
    s_min = s_max = 0;
    s_total = 0;
    // 清空要连 NVS 一起擦：开机自动恢复读的是 "cap" 命名空间，
    // 只清内存的话重启后上次采的（或演示数据）又会回来。
    Preferences p;
    if (p.begin("cap", false)) p.clear();
}

// ── RMT 精确重放 ─────────────────────────────────────────
// 这个内核里没有新版 rmt_tx 驱动，只能用旧版 rmt.h；硬件定时一样准。
// ESP32-S3 的旧版 RMT 驱动只有 0-3 号是发送通道
static const rmt_channel_t RMT_CH = RMT_CHANNEL_0;
static bool            s_rmtInstalled = false;
static rmt_item32_t    s_sym[CAP_MAX_SEG / 2 + 2];

static bool rmtEnsure() {
    if (s_rmtInstalled) return true;
    rmt_config_t cfg = RMT_DEFAULT_CONFIG_TX((gpio_num_t)CAP_PIN_GDO0, RMT_CH);
    cfg.clk_div = 80;   // 80MHz / 80 = 1MHz -> 1 tick = 1us
    if (rmt_config(&cfg) != ESP_OK) return false;
    if (rmt_driver_install(RMT_CH, 0, 0) != ESP_OK) return false;
    s_rmtInstalled = true;
    return true;
}

static void rmtRelease() {
    if (s_rmtInstalled) {
        rmt_driver_uninstall(RMT_CH);
        s_rmtInstalled = false;
    }
    pinMode(CAP_PIN_GDO0, INPUT);
}

// 把采集段打包成 RMT 项（每项两个边沿）。
// 用「流式写入器」而不是先拼一个段数组：重复发射时要在块与块之间补静默，
// 边生成边打包最省事，也不用为中间结果再占一块缓冲。
struct SymWriter {
    rmt_item32_t* out;
    size_t cap;
    size_t cnt = 0;
    bool   half = false;
    void put(uint8_t lvl, uint16_t dur) {
        if (cnt >= cap) return;
        if (!half) {
            out[cnt].level0 = lvl;
            out[cnt].duration0 = dur ? dur : 1;
            half = true;
        } else {
            out[cnt].level1 = lvl;
            out[cnt].duration1 = dur;
            cnt++;
            half = false;
        }
    }
    size_t finish() {
        if (half) { out[cnt].level1 = 0; out[cnt].duration1 = 0; cnt++; half = false; }
        return cnt;
    }
};

// 真实遥控按住一次会连发十几二十帧（实测 EV1527 到过 27 帧）。
// 手里只采到 2~4 帧时，不少接收芯片的滑动窗口还没攒够就结束了，
// 表现就是「解析对了、发出去却没反应」。这里把整块重复到大约 12 帧。
static uint8_t replayLoops(const CaptureData& src) {
    if (!s_dec.ok || s_dec.repeats == 0) return 1;
    uint8_t loops = (uint8_t)((12u + s_dec.repeats - 1) / s_dec.repeats);
    if (loops < 1) loops = 1;
    if (loops > 12) loops = 12;
    const size_t capItems = CAP_MAX_SEG / 2 + 1;
    const size_t perItems = (size_t)src.n / 2 + 2;   // +2 给块间静默留位置
    while (loops > 1 && perItems * loops > capItems) loops--;
    return loops;
}

static size_t buildSymbols(const CaptureData& src, rmt_item32_t* out, size_t cap,
                           uint8_t loops, uint16_t gapUs) {
    SymWriter w{out, cap, 0, false};
    for (uint8_t l = 0; l < loops; l++) {
        if (l && gapUs) w.put(0, gapUs);     // 块间静默，别让下一帧贴着上一帧的最后一段
        for (uint16_t i = 0; i < src.n; i++) w.put((uint8_t)(src.lvl[i] & 1), src.dur[i]);
        if (w.cnt >= cap) break;
    }
    return w.finish();
}

bool replay(bool allowTx) {
    s_hint[0] = 0;
    if (!allowTx) {
        strcpy(s_hint, T(S_TX_LOCKED_HINT));
        return false;
    }
    if (!s_rf || s_data.n < 6) {
        strcpy(s_hint, T(S_NO_DATA));
        return false;
    }
    if (s_armed) disarm();

    // 异步发送模式下 GDO0 变成芯片的输入脚，波形由主机灌进去
    s_rf->enterOokTx();
    if (!rmtEnsure()) {
        strcpy(s_hint, T(S_RMT_FAIL));
        return false;
    }

    // 块本身以静默开头（trim 保留了首帧前的帧间隔）就不用另补；
    // 否则每次重复前先垫一段 12T 的低电平。
    uint16_t gapUs = 0;
    if ((s_data.lvl[0] & 1) != 0) {
        uint32_t g = (uint32_t)(s_dec.base_us ? s_dec.base_us : 300) * 12;
        if (g < 2000) g = 2000;
        if (g > 20000) g = 20000;
        gapUs = (uint16_t)g;
    }
    const uint8_t loops = replayLoops(s_data);
    size_t cnt = buildSymbols(s_data, s_sym, CAP_MAX_SEG / 2 + 1, loops, gapUs);

    esp_err_t e = rmt_write_items(RMT_CH, s_sym, cnt, true);
    bool ok = (e == ESP_OK);
    rmtRelease();

    if (s_rf) {
        s_rf->enterOokRx();
        s_rf->idle();
    }
    if (!ok) strcpy(s_hint, T(S_SEND_FAIL));
    Serial.printf("[tx] band=%s n=%u items=%u loops=%u gap=%uus %s\n",
                  s_rf ? CapCC1101::bandName(s_rf->band()) : "?", s_data.n,
                  (unsigned)cnt, loops, gapUs, ok ? "OK" : "ERR");
    return ok;
}

const char* replayHint() { return s_hint; }

// ── 掉电保存（只存一份，重启后还能重放）──────────────────
static const uint16_t SAVE_MAX = 1000;

bool save() {
    if (s_data.n < 6) return false;
    uint16_t n = s_data.n > SAVE_MAX ? SAVE_MAX : s_data.n;
    Preferences p;
    if (!p.begin("cap", false)) return false;
    p.putUShort("n", n);
    p.putUChar("band", s_data.band);
    p.putBytes("dur", s_data.dur, n * sizeof(uint16_t));
    p.putBytes("lvl", s_data.lvl, n);
    p.end();
    return true;
}

bool load() {
    Preferences p;
    if (!p.begin("cap", true)) return false;
    uint16_t n = p.getUShort("n", 0);
    if (n < 6 || n > SAVE_MAX) {
        p.end();
        return false;
    }
    uint8_t band = p.getUChar("band", BAND_433);
    size_t got = p.getBytes("dur", s_data.dur, n * sizeof(uint16_t));
    size_t got2 = p.getBytes("lvl", s_data.lvl, n);
    p.end();
    if (got != n * sizeof(uint16_t) || got2 != n) {
        s_data.n = 0;
        return false;
    }
    s_data.n = n;
    s_data.band = band;
    analyze();
    return true;
}

// ── 自检：合成一帧 EV1527（0x123456，T=300us，重复两次）────
static void buildSynthetic() {
    s_data.n = 0;
    uint16_t k = 0;
    for (int rep = 0; rep < 2; rep++) {
        s_data.dur[k] = 300;  s_data.lvl[k] = 1; k++;   // 同步头
        s_data.dur[k] = 9300; s_data.lvl[k] = 0; k++;
        uint32_t val = 0x123456;
        for (int b = 23; b >= 0; b--) {
            bool one = (val >> b) & 1;
            s_data.dur[k] = one ? 900 : 300; s_data.lvl[k] = 1; k++;
            s_data.dur[k] = one ? 300 : 900; s_data.lvl[k] = 0; k++;
        }
    }
    s_data.n = k;
    s_data.band = s_rf ? (uint8_t)s_rf->band() : (uint8_t)BAND_433;
}

void selfTest() {
    CaptureData bak = s_data;
    Decoded bakd = s_dec;

    buildSynthetic();
    analyze();
    Serial.printf("[selftest] n=%u T=%u text=%s bits=%u ok=%d rep=%u kind=%s (expect 123456/24/ok/2/PWM24)\n",
                  s_data.n, s_dec.base_us, s_dec.text, s_dec.bits, (int)s_dec.ok, s_dec.repeats, s_dec.kind);

    s_data = bak;
    s_dec = bakd;
}

void demoFill() {
    if (s_armed) disarm();
    buildSynthetic();
    analyze();
}

// 硬件自环：芯片切到异步发送模式后 GDO0 变成输入（内部高阻），
// 这时用 RMT 驱动它同时用中断采回来，等于把「采集→解码」整条链路跑通。
// 为了不空载发射，先把发射功率压到最低。
void loopbackTest() {
    if (!s_rf) return;
    if (s_armed) disarm();

    buildSynthetic();
    CaptureData expect = s_data;

    // 芯片切异步发送模式：GDO0 变成它的输入脚（高阻），主机可以自由驱动
    s_rf->enterOokTx();
    s_rf->writeReg(CC_PATABLE, 0x00);   // 最小功率，避免空载发射
    s_rf->writeReg(CC_FREND0, 0x00);

    // ── A：验证 RMT 真的在按 1us 分辨率输出
    // 引脚被 RMT 占用后输入缓冲是关的，读不到电平，所以改测「阻塞发送耗时」：
    // 这段波形总长 76.8ms，若 RMT 没真跑，耗时会明显对不上。
    uint32_t rmtUs = 0;
    if (rmtEnsure()) {
        size_t cnt = buildSymbols(expect, s_sym, CAP_MAX_SEG / 2 + 1, 1, 0);
        uint32_t t0 = micros();
        bool ok = (rmt_write_items(RMT_CH, s_sym, cnt, true) == ESP_OK);
        rmtUs = ok ? (micros() - t0) : 0;
        rmtRelease();
    }

    // ── B：主机自己翻转引脚，让中断采集一遍
    isr_cnt = 0;
    isr_full = false;
    isr_last = micros();
    isr_cur = 0;

    pinMode(CAP_PIN_GDO0, OUTPUT);
    digitalWrite(CAP_PIN_GDO0, expect.lvl[0] ? HIGH : LOW);
    attachInterrupt(digitalPinToInterrupt(CAP_PIN_GDO0), gdoISR, CHANGE);

    for (uint16_t i = 0; i < expect.n; i++) {
        digitalWrite(CAP_PIN_GDO0, expect.lvl[i] ? HIGH : LOW);
        delayMicroseconds(expect.dur[i]);
    }
    // 收尾沿：中断是在「下一次跳变」时才结算上一段的时长，末段必须自己再翻一次
    // 才能结算出来。少了这一下，末帧永远缺一段，重复次数少数一次，
    // 自环就报 ok=0（以前一直是这个假失败，不是采集链路的问题）。
    delayMicroseconds(300);
    digitalWrite(CAP_PIN_GDO0, expect.lvl[expect.n - 1] ? LOW : HIGH);
    delayMicroseconds(300);

    detachInterrupt(digitalPinToInterrupt(CAP_PIN_GDO0));
    digitalWrite(CAP_PIN_GDO0, LOW);
    pinMode(CAP_PIN_GDO0, INPUT);

    harvest();
    analyze();

    Serial.printf("[loop] rmt=%luus(exp 76800) cap_edges=%u text=%s ok=%d T=%u kind=%s (expect 123456/ok)\n",
                  (unsigned long)rmtUs, s_data.n, s_dec.text, (int)s_dec.ok, s_dec.base_us, s_dec.kind);

    s_rf->enterOokRx();
    s_rf->idle();
}

// ── 边采边解 ─────────────────────────────────────────────

// 整段解不出来时，从后往前滑窗重试。
// 缓冲前半段通常只是环境噪声，会把「基准周期 T」的估计带偏，真正的帧挤在后面。
// 采集（sniffDecode）和载入存档（cardLoad）都要走这条路：
// 否则会出现「当时采出来能解，存到卡里再载入就解不出」的怪现象。
static bool analyzeSearch() {
    s_off = 0;
    analyze();
    if (s_dec.ok) { trimToFrames(); return true; }

    static const uint16_t wins[] = {400, 300, 220, 160};
    for (uint8_t k = 0; k < sizeof(wins) / sizeof(wins[0]); k++) {
        const uint16_t w = wins[k];
        if (s_data.n <= (uint16_t)(w + 60)) continue;
        s_off = (uint16_t)(s_data.n - w);
        analyze();
        if (s_dec.ok) { s_off = 0; trimToFrames(); return true; }
    }
    s_off = 0;
    return false;
}

bool sniffDecode() {
    if (!s_armed) return false;
    uint16_t n = isr_cnt;
    if (n < 24) return false;
    // 只在信号安静 1.5ms 以上时解，避免读到 ISR 正在写的半个周期
    if ((uint32_t)(micros() - isr_last) < 1500) return false;

    harvest();
    return analyzeSearch();
}

// 缓冲满了不要停：丢掉最老的 40%，把最近的留下，继续监听。
// 以前 bufferFull 直接收工报「只有噪声」，用户必须反复按遥控碰运气。
void compactBuffer() {
    noInterrupts();
    uint16_t n = isr_cnt;
    if (n >= CAP_MAX_SEG) {
        uint16_t keep = (uint16_t)(CAP_MAX_SEG * 3 / 5);
        uint16_t src = (uint16_t)(n - keep);
        for (uint16_t i = 0; i < keep; i++) {
            isr_dur[i] = isr_dur[src + i];
            isr_lvl[i] = isr_lvl[src + i];
        }
        isr_cnt = keep;
    }
    isr_full = false;
    interrupts();
}

void disarmKeep() {
    if (!s_armed) return;
    s_disarmCount++;
    detachInterrupt(digitalPinToInterrupt(CAP_PIN_GDO0));
    s_armed = false;
    if (s_rf) s_rf->idle();
    // 有意不调用 harvest()/analyze()：保留 sniffDecode() 刚解出的结果
}

// ── SD 卡代码库 ──────────────────────────────────────────
// 文件放 /caplab/*.cap，纯文本：
//   B=433  T=4C1881  K=PWM24  N=123  L0=1  D=300,900,...
// 直接看得到、改得动，也方便电脑上备份。

static bool  s_cardTried = false;
static bool  s_cardOk = false;
static int   s_cardN = 0;

// 每条存档在扫描时就把「文件名 / 显示名 / 码值 / 频段」一起读出来缓存：
// 列表每帧都要画，绘制过程里绝不能碰 SD（一次读卡就够卡一帧）。
struct CardEnt {
    char    file[40];    // 文件名（含 .cap）
    char    label[24];   // 显示名：文件里有 NM= 就用它，否则用去掉 .cap 的文件名
    char    code[12];    // T= 解出的码值，列表右侧显示
    uint8_t band = 0;
};
static CardEnt s_card[32];
static const char* CARD_DIR = "/caplab";

static void cardScan();
static uint8_t parseBandField(const char* v);

void cardBegin() {
    if (s_cardTried) return;
    s_cardTried = true;
    pinMode(CAP_PIN_SD_CS, OUTPUT);
    digitalWrite(CAP_PIN_SD_CS, HIGH);
    // 和 CC1101/NFC 共用 SPI，频率放低一点更稳
    s_cardOk = SD.begin(CAP_PIN_SD_CS, SPI, 16000000);
    if (s_cardOk && !SD.exists(CARD_DIR)) SD.mkdir(CARD_DIR);
    if (s_cardOk) {
        File d = SD.open(CARD_DIR);
        if (!d) s_cardOk = false;
        else d.close();
    }
    Serial.printf("[sd] ok=%d\n", (int)s_cardOk);
    // 开机就把目录扫进内存，否则列表永远是空的（之前就是这样：文件在卡里，界面却说 0 条）
    if (s_cardOk) cardScan();
}

bool cardReady() {
    if (!s_cardTried) cardBegin();
    return s_cardOk;
}

int cardCount() { return s_cardN; }

bool cardName(int idx, char* out, size_t n) {
    if (idx < 0 || idx >= s_cardN) return false;
    snprintf(out, n, "%s", s_card[idx].file);
    return true;
}

bool cardLabel(int idx, char* out, size_t n) {
    if (idx < 0 || idx >= s_cardN) return false;
    snprintf(out, n, "%s", s_card[idx].label[0] ? s_card[idx].label : s_card[idx].file);
    return true;
}

bool cardCode(int idx, char* out, size_t n) {
    if (idx < 0 || idx >= s_cardN) return false;
    snprintf(out, n, "%s", s_card[idx].code);
    return true;
}

uint8_t cardBand(int idx) {
    if (idx < 0 || idx >= s_cardN) return BAND_433;
    return s_card[idx].band;
}

// 只读文件头几行：B= / T= / NM=。读到 D=/LV= 就停，别把几 KB 的波形读进来。
static void readHeader(const char* path, CardEnt& e) {
    File f = SD.open(path, FILE_READ);
    if (!f) return;
    for (uint8_t guard = 0; f.available() && guard < 14; guard++) {
        String ln = f.readStringUntil('\n');
        ln.trim();
        if (ln.startsWith("B=")) e.band = parseBandField(ln.c_str() + 2);
        else if (ln.startsWith("T=")) snprintf(e.code, sizeof(e.code), "%s", ln.c_str() + 2);
        else if (ln.startsWith("NM=")) snprintf(e.label, sizeof(e.label), "%s", ln.c_str() + 3);
        else if (ln.startsWith("D=") || ln.startsWith("LV=")) break;
    }
    f.close();
}

// 读目录里的 .cap，按文件名排序
static void cardScan() {
    s_cardN = 0;
    if (!cardReady()) return;
    File d = SD.open(CARD_DIR);
    if (!d) return;
    File f;
    while ((f = d.openNextFile()) && s_cardN < 32) {
        const char* nm = f.name();
        if (nm && strstr(nm, ".cap")) {
            const char* base = strrchr(nm, '/');
            const char* bs = strrchr(nm, '\\');
            if (bs && (!base || bs > base)) base = bs;
            CardEnt& e = s_card[s_cardN];
            e = CardEnt{};
            snprintf(e.file, sizeof(e.file), "%s", base ? base + 1 : nm);
            // 默认显示名 = 去掉 .cap 的文件名（315_7E2B48 这种，一眼看得出频段和码值）
            snprintf(e.label, sizeof(e.label), "%s", e.file);
            char* dot = strrchr(e.label, '.');
            if (dot && !strcmp(dot, ".cap")) *dot = 0;
            s_cardN++;
        }
        f.close();
    }
    d.close();
    for (int i = 0; i < s_cardN; i++) {
        char path[80];
        snprintf(path, sizeof(path), "%s/%s", CARD_DIR, s_card[i].file);
        readHeader(path, s_card[i]);
    }
    for (int i = 1; i < s_cardN; i++) {          // 插入排序（整条记录一起搬）
        CardEnt k = s_card[i];
        int j = i - 1;
        while (j >= 0 && strcmp(s_card[j].file, k.file) > 0) {
            s_card[j + 1] = s_card[j];
            j--;
        }
        s_card[j + 1] = k;
    }
}

// 改名只改文件里的 NM= 行，不动文件名，原因有两个：
//   1) FAT 长文件名对中文/空格/特殊字符不友好，写进去容易变乱码；
//   2) 文件名里带着频段和码值，改了会破坏「同一个码只存一份」的去重。
// 实现：先写 _n.tmp，写完再删原文件、改名覆盖 —— 中途断电最多丢一次改名，不会丢存档。
bool cardRename(int idx, const char* label) {
    if (idx < 0 || idx >= s_cardN || !label) return false;

    char lb[24];
    size_t k = 0;
    for (const char* p = label; *p && k < sizeof(lb) - 1; p++) {
        unsigned char u = (unsigned char)*p;
        if (u < 0x20 || u == 0x7f) continue;      // 控制字符丢掉
        lb[k++] = (char)u;
    }
    lb[k] = 0;
    while (k && lb[k - 1] == ' ') lb[--k] = 0;

    char path[80], tmp[80];
    snprintf(path, sizeof(path), "%s/%s", CARD_DIR, s_card[idx].file);
    snprintf(tmp, sizeof(tmp), "%s/_n.tmp", CARD_DIR);

    File in = SD.open(path, FILE_READ);
    if (!in) return false;
    File out = SD.open(tmp, FILE_WRITE);
    if (!out) { in.close(); return false; }

    if (k) out.printf("NM=%s\n", lb);            // 空名字 = 清掉自定义名，回落到文件名
    while (in.available()) {
        String ln = in.readStringUntil('\n');
        if (ln.startsWith("NM=")) continue;      // 旧的 NM= 行不要了
        out.print(ln);
        out.print('\n');
    }
    in.close();
    out.flush();
    const size_t sz = out.size();
    out.close();

    if (sz < 8) { SD.remove(tmp); return false; }   // 写坏了就当失败，别覆盖原文件
    SD.remove(path);
    if (!SD.rename(tmp, path)) return false;
    cardScan();
    return true;
}

bool cardSave() {
    if (!cardReady()) return false;
    if (s_data.n < 6) return false;

    // 名字：频段_码值.cap，便于肉眼辨认
    char path[64];
    const char* tag = s_dec.ok ? s_dec.text : "RAW";
    if (s_dec.ok) {
        // 解出码的：同一个码只保留一份（重复采同一个遥控不该刷出一堆 _2 _3）
        snprintf(path, sizeof(path), "%s/%s_%s.cap", CARD_DIR, CapCC1101::bandName((CapBand)s_data.band), tag);
    } else {
        // 原始波形：内容各不相同，按序号往后排，别互相覆盖
        for (int k = 0; k < 100; k++) {
            if (k == 0) snprintf(path, sizeof(path), "%s/%s_RAW.cap", CARD_DIR, CapCC1101::bandName((CapBand)s_data.band));
            else snprintf(path, sizeof(path), "%s/%s_RAW_%d.cap", CARD_DIR, CapCC1101::bandName((CapBand)s_data.band), k + 1);
            if (!SD.exists(path)) break;
        }
    }

    // 重存同一个码时，把用户起过的名字带过来，别一手冲掉
    char keepLabel[24] = "";
    if (SD.exists(path)) {
        File old = SD.open(path, FILE_READ);
        if (old) {
            for (uint8_t guard = 0; old.available() && guard < 14; guard++) {
                String ln = old.readStringUntil('\n');
                ln.trim();
                if (ln.startsWith("NM=")) { snprintf(keepLabel, sizeof(keepLabel), "%s", ln.c_str() + 3); break; }
                if (ln.startsWith("D=")) break;
            }
            old.close();
        }
    }

    File f = SD.open(path, FILE_WRITE);
    if (!f) return false;
    // 存频段序号（0..3）。以前写的是 "433" 这种名字，cardLoad 里 atoi 得到 433
    // 再塞进 uint8_t 变成 177，载入后频段就丢了（芯片条不亮、频率算成默认值）。
    f.printf("B=%u\n", (unsigned)s_data.band);
    if (keepLabel[0]) f.printf("NM=%s\n", keepLabel);
    f.printf("T=%s\n", s_dec.ok ? s_dec.text : "--");
    f.printf("K=%s\n", s_dec.kind);
    f.printf("N=%u\n", s_data.n);
    // 解码结果一并存下来：老存档的波形里可能夹着噪声，重新解算不保证能复现，
    // 但「当时解出的是什么」必须留得住（界面回显 + 重放依据）。
    f.printf("U=%u\n", s_dec.base_us);
    f.printf("W=%u\n", s_dec.bits);
    f.printf("R=%u\n", s_dec.repeats);
    f.printf("L0=%u\n", s_data.lvl[0]);
    f.print("D=");
    for (uint16_t i = 0; i < s_data.n; i++) {
        if (i) f.print(',');
        f.print(s_data.dur[i]);
    }
    f.print("\n");
    // 电平序列必须原样存。harvest() 会把 <24µs 的毛刺合并掉，合并点前后会出现
    // 两个同电平段，lvl 就不严格交替了。以前只存 L0、载入时按 l0^(i&1) 硬造交替，
    // 一旦原波形有合并点，之后整段电平就反了——解码只看脉宽发现不了，
    // 但发到空中载波开关是反的，目标设备必然没反应（"采完能重放、载入后不能"）。
    f.print("LV=");
    for (uint16_t i = 0; i < s_data.n; i++) f.print(s_data.lvl[i] ? '1' : '0');
    f.print("\n");
    f.flush();
    const size_t written = f.size();
    f.close();
    // 之前出现过「刚存完能列出来、重刷/断电后文件没了」：close() 之后 FAT 目录项
    // 还在缓存里。落盘确认一次大小，太小就当失败，别骗用户说存好了。
    if (written < 24 || !SD.exists(path)) {
        SD.remove(path);
        return false;
    }
    cardScan();
    return true;
}

void cardRefresh() { cardScan(); }

// 兼容两种 B= 字段：新的序号（0..3）和老存档里的 "433" 这类名字
static uint8_t parseBandField(const char* v) {
    if (!v) return BAND_433;
    if (v[0] >= '0' && v[0] <= '9') {
        int n = atoi(v);
        if (n >= 0 && n < (int)BAND_COUNT) return (uint8_t)n;     // 序号
        if (!strncmp(v, "315", 3)) return BAND_315;               // 老格式
        if (!strncmp(v, "433", 3)) return BAND_433;
        if (!strncmp(v, "868", 3)) return BAND_868;
        if (!strncmp(v, "915", 3)) return BAND_915;
    }
    return BAND_433;
}

bool cardLoad(int idx) {
    cardScan();
    if (idx < 0 || idx >= s_cardN) return false;
    char path[80];
    snprintf(path, sizeof(path), "%s/%s", CARD_DIR, s_card[idx].file);
    File f = SD.open(path, FILE_READ);
    if (!f) return false;

    uint16_t n = 0;
    uint8_t  l0 = 1;
    uint8_t  b = BAND_433;
    uint16_t baseUs = 0, bits = 0, reps = 0;
    char savedText[16] = {0};
    char savedKind[12] = {0};

    // 逐字符流式解析。原来用 readBytesUntil 读整行、行缓冲只有 1600B，
    // 而 D= 那一行有 1400 段 × 最多 5 位 + 逗号 ≈ 8KB，会被截断：
    // 只有前几百段进得来，剩下的留着 0（min=0），载入后解码必然失败。
    // 现在 D= 之后的数字直接边读边解析，不依赖整行缓冲，也不再限制行长。
    char     hdr[24];
    int      hl = 0;
    bool     inData = false;
    bool     inLvl = false;
    uint16_t lvN = 0;
    uint16_t i = 0;
    uint32_t acc = 0;
    bool     haveAcc = false;

    auto pushVal = [&]() {
        if (i < CAP_MAX_SEG && haveAcc) {
            s_data.dur[i] = (uint16_t)(acc > 65535 ? 65535 : acc);
            i++;
        }
        acc = 0;
        haveAcc = false;
    };

    while (f.available()) {
        int ci = f.read();
        if (ci < 0) break;
        const char ch = (char)ci;

        if (inLvl) {
            if (ch == '0' || ch == '1') {
                if (lvN < CAP_MAX_SEG) s_data.lvl[lvN++] = (uint8_t)(ch == '1');
            } else if (ch == '\n') {
                inLvl = false;
            }
            continue;
        }

        if (inData) {
            if (ch >= '0' && ch <= '9') {
                acc = acc * 10 + (uint32_t)(ch - '0');
                haveAcc = true;
            } else if (ch == ',') {
                pushVal();
            } else if (ch == '\n' || ch == '\r') {
                pushVal();
                inData = false;
            }
            continue;
        }

        if (ch == '\r') continue;
        if (ch == '\n') {
            hdr[hl] = 0;
            if (hdr[0] == 'B' && hdr[1] == '=') b = parseBandField(hdr + 2);
            else if (hdr[0] == 'N' && hdr[1] == '=') n = (uint16_t)atoi(hdr + 2);
            else if (hdr[0] == 'L' && hdr[1] == '0' && hdr[2] == '=') l0 = (uint8_t)atoi(hdr + 3);
            else if (hdr[0] == 'U' && hdr[1] == '=') baseUs = (uint16_t)atoi(hdr + 2);
            else if (hdr[0] == 'W' && hdr[1] == '=') bits = (uint16_t)atoi(hdr + 2);
            else if (hdr[0] == 'R' && hdr[1] == '=') reps = (uint16_t)atoi(hdr + 2);
            else if (hdr[0] == 'T' && hdr[1] == '=') {
                strncpy(savedText, hdr + 2, sizeof(savedText) - 1);
            } else if (hdr[0] == 'K' && hdr[1] == '=') {
                strncpy(savedKind, hdr + 2, sizeof(savedKind) - 1);
            }
            hl = 0;
            continue;
        }
        if (hl < 2) {
            hdr[hl++] = ch;
            if (hl == 2 && hdr[0] == 'D' && hdr[1] == '=') {
                inData = true;
                i = 0;
                acc = 0;
                haveAcc = false;
                hl = 0;
            } else if (hl == 2 && hdr[0] == 'L' && hdr[1] == 'V') {
                inLvl = true;
                lvN = 0;
                hl = 0;
            }
            continue;
        }
        if (hl < (int)sizeof(hdr) - 1) hdr[hl++] = ch;
    }
    f.close();

    // 老存档被截断过：N= 说 1400 段，实际只解析出几百段，以实际解析到的为准
    if (n == 0 || i < n) n = i;
    if (n < 6 || n > CAP_MAX_SEG) return false;

    s_data.n = n;
    s_data.band = b;

    // 老存档没有 LV= 行，只能按「首电平 + 交替」推；新存档用真实的电平序列
    for (uint16_t k = lvN; k < n; k++) s_data.lvl[k] = (uint8_t)(l0 ^ (k & 1));

    if (!analyzeSearch()) {
        // 波形本身可能混着噪声，重新解算不保证重现；用存档时记下的结果回填，
        // 至少界面能显示码值、重放也仍然按原始波形走。
        if (savedText[0] && savedText[0] != '-') {
            strncpy(s_dec.text, savedText, sizeof(s_dec.text) - 1);
            s_dec.text[sizeof(s_dec.text) - 1] = 0;
            if (savedKind[0]) strncpy(s_dec.kind, savedKind, sizeof(s_dec.kind) - 1);
            // 老存档没有 U=/W=/R= 字段，别把算出来的 T 覆盖成 0
            if (baseUs) s_dec.base_us = baseUs;
            if (bits) s_dec.bits = (uint8_t)(bits > 255 ? 255 : bits);
            if (reps) s_dec.repeats = (uint8_t)(reps > 255 ? 255 : reps);
            s_dec.ok = true;
        }
    }
    return true;
}

bool cardDelete(int idx) {
    cardScan();
    if (idx < 0 || idx >= s_cardN) return false;
    char path[80];
    snprintf(path, sizeof(path), "%s/%s", CARD_DIR, s_card[idx].file);
    bool ok = SD.remove(path);
    cardScan();
    return ok;
}

}  // namespace capture
