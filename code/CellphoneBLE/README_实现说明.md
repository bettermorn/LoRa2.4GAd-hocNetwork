# 手机蓝牙配置 v3.1 实现说明

> 流程图⑤：扫 SN → 解析 BLE MAC → 连接 → DEV_INFO → PAGE_DL → WebView 渲染 → CMD_RX 写 / CMD_TX Notify。
> 当前为 Web 版（Web Bluetooth），原生 APP（Android/iOS）可复用同一套配置网页与 JSON 命令。

## 目录

| 文件 | 职责 |
|------|------|
| `src/ble_core.js` | 核心：SN 规范化与 MAC 解析、型号识别、PAGE_DL 分块拼页、命令构造、应答解析 |
| `src/index.html` | 页面：输入 SN、连接、设备信息、配置网页（iframe）、get_cfg/reboot/factory_reset |
| `src/app.js` | Web Bluetooth 连接、GATT 读写与 Notify、postMessage 桥接（注入 `window.bleSend`） |
| `tests/test_ble_core.js` | 核心单测（7 项） |

## 运行

```bash
cd src && python3 -m http.server 8000
# Android Chrome 打开 https 页面或 localhost（可用 adb reverse tcp:8000 tcp:8000）
```

## 测试

```bash
node tests/test_ble_core.js
```

## 与规范、固件的差异（以固件实际行为为准）

| 项 | 规范 | 固件/实现 | 处理 |
|----|------|-----------|------|
| PAGE_DL 块大小 | 2048B/块 | `BLE_PAGE_CHUNK=512` | 手机端不写死，块长度小于 512、出现 `</html>` 或超 16KB 即结束 |
| PAGE_DL 结束 | 未定义 | 读完回到起点 | 同上，避免重复拼接 |
| 485 字段名 | `start_station`、`poll_ms` | 固件识别 `start`、`poll`（兼容 `poll_ms`） | 手机端发 `start`、`poll` |
| SN 示例 | 28 位 | 真实 SN 为 16 字节、32 位 HEX | 以 32 位为准，MAC 为第 20~31 位 |
| 按 MAC 直连 | 原生 APP 可行 | Web Bluetooth 不支持 | 弹窗选设备，连接后用 DEV_INFO 的 SN 核对，不一致禁止加载网页 |

## 安全约定

- 手机端不提供任何 SN 写入入口；固件对含 `sn` 的命令一律返回 `code=3`。
- 配置网页放在 `sandbox="allow-scripts"` 的 iframe 中，只能通过 postMessage 向父页面发送命令，且父页面只接受来自该 iframe 的消息。
- 同一时刻只允许一条命令等待应答，8 秒超时；命令限 255 字节（固件 `BLE_CMD_MAX=256`）。

## 验证状态

- 已完成：核心 7 项单测通过；`app.js` 语法与元素 id 核对通过；`bleSend` 的 postMessage 往返用本机模拟验证通过。
- 未验证：真机 BLE 联调；Android Chrome 的选择弹窗与连接（本设备不广播名称，列表可能显示为未命名设备）；固件 NimBLE 对 PAGE_DL 分块读取的实际行为；低占空广播（1.28s）下的连接成功率与耗时。
- 已知限制：Web 版不能按 MAC 直连；iOS Safari 不支持 Web Bluetooth，iOS 需原生 APP；设备端 `set_cfg` 的应答只有 `code`，无逐字段回读，建议提交后再调 `get_cfg` 核对。
