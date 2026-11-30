// Sub-GHz 采集 / 解码 / 重放
//
// 采集：GDO0 边沿中断 + micros()，逐段记录「电平 + 持续时间」
// 解码：把时长归一化到基准 T，按 (短,长)/(长,短) 解 PWM，再拼成 24bit 或 12 位三态
// 重放：ESP32-S3 的 RMT 外设输出波形，比 bit-bang 精确得多（抖动 <1µs）
#pragma once
#include "cc1101_cap.h"

constexpr uint16_t CAP_MAX_SEG = 1400;
constexpr uint16_t CAP_DUR_CLAMP = 30000;   // RMT 单段上限 32767 ticks，留余量

struct CaptureData {
    uint16_t n = 0;
    uint16_t dur[CAP_MAX_SEG];   // 微秒
    uint8_t  lvl[CAP_MAX_SEG];   // 该段电平 1=高 0=低
    uint8_t  band = BAND_433;
};

struct Decoded {
    bool ok = false;
    bool tri = false;            // 含三态浮动位（PT2262 类）
    uint8_t bits = 0;            // ok 时有意义的位数
    uint32_t value = 0;
    uint16_t base_us = 0;        // 基准单位时长
    uint8_t repeats = 0;         // 同一帧在缓冲里重复了几次
    char text[16] = "--";
    char kind[12] = "raw";
};

namespace capture {

void begin(CapCC1101* drv);

// mhzOverride > 0 时，进入接收后把频率改到这个点（用来监听谐波等非标准频点）
void arm(float mhzOverride = 0.0f);
void disarm();
bool armed();
uint16_t liveEdges();
uint32_t rawEdges();     // 含被噪声门限丢弃的边沿总数
uint32_t armedMs();      // 本次监听已持续毫秒
bool bufferFull();

const CaptureData& data();
const Decoded& decoded();
bool hasData();
uint16_t minUs();
uint16_t maxUs();
uint32_t totalUs();

void clear();
void analyze();
uint16_t disarmCount();   // 诊断用

bool replay(bool allowTx);
const char* replayHint();

bool save();
bool load();

// 边采边解：信号安静 >=1.5ms 时把当前缓冲解一遍，解出帧就返回 true，
// 主循环据此立刻收工——不用等缓冲区被环境噪声填满。
bool sniffDecode();
void compactBuffer();                    // 缓冲满时丢掉最老的一段，继续监听

// 解出帧后收工用：只停中断，不重新 harvest/analyze。
// 否则这期间又进来的噪声会把刚解出的结果覆盖掉，表现成"明明解出来了却提示没信号"。
void disarmKeep();

// 只保留真正解出来的那几帧（去掉前后的环境噪声），成功返回 true。
// 采集/载入解出码时自动调用；老存档载入后也能靠它得到干净的波形。
bool trim();

// ── SD 卡代码库（/caplab/*.cap，纯文本，可直接用记事本看）──
bool cardReady();                        // SD 是否挂上
void cardBegin();                        // 尝试挂载（失败不致命，功能降级）
void cardRefresh();                      // 重新扫描目录（外部改了文件后调用）
int  cardCount();
bool cardName(int idx, char* out, size_t n);   // 取第 idx 个文件名（短名）
// 显示名：文件里有 NM= 就用它（用户改的），否则用去掉 .cap 的文件名
bool cardLabel(int idx, char* out, size_t n);
bool cardCode(int idx, char* out, size_t n);   // 该存档解出的码值
uint8_t cardBand(int idx);
bool cardRename(int idx, const char* label);   // 改名只改文件里的 NM= 行，不动文件名
bool cardSave();                         // 保存当前采集，返回是否成功
bool cardLoad(int idx);
bool cardDelete(int idx);

void selfTest();   // 合成一帧 EV1527 波形过一遍解码器，结果打到串口
void demoFill();   // 把合成波形留在缓冲区里，用于检查有数据时的界面
void loopbackTest();  // 硬件自环：RMT 发波形 -> GDO0 -> 中断采回 -> 解码

// 诊断用：只挂中断采样 ms 毫秒，不动射频状态（调用前自己把芯片调到想测的状态）。
// 返回全部边沿数、合格段数(>=90us)以及合格段的最短/最长时长。
void diagSample(uint32_t ms, uint32_t* raw, uint16_t* valid, uint16_t* minD, uint16_t* maxD);

}  // namespace capture
