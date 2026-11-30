# ADVCapmod — Sub-GHz & NFC 实验固件（Cardputer ADV）

> **本项目的来历**：ADVCapmod 是在 [CapLab](https://github.com/shlxz/CapLab)（原作者 shlxz）的基础上做的二次开发，底层框架来自 CapLab，在此明确致谢。但现有功能并非原样照搬：**Sub-GHz 部分原实现存在多处错误，经逐项修正与完善后才达到可用状态；NFC 读卡识别也做了强化**。此外还新增了 MIFARE 密钥提取、NDEF 写卡、CPU 卡读取，并对 NDEF 写卡做了一整套可靠性修复。

[中文详细开发文档](firmware/README.md) ｜ [固件下载](dist/) ｜ [发布说明](release/README.md)

适用于 **M5Stack Cardputer ADV** + **Cap CC1101 & NFC (U219)** 扩展帽的自定义固件：Sub-GHz 遥控采集/重放 + NFC 读写/克隆/模拟，中英双语界面。

## 功能

### 基础能力（源自 CapLab，经本项目修正 / 强化）

- **Sub-GHz 采集与重放** — 315 / 433 / 868 / 915 MHz，原始边沿采集，PWM（EV1527 类）解码，RMT 精确重放，32 通道 RSSI 频谱扫描。原实现存在多处错误，本项目逐项修正、完善后才达到可用状态。
- **NFC 读卡 / 克隆 / 模拟** — NFC-A（ISO14443A），NDEF 提取，Type 2 卡（NTAG213/215/216、Ultralight）整卡 dump 克隆到 8 槽卡库（NVS 持久化）。卡模拟用**真实 UID** 重放克隆卡，已用手机读 NDEF URL 验证。本项目强化了读卡识别（卡型 / 协议判定）。
- **常开采集模式** — 卡贴近读卡区自动收录，一次握手一次读取（`clonePoll()`），无超时、无误报"无卡"。
- **MIFARE Classic 读侧** — 探测 1K/4K，用内置 2511 条字典 + 可选 SD 卡 `/caplab/mfkeys.txt` 恢复密钥，整卡读取，归档为 `.mfc` + `.mfd` 对（存 `/caplab/mfc/`）。dump 与 `mfoc` / `nfc-tools` 字节级一致。
- **中英双语界面** — 任意界面按 `G` 切换，NVS 保存。全部界面文案集中在 `i18n.h` 的 X-macro 表。
- **安全诊断** — 自检合成一帧再解码，不碰射频状态；发射默认锁定，须在信息屏按 `T` 解锁。

### ADVCapmod 新增

- **MIFARE 密钥提取（K / 菜单"密钥提取"）** — 让设备模拟成一张卡去贴读卡器，采集 `{nt, nr_enc, ar_enc}` 密文对，用 Flipper 官方 mfkey32 位切片求解器（移植在 `firmware/src/mfk/`，GPL 实现）在设备上直接算出 MIFARE Classic 密钥，等价 Flipper 的 "Extract MF Keys"。峰值 RAM 约 88 KB，内存紧张时自动降级。提取到的密钥会注入 NFC 引擎，配合读卡页读真卡 → 存档 → 写空白卡。
- **NDEF 写卡（菜单"NDEF 写卡"）** — 直接往 NTAG213/215/216 写 NDEF，8 种内容类型：自动 / 网址 / 文本 / WiFi / 电话 / 邮件 / 短信 / 名片；双字段类型（WiFi、邮件、短信、名片）用英文逗号分隔，编辑框内 `TAB` 切字段。网址 / `tel:` / `mailto:` / `sms:` 自动用 URI 记录，其余用文本记录。
- **CPU 卡读取** — ISO14443-4 + APDU，读取未认证通道本就会广播的公开字段：PPSE 应用列表、GPO / READ RECORD 里的 Track2 掩码与有效期、GET DATA 的电子现金余额。和手机 NFC 查询 App 同一原理，拿不到密钥、做不了交易；不支持二代身份证（ISO14443B + 国密 SM1，民间设备读不出）。

### MIFARE Classic 完整模拟（已实现，⚠️ 尚未经真实读卡器实测）

- **能力**：3-pass Crypto1 认证（Key A/B）+ READ/WRITE 块状态机，扇区数据与密钥取自 MFC 存档（`.mfc` + `.mfd`）。认证后按访问控制位响应，数据帧带加密 parity；WRITE 写内存镜像、不改动原存档，错误密钥直接拒绝。Crypto1 复用 M5Unit-NFC 库自带实现。
- **入口**：MFC 页读卡/破密钥后按 `E`；或模拟页按 `L` 开卡库、选中 Classic 存档后按 `F`（`ENTER` 仍是 UID 壳模拟）。串口 `mfc emu on/off` 启停，`mfc emu` 看认证/读/写/失败计数，`[MFULL]` 前缀有逐帧日志。
- **已验证**：
  - 卡侧 Crypto1 端到端数学验证 `ALL PASS`（ar 验签、at 应答、READ 加解密、错误密钥拒绝）；
  - 存档数据源与实体卡 **56 块逐字节一致**，8 块双方都缺（扇区 4/8 密钥未破出），0 处不一致；
  - 手机读到正确 UID / ATQA `0004` / SAK `08`，卡片类型识别正确；
  - 反复启停无 `emulation begin failed`。
- **未验证 / 风险**：**没有外部读卡器对模拟卡做扇区认证实测**（手机 MCT 连实体卡都只能读到 UID，无法当验证工具）。以下三点只有实机才能确认：加密 parity 帧的逐 bit 时序、ST25R3916 错误钩子对 4 字节短帧的 FIFO 行为、7 字节 UID 取前 4 字节作 CUID 是否与真卡一致。**在拿到能认证 Classic 的读卡器（第二台 Cardputer / Proxmark3）之前，请把它当实验性功能，不要依赖它过门禁。**

> **UID 级壳模拟（已验证可用）**：模拟页卡库选中存档按 `ENTER`，用存档 UID 伪装成 Classic 1K（ATQA `0x0004` / SAK `0x08`）。只校验 UID 的门禁用这个就够；需要读扇区数据的场景才用上面的完整模拟。

## 硬件需求

- M5Stack Cardputer ADV
- Cap CC1101 & NFC (U219) 扩展帽，插 EXT 口

## 安装

| 方式 | 文件（`dist/`） | 步骤 |
|---|---|---|
| M5Launcher / SD 卡 | `ADVCapmod-1.0.0-app.bin` | 拷到 FAT32 SD 卡 → M5Launcher → `SD` → 选择 → `Install` |
| esptool（只写 app 槽） | 同上 | `esptool.py --chip esp32s3 -p COM7 write_flash <caplab槽地址> <app.bin>` |
| 整片烧录（全新机） | `ADVCapmod-1.0.0-full.bin` | 合并镜像：bootloader + 分区表 + otadata + app，写 `0x0` |

> 烧录地址按设备当前分区表里的 `caplab` 分区 offset 取，不要写死——分区布局会变。本机实测为 `0x620000`（460800 波特率）。带 M5Launcher 的机器**不要**整片烧 `full.bin`，会冲掉 Launcher。

## 按键

`G` 中英 ｜ `H` 帮助 ｜ `ENTER` 确认/主操作 ｜ `SPACE` 开始/停止 ｜ `;` `.` 上下选/帮助翻页 ｜ `ESC` 返回 ｜ `DEL` 删除/退格 ｜ `1-8` 菜单直选 ｜ `K` 密钥提取 ｜ `E` 完整模拟（MFC 页）｜ `F` 从存档启动完整模拟（卡库）

## 从源码编译

```bash
cd firmware
python -m platformio run            # 烧录：python -m platformio run -t upload
```

Arduino 框架 + M5GFX/M5Unified，不用 RadioLib（包模式驱动拿不到原始解调波形）。需要 PlatformIO；工程把 build 目录指到 `%TEMP%/caplab-pio-build`，绕开 Windows 非 ASCII 路径下的链接器问题。

## 目录结构

```
firmware/  固件源码（PlatformIO），另有中文开发笔记 firmware/README.md
dist/      当前固件：app（Launcher 用）+ full（整片烧录用）+ SHA256SUMS
release/   1.5.1 历史发布包与上架素材（WebBurner / M5Burner）
```

## 许可与免责

原 CapLab 为 MIT（见 [LICENSE](LICENSE)）；新增的 mfkey32 求解器移植自 Flipper Zero，为 GPL 实现，相关声明见 `firmware/src/mfk/`。

仅限**自有**卡片/遥控、授权测试使用。重放 sub-GHz 信号在部分地区受管制，装好天线、只在允许的场合发射。
