// 轮询式键盘读取器
//
// 官方 M5Cardputer 库的键盘实现有两个坑：
//   1. 它依赖 TCA8418 的 INT 引脚（GPIO11）中断，中断一旦没触发（引脚被复位、
//      ISR 被顶掉、芯片掉电重启），库里的 _isr_flag 永远是 false，键盘就彻底
//      没反应了，但主循环、串口、屏幕全都正常 —— 表现就是"假死"。
//   2. 它只在"按下/抬起"时改 _key_list，抬起事件如果在 FIFO 里被挤掉（打字快、
//      主循环卡顿、FIFO 溢出），那个键就永远留在列表里当幽灵键，
//      isChange() 靠 size 变化判断，之后就可能一直判不到变化。
//
// 这里换成主动轮询：不看 INT 引脚，直接读 INT_STAT + FIFO，一次把事件排空；
// 另外静默一段时间后把残留的键清掉，幽灵键不会再累积。
#pragma once

#include <M5Cardputer.h>
#include <utility/Adafruit_TCA8418/Adafruit_TCA8418.h>

struct KbDiag {
    bool     ok;
    uint8_t  intstat;
    uint8_t  ec;
    uint8_t  ev;
    int      pin;
    uint32_t events;
    uint32_t cleared;
    uint32_t reinit;
};

class PollKeyboardReader : public KeyboardReader {
public:
    void begin() override;
    void update() override;

    KbDiag diag() const;

private:
    bool    initChip();
    void    feed(uint8_t ev);

    Adafruit_TCA8418 kp;
    bool     _ok          = false;
    uint8_t  _intstat     = 0xFF;
    uint8_t  _ec          = 0xFF;
    uint8_t  _ev          = 0;
    uint32_t _events      = 0;
    uint32_t _cleared     = 0;
    uint32_t _reinit      = 0;
    uint32_t _lastEventMs = 0;
    uint32_t _lastInitMs  = 0;
    uint32_t _lastCheckMs = 0;
};
