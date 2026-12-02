# RK3588 网关软件 v3.1 实现说明

> 新实现位于 `gw/`，入口 `gw/gw_main.py`。原稿 `gw_service.py` 与 `README.md` 保留不动，仅作设计参考，不再作为运行入口。

## 目录

| 文件 | 职责 |
|------|------|
| `gw/protocol.py` | 帧协议：双帧头、CRC16/CRC32、流式解析、命令字、节点表 264B 打包（与固件字节级一致） |
| `gw/rules.py` | 解析规则引擎：SN 前缀/命令字匹配，帧头/长度/CRC/sum8 校验，点位缩放、越限告警、位图；Modbus 03 兜底 |
| `gw/store.py` | 实时库（环形）、PostgreSQL 批量 COPY（100 行/2s）、节点在线状态 |
| `gw/heartbeat.py` | 网关到 SCADA 可配置心跳（MQTT/TCP），节点离线阈值 |
| `gw/bs_manager.py` | 6 基站 TCP 客户端、自动重连、帧分发、request() 应答等待 |
| `gw/provision.py` | 配置表增删改查与变更日志、G1/G2/G3 下发、G4 对账、OTA（F0/F1/F2/F3） |
| `gw/opcua_srv.py` | OPC UA 服务（opcua.json 开关，可运行时启停） |
| `gw/gw_main.py` | 组装与 HTTP API（:8080） |
| `gw/tests/` | 单元测试与本机假基站集成测试（53 项） |

## 运行

```bash
pip3 install psycopg2-binary            # 可选：不装则降级为纯实时库
pip3 install python-opcua==0.98.13     # 可选：opcua.json enabled=true 时需要
python3 gw/gw_main.py --gw-id GW001 --box 1 --pg-dsn "host=127.0.0.1 dbname=lora user=gw password=..."
# 默认从 gw/ 上一级目录读取 rules.json / heartbeat.json / opcua.json，可用 --base-dir 修改
```

systemd 的 `ExecStart` 请改为 `/usr/bin/python3 /opt/lora_gw/gw/gw_main.py --box <箱号>`。PostgreSQL 口令不要写进代码，用 `PG_DSN` 环境变量传入。

## 相对原稿的修正

| 项 | 原稿 | 实现 |
|----|------|------|
| 帧解析 | 只找 `AT@@&&`，管理帧（A0/C0/H1/R2）全部丢失 | 双帧头流式解析，坏帧只丢 1 字节重同步 |
| OPC UA 启动 | 在阻塞的 `gw.start()` 之后调用，永远不会执行 | 先启动，HTTP 服务放最后；Web 可启停 |
| 心跳 | 版本号写死 3.0；MQTT 用 `os.system` 拼接字符串 | 版本取常量；`subprocess` 参数列表调用，无注入风险 |
| 节点失联 | 无 | H1 更新在线状态；离线阈值为 3 倍节点心跳超时 |
| PG 写入失败 | 失败后丢弃批次 | 保留批次，重连后重试；极端积压丢最旧并计数 |
| 对账 | 仅骨架 | G4 读回基站表，与网关表逐条比对 |
| OTA | 无 | F0/F1/F2，逐片确认，单片重试 3 次，失败自动 F3 |
| 变更管理 | 无强制 | 增删改必须填原因和操作人，写 `config_changes.jsonl`，删除为软删除 |

## HTTP API

- GET：`/api/realtime` `/api/snapshot` `/api/stats` `/api/bs` `/api/nodes` `/api/node_status` `/api/rules` `/api/heartbeat` `/api/reconcile` `/api/progress?bs=N` `/api/ota` `/api/opcua` `/api/changes`
- POST：`/api/nodes/add|mod|del`（须带 `reason`、`operator`）、`/api/push`、`/api/start`、`/api/rules`、`/api/heartbeat`、`/api/opcua`、`/api/ota/upload?bs=N`（请求体为固件二进制）

## 验证状态

- 已完成：53 项 pytest 通过（协议、规则、存储、心跳、基站连接、配置下发与 OTA、本机假基站端到端）；默认配置真实启动并响应 API。
- 未验证：真实基站联调；真实 PostgreSQL（COPY 的 bytea 转义尚未对真库验证）；OPC UA（本机未安装 python-opcua）；MQTT（未装 mosquitto）；OTA 对真实固件的耗时与回滚。
- 待改进：`/api/*` 目前无认证，部署时应限制在箱内网络；`gw/` 下未提供 Web 页面，仍使用原稿的 `网关Web_预览_v3.1.html` 作为界面预览；基站 SN 默认按规则生成，现场应提供 `bs_sn.json`。
