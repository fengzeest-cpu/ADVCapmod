#include "kbpoll.h"

// TCA8418 关键寄存器
#define REG_INT_STAT    0x02   // bit0 = K_INT（有按键事件）
#define REG_KEY_EVENT_A 0x04   // 先进先出的事件，读一次弹一个
#define REG_KP_GPIO1    0x1D   // 键盘矩阵使能（7 行 = 0x7F）

bool PollKeyboardReader::initChip() {
    if (!kp.begin()) return false;
    kp.matrix(7, 8);
    kp.flush();
    kp.enableInterrupts();
    _lastEventMs = millis();
    return true;
}

void PollKeyboardReader::begin() {
    _ok = initChip();
    _lastInitMs = millis();
    _key_list.clear();
}

void PollKeyboardReader::feed(uint8_t ev) {
    // 事件编码：bit7=1 按下，bit7=0 抬起；低 7 位 = 行*10+列+1（1..80）
    // 依据 TI 数据手册与 Linux tca8418_keypad.c：
    //   state = reg & 0x80; input_report_key(..., state) —— bit7 置位即"按下"。
    //   （Adafruit 那份头文件里的注释写反了，别被它带偏。）
    //   0x5B 及以上是 GPIO 事件，键盘用不到，直接丢
    const bool press = (ev & 0x80) != 0;
    const uint8_t v = (uint8_t)(ev & 0x7F);
    if (v == 0 || v > 0x50) return;

    const uint8_t krow = (uint8_t)((v - 1) / 10);
    const uint8_t kcol = (uint8_t)((v - 1) % 10);
    // 与官方实现的 remap 保持一致，保证键盘字符表对得上
    Point2D_t p;
    p.x = (int)(krow * 2 + (kcol > 3 ? 1 : 0));
    p.y = (int)((kcol + 4) % 4);

    if (press) {
        bool has = false;
        for (const auto& q : _key_list) {
            if (q == p) { has = true; break; }
        }
        if (!has) _key_list.push_back(p);
    } else {
        for (size_t i = 0; i < _key_list.size(); i++) {
            if (_key_list[i] == p) {
                _key_list.erase(_key_list.begin() + i);
                break;
            }
        }
    }
}

void PollKeyboardReader::update() {
    if (!_ok) {
        // 芯片离线（掉电/总线异常）：每秒重试一次，恢复后键盘自己就活了
        if (millis() - _lastInitMs > 1000) {
            _lastInitMs = millis();
            _ok = initChip();
            if (_ok) _key_list.clear();
        }
        return;
    }

    const uint8_t is = kp.readRegister8(REG_INT_STAT);
    _intstat = is;
    if (is == 0xFF) {                  // I2C 没应答
        _ok = false;
        _lastInitMs = millis();
        _key_list.clear();
        return;
    }

    // 每秒查一次"键盘矩阵还开着吗"。TCA8418 掉电/复位后寄存器会回到默认值
    // （矩阵关闭），此时它再也不会产生按键事件 —— 官方库就是这样一声不响地
    // 变成"键盘假死"，只有重启才好。这里发现配置丢了就直接重配。
    if (millis() - _lastCheckMs > 1000) {
        _lastCheckMs = millis();
        if (kp.readRegister8(REG_KP_GPIO1) != 0x7F) {
            if (initChip()) {
                _reinit++;
                _key_list.clear();
                return;
            }
        }
    }

    if (is & 0x01) {
        // 一次把 FIFO 排空：主循环卡顿（比如采集/重放）时不丢事件，
        // 抬起事件丢了就会变成永远按住的"幽灵键"
        for (uint8_t i = 0; i < 12; i++) {
            const uint8_t ev = kp.readRegister8(REG_KEY_EVENT_A);
            if (ev == 0 || ev == 0xFF) break;
            _ev = ev;
            _events++;
            feed(ev);
            if ((kp.readRegister8(REG_INT_STAT) & 0x01) == 0) break;
        }
        kp.writeRegister8(REG_INT_STAT, 0x01);   // 写 1 清 K_INT
        _lastEventMs = millis();
        return;
    }

    // 没有待处理事件却还挂着按下的键：说明抬起事件丢了，清掉。
    // 真按住不放时也会被清，但我们只在按下沿触发一次，没有连发，所以无害。
    if (!_key_list.empty() && millis() - _lastEventMs > 1200) {
        _key_list.clear();
        _cleared++;
    }
}

KbDiag PollKeyboardReader::diag() const {
    KbDiag d;
    d.ok      = _ok;
    d.intstat = _intstat;
    d.ec      = _ec;
    d.ev      = _ev;
    d.pin     = digitalRead(11);
    d.events  = _events;
    d.cleared = _cleared;
    d.reinit  = _reinit;
    return d;
}
