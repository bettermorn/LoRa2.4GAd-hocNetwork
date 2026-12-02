# 无线节点固件 v3.1 实现说明

## 目录

- `src/lora_wireless_node.ino` 主程序
- `src/node_config.h` 引脚、EEPROM 布局、运行时结构
- `src/node_page.h` BLE 配置网页
- `../12-公共固件库/lib/LoraCommon/src/` 公共库：`lora_proto`（帧/CRC/E28 参数）、`lora_e28.h`（模块驱动）、`lora_ble.h`（BLE 配置服务）
- `../12-公共固件库/test/test_proto.cpp` 主机单元测试（61 项）
- 同目录 `*_v3_1.*` 为方案原稿，保留但不参与编译

## 编译与测试

```bash
# 主机单测（无需硬件）
cd ../12-公共固件库/test && g++ -std=c++17 -Wall -Wextra -o test_proto test_proto.cpp && ./test_proto
# 固件编译（需能下载 PlatformIO 的 espressif32 平台与 Arduino 框架）
pio run -e node
```

## 相对方案原稿的修正

| 项 | 原稿 | 实现 | 依据 |
|----|------|------|------|
| E28 传输模式 | M0/M1/M2 全拉低 | M2=1, M1=0, M0=0 | 手册 §6：M2=0 为低功耗 |
| 模块串口波特率 | SPED 设 9600，MCU 用 115200 | 全网统一 9600 | 手册 §7.5 SPED |
| UART3 | `HardwareSerial(3)` | TTL 配置口复用 UART0 | ESP32 仅 3 个 UART |
| 时间字段 | uint16_t，心跳 ≥70s 溢出 | uint32_t | 溢出分析 |
| 到期判断 | `millis() > end` | 差值比较 `time_reached` | 49.7 天回绕 |
| 运行配置存储 | 单份 + 异或校验 | A/B 双份 + 版本号 + CRC16，SN 独立区 | 掉电安全 |
| 配置写入 | E2 开窗后写，信道不回读 | 配置模式 C0 写入 + C1 回读比对 | 写后必须回读 |
| BLE 回调 | 回调内直接复位/重启 | 回调只入队，主循环执行 | 避免竞态 |
| 失联心跳 | 同时超时同时发射 | 按 SN 加 0~3s 抖动 | 避免惊群 |
| 拨码 | GPIO35/36/39 用内部上拉 | 需外部 10k 上拉 | 这三脚无内部上拉 |
| LED/Reset 脚 | 用 Strapping 脚 | 避开 GPIO0/2/5/12/15 的启动敏感用途（Reset 键用 GPIO15 需硬件确认上电电平） | ESP32 数据手册 |

## 验证状态

- 已完成：公共库主机单测 61 项通过；节点主程序用主机桩头做语法/类型检查，开启 `-Wall -Wextra -Wshadow -Wconversion` 无警告。
- 未完成：**真机交叉编译**。当前网络下 Arduino 框架包下载速度仅十几 KB/s，未能完成，因此链接、分区大小、NimBLE 实际 API 版本兼容性均未验证。主机桩头只证明接口和类型一致，不代表能在 ESP32 上编译通过。
- 需台架实测：E28 模式切换与 C0/C1 回读、单包长度上限（200B 载荷是否分包）、BLE 与 E28 同频自干扰、H1 心跳抖动效果、Reset 键所在脚的上电电平。

## 已知限制

- 失联心跳判定用 `rxOk>0` 作为已连接前提，上电后未收到过任何基站帧时不会上报 H1。
- RSSI/SNR 为占位值（TTL 版 E28 不提供逐包 RSSI/SNR），R1/H1 中的数值仅为协议占位。
- BLE 命令 JSON 解析为轻量字符串匹配，仅识别本项目字段；如需扩展建议接入 ArduinoJson。
- W2 烧录密码 `CF2026LS` 为编译常量，量产前须由质量部更换。
