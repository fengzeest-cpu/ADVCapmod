// 全局布局与配色（240x135 横屏仪表盘风格）
#pragma once
#include <stdint.h>

namespace cfg {

// 出包前改这里：菜单页、boot 日志、INFO 页共用同一个版本号
constexpr const char* FW_VERSION = "1.0.0";

constexpr int W = 240;
constexpr int H = 135;

constexpr int STATUS_H = 16;   // 顶部状态条
constexpr int BODY_Y   = 18;   // 内容区起点
constexpr int HINT_Y   = 118;  // 底部提示条
constexpr int HINT_H   = 17;

constexpr int BODY_H = HINT_Y - BODY_Y;

// RGB888 -> RGB565
constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3));
}

// 橙色系（方案 A）：强调色橙 + 中性暖灰底，语义色（DANGER/OK）保持不变
constexpr uint16_t BG       = rgb(16, 14, 13);     // 暖灰深底（去蓝味）
constexpr uint16_t SURFACE  = rgb(30, 25, 21);     // 卡片
constexpr uint16_t SURFACE2 = rgb(46, 37, 30);     // 选中/次级卡片
constexpr uint16_t LINE     = rgb(64, 51, 40);     // 分隔线
constexpr uint16_t TEXT     = rgb(245, 238, 230);  // 暖白
constexpr uint16_t MUTED    = rgb(176, 162, 148);  // 暖灰
constexpr uint16_t DIM      = rgb(112, 99, 88);    // 暖暗灰
constexpr uint16_t ACCENT   = rgb(255, 149, 42);   // 橙主色
constexpr uint16_t BLUE     = rgb(255, 183, 77);   // 琥珀（次级色）
constexpr uint16_t WARN     = rgb(255, 180, 84);   // 语义色：警告
constexpr uint16_t DANGER   = rgb(255, 92, 92);    // 语义色：危险（不变）
constexpr uint16_t OK       = rgb(82, 210, 115);   // 语义色：成功（不变）
constexpr uint16_t INK      = rgb(13, 9, 6);       // 反白文字（暖深色）

}  // namespace cfg
