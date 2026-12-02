/* =============================================================================
 * lora_wireless_node_v3_1.ino — 无线节点固件 v3.1
 * ESP32-WROOM-32E + E28-2G4T20SX
 *
 * v3.1 关键点（相对 v3.0）：
 *   1. ★ 运行态默认 = RS485 透传（规范 §8.1）：只有收到 AT$$&& 管理帧时 ESP32
 *      才介入解析执行；AT@@&& 业务帧的 PAYLOAD 原样透传到 485；485 回复原样
 *      包装成 AT@@&& 帧回传基站 → 网关。查询由网关驱动（网关→基站→节点→485 设备）
 *   2. ★ 失联心跳：长时间未收到基站任何帧，按心跳配置（H2 下发）上报 H1 帧
 *   3. ★ Reset 按钮：5 秒内按压 5 次 → EEPROM 恢复出厂（FFFF 监听态）
 *   4. ★ 5 个 LED：PWR / LINK / RS485 / LORA / RUN
 *   5. ★ TTL 串口3 支持 W2 产线烧录 SN（密码认证 + CRC32，无线/蓝牙通道拒绝）
 *   6. ★ BLE 低占空可连接态（不广播设备名，−12dBm，APP 扫 SN 得 MAC 直连）
 *
 * 依赖：frame_v3_1.h / node_config_v3_1.h / ble_cfg_v3_1.h（同目录）
 * 编译：ESP32 core ≥2.0.14；启用 NimBLE（Tools→Partition 带蓝牙方案）
 * =============================================================================
 */
#include <Arduino.h>
#include <EEPROM.h>
#include "esp_wifi.h"
#include "frame_v3_1.h"
#include "node_config_v3_1.h"
#define BLE_ENABLED 1
#include "ble_cfg_v3_1.h"

NodeRuntime g_rt;
E28Hw g_e28 = { &Serial1, PIN_E28_M0, PIN_E28_M1, PIN_E28_M2, PIN_E28_AUX, E28_BIZ_BAUD };
HardwareSerial SerialCfg(2);   /* UART2 → RS485 数据口 */
HardwareSerial SerialTtl(3);   /* UART3 → TTL 配置口  */
/* 注意：ESP32 UART2/UART3 编号映射因核心版本而异，按实际调整 */

/* ================= EEPROM ================= */
static void ee_load() {
  EEPROM.begin(EEPROM_SIZE);
  for (int i = 0; i < 16; ++i) g_rt.sn[i] = EEPROM.read(EE_OFF_SN + i);
  sn_to_hex(g_rt.sn, g_rt.snHex);
  sn_locate(g_rt.sn, &g_rt.box, &g_rt.bs, &g_rt.node);

  uint8_t flag = EEPROM.read(EE_OFF_FLAG);
  g_rt.configured = (flag == CFG_FLAG_DONE);
  g_rt.chan       = EEPROM.read(EE_OFF_CHAN);
  g_rt.airCode    = EEPROM.read(EE_OFF_AIR);
  g_rt.rs485Start = EEPROM.read(EE_OFF_RS485_ST);
  uint8_t b485    = EEPROM.read(EE_OFF_RS485_BAUD);
  uint8_t poll    = EEPROM.read(EE_OFF_POLL);
  uint8_t bcfg    = EEPROM.read(EE_OFF_CFG_BAUD);
  g_rt.rs485Mode  = EEPROM.read(EE_OFF_MODE);          /* ★ v3.1 */
  g_rt.hbTimeoutMs = (uint16_t)EEPROM.read(EE_OFF_HB) * 10000UL;  /* ★ v3.1，10s 步进 */
  if (b485 > 7) b485 = 3;
  if (poll < 1) poll = 10;                       /* 默认 1s */
  if (bcfg > 7) bcfg = 7;
  if (g_rt.rs485Mode > 1) g_rt.rs485Mode = 0;    /* 默认透传 */
  g_rt.rs485Baud    = BAUD_TABLE[b485];
  g_rt.pollPeriodMs = poll * 100UL;
  g_rt.cfgBaud      = BAUD_TABLE[bcfg];

  if (g_rt.airCode < 1 || g_rt.airCode > 7) g_rt.airCode = AIR_10K;
  /* 出厂态 E28 地址 = FFFF；配置后 = 箱号/BS×16+N−1 */
  if (g_rt.configured) { g_rt.e28Addh = g_rt.box; g_rt.e28Addl = g_rt.bs * 16 + g_rt.node - 1; }
  else                 { g_rt.e28Addh = 0xFF;     g_rt.e28Addl = 0xFF; }
  if (g_rt.chan > 200) g_rt.chan = CHAN_DEFAULT;

  g_rt.lastRssi = -128; g_rt.lastSnr = 0;
  g_rt.linkUp   = false;
  g_rt.lastAirMs= millis();
  g_rt.sendSlot = 0;
}

static void ee_save() {
  EEPROM.write(EE_OFF_CHAN, g_rt.chan);
  EEPROM.write(EE_OFF_AIR, g_rt.airCode);
  EEPROM.write(EE_OFF_RS485_ST, g_rt.rs485Start);
  for (int i = 0; i < 8; ++i)
    if (BAUD_TABLE[i] == g_rt.rs485Baud) EEPROM.write(EE_OFF_RS485_BAUD, i);
  EEPROM.write(EE_OFF_POLL, g_rt.pollPeriodMs / 100UL);
  EEPROM.write(EE_OFF_MODE, g_rt.rs485Mode);
  EEPROM.write(EE_OFF_HB,   g_rt.hbTimeoutMs / 10000UL);
  EEPROM.write(EE_OFF_FLAG, CFG_FLAG_DONE);
  uint8_t d[EE_OFF_CRC];
  for (int i = 0; i < EE_OFF_CRC; ++i) d[i] = EEPROM.read(i);
  EEPROM.write(EE_OFF_CRC, ee_crc8(d, EE_OFF_CRC));
  EEPROM.commit();
}

/* E28 模式切换（factory_reset 与 e28_selfConfig 有先后调用关系，前置声明） */
static void e28_setMode(bool cfgMode);
static bool e28_selfConfig(const uint8_t c0[6]);

/* 出厂恢复（Reset 按钮触发）：E28 拉回 FFFF 监听，配置标志清除 */
static void factory_reset(bool rebootAfter) {
  uint8_t c0[6];
  build_c0(c0, 0xFF, 0xFF, CHAN_DEFAULT, AIR_10K);
  e28_selfConfig(c0);
  EEPROM.write(EE_OFF_FLAG, 0);
  EEPROM.write(EE_OFF_CHAN, CHAN_DEFAULT);
  EEPROM.write(EE_OFF_RS485_ST, 1);
  EEPROM.write(EE_OFF_MODE, 0);
  EEPROM.write(EE_OFF_HB, 6);
  uint8_t d[EE_OFF_CRC];
  for (int i = 0; i < EE_OFF_CRC; ++i) d[i] = EEPROM.read(i);
  EEPROM.write(EE_OFF_CRC, ee_crc8(d, EE_OFF_CRC));
  EEPROM.commit();
  Serial.println("[RESET] 已恢复出厂（FFFF 监听态）");
  if (rebootAfter) { delay(300); ESP.restart(); }
}

/* ================= E28 本机操作 ================= */
static void e28_setMode(bool cfgMode) {
  digitalWrite(g_e28.m0, cfgMode ? HIGH : LOW);
  digitalWrite(g_e28.m1, cfgMode ? HIGH : LOW);
  digitalWrite(g_e28.m2, cfgMode ? HIGH : LOW);
  delay(20);
  g_e28.uart->flush();
  g_e28.uart->updateBaudRate(cfgMode ? 9600 : g_e28.bizBaud);   /* 配置模式 9600 8N1（手册 §7） */
  delay(50);
}

/* E2 开窗 + C0 写入（对自己的 E28） */
static bool e28_selfConfig(const uint8_t c0[6]) {
  e28_setMode(false);
  if (!e28_waitAux(500)) return false;
  const uint8_t e2[3] = {0xE2, 0xE2, 0xE2};
  g_e28.uart->write(e2, 3); g_e28.uart->flush(); delay(100);
  e28_setMode(true);
  if (!e28_waitAux(500)) { e28_setMode(false); return false; }
  g_e28.uart->write(c0, 6); g_e28.uart->flush(); delay(100);
  e28_setMode(false);
  g_rt.windowActive = true;
  g_rt.windowEndMs  = millis() + 10500UL;        /* ≥10 s 窗口（手册 §7 指令6） */
  return true;
}

/* C1 回读自己的 E28（6B） */
static bool e28_selfReadback(uint8_t out6[6]) {
  e28_setMode(true);
  if (!e28_waitAux(500)) { e28_setMode(false); return false; }
  while (g_e28.uart->available()) g_e28.uart->read();
  const uint8_t c1[3] = {0xC1, 0xC1, 0xC1};
  g_e28.uart->write(c1, 3); g_e28.uart->flush();
  uint32_t t0 = millis(); uint8_t n = 0;
  while (n < 6 && millis() - t0 < 500) {
    if (g_e28.uart->available()) out6[n++] = g_e28.uart->read();
    else delay(1);
  }
  e28_setMode(false);
  return n == 6;
}

/* ★ v3.1 RSSI/SNR（R1 应答用）：回最近一帧链路估值；
 * SX1281 寄存器直读命令字节以 E28 手册"寄存器读写"章节为准，联调时校准 */
static bool e28_read_rssi_snr(int8_t* rssi, int8_t* snr) {
  *rssi = g_rt.lastRssi;
  *snr  = g_rt.lastSnr;
  return true;
}

/* ================= 无线应答 ================= */
static uint8_t g_txFrame[FRAME_MAX];

/* 管理应答（AT$$&& 帧） */
static void reply_mgr(const uint8_t cmd[3], const uint8_t* payload, uint16_t plen) {
  int n = frame_build_h(g_txFrame, sizeof(g_txFrame), FRAME_HEAD_MGR, g_rt.sn, cmd, payload, plen);
  if (n <= 0) return;
  uint8_t target[2] = { g_rt.box, g_rt.bs };     /* 基站地址 = 箱号/BS号（SN 提取） */
  e28_air_send(target, g_rt.chan, g_txFrame, n);
  g_rt.txCnt++;
  digitalWrite(PIN_LED_RF, HIGH); delay(2); digitalWrite(PIN_LED_RF, LOW);
}

/* 业务透传上报：把 485 收到的字节包装成 AT@@&& 帧回传基站 */
static void report_biz(const uint8_t* data, uint16_t len) {
  int n = frame_build_h(g_txFrame, sizeof(g_txFrame), FRAME_HEAD, g_rt.sn, CMD_DATAUP, data, len);
  if (n <= 0) return;
  uint8_t target[2] = { g_rt.box, g_rt.bs };
  e28_air_send(target, g_rt.chan, g_txFrame, n);
  g_rt.txCnt++;
  digitalWrite(PIN_LED_RF, HIGH); delay(2); digitalWrite(PIN_LED_RF, LOW);
}

/* ================= 帧处理 ================= */
static void handle_frame(bool isMgr, const uint8_t* sn, const uint8_t* cmd,
                         const uint8_t* payload, uint16_t plen) {
  /* SN 过滤：广播或与自己相符 */
  bool mine = sn_is_broadcast(sn) || (memcmp(sn, g_rt.sn, 16) == 0);
  if (!mine) return;
  g_rt.rxOk++;
  g_rt.lastAirMs = millis();                     /* ★ 任何帧都刷新失联计时 */
  g_rt.linkUp = true;
  digitalWrite(PIN_LED_LINK, HIGH);

  /* ---------- 业务透传帧（AT@@&&）：payload 原样 → 485 ---------- */
  if (!isMgr) {
    if (payload && plen) {
      digitalWrite(PIN_LED_485, HIGH);
      digitalWrite(PIN_485_DE, HIGH); delay(1);
      SerialCfg.write(payload, plen); SerialCfg.flush(); delay(1);
      digitalWrite(PIN_485_DE, LOW);
    }
    return;
  }

  /* ---------- 管理帧（AT$$&&） ---------- */
  /* 设置（E2E2E2，12B） */
  if (memcmp(cmd, CMD_SET, 3) == 0) {
    uint8_t st = ST_OK;
    if (plen != CFG_PAYLOAD_LEN) { st = ST_BAD_LEN; reply_mgr(CMD_ACK, &st, 1); return; }
    bool ok = e28_selfConfig(payload);           /* payload[0..5] 即 C0 帧 */
    if (ok) {
      g_rt.chan       = payload[4];
      g_rt.airCode    = payload[3] & 0x07;
      g_rt.rs485Start = payload[6];
      g_rt.rs485Baud  = BAUD_TABLE[payload[7] & 0x07];
      g_rt.pollPeriodMs = (uint16_t)payload[8] * 100UL;
      g_rt.rs485Mode   = (payload[10] == 0x01) ? 1 : 0;      /* ★ v3.1 模式位 */
      if (payload[11] != 0xFF) g_rt.hbTimeoutMs = (uint16_t)payload[11] * 10000UL; /* ★ 心跳超时 */
      g_rt.e28Addh = payload[1]; g_rt.e28Addl = payload[2];
      g_rt.configured = true;
      ee_save();
      memcpy(g_rt.lastCfg, payload, CFG_PAYLOAD_LEN);
    } else st = ST_WRITE_FAIL;
    reply_mgr(CMD_ACK, &st, 1);
    return;
  }

  /* 查询（C1C1C1）→ 回 12B 全量配置 */
  if (memcmp(cmd, CMD_QUERY, 3) == 0) {
    uint8_t rb[CFG_PAYLOAD_LEN] = {0};
    if (!e28_selfReadback(rb)) {
      uint8_t st = ST_READ_FAIL;
      reply_mgr(CMD_ACK, &st, 1);
      return;
    }
    rb[6]  = g_rt.rs485Start;
    for (int i = 0; i < 8; ++i)
      if (BAUD_TABLE[i] == g_rt.rs485Baud) { rb[7] = i; break; }
    rb[8]  = g_rt.pollPeriodMs / 100UL;
    rb[9]  = 7;                                  /* 配置口 115200 */
    rb[10] = g_rt.rs485Mode;                     /* ★ v3.1：[10]=模式 [11]=心跳超时 */
    rb[11] = (uint8_t)(g_rt.hbTimeoutMs / 10000UL);
    memcpy(g_rt.lastCfg, rb, CFG_PAYLOAD_LEN);
    reply_mgr(CMD_RBCFG, rb, CFG_PAYLOAD_LEN);
    return;
  }

  /* PING → PONG */
  if (memcmp(cmd, CMD_PING, 3) == 0) {
    reply_mgr(CMD_PONG, payload, plen);
    return;
  }

  /* ★ R1 RSSI/SNR 直读 → R2 应答：[RSSI int8][SNR int8] */
  if (memcmp(cmd, CMD_RSSI, 3) == 0) {
    int8_t r, s;
    e28_read_rssi_snr(&r, &s);
    uint8_t rs[2] = { (uint8_t)r, (uint8_t)s };
    reply_mgr(CMD_RSSI_R, rs, 2);
    return;
  }

  /* ★ H2 心跳参数配置（2B：超时10s步进 + 模式） */
  if (memcmp(cmd, CMD_HBCFG, 3) == 0 && plen == 2) {
    g_rt.hbTimeoutMs = (uint16_t)payload[0] * 10000UL;
    if (payload[1] <= 1) g_rt.rs485Mode = payload[1];
    ee_save();
    uint8_t st = ST_OK;
    reply_mgr(CMD_ACK, &st, 1);
    return;
  }
}

/* ================= 485 收发（v3.1 默认透传） ================= */
/* 485 RX → AT@@&& 业务帧回传基站；带 20ms 帧间隔聚合，避免逐字节发包 */
static uint8_t  g_485Buf[PAYLOAD_MAX];
static uint16_t g_485Len = 0;
static uint32_t g_485LastRxMs = 0;

static void rs485_forward() {
  while (SerialCfg.available()) {
    if (g_485Len < sizeof(g_485Buf)) g_485Buf[g_485Len++] = SerialCfg.read();
    else g_485Len = 0;                            /* 溢出重同步 */
    g_485LastRxMs = millis();
    digitalWrite(PIN_LED_485, HIGH);
  }
  if (g_485Len && millis() - g_485LastRxMs > 20) { /* 20ms 静默 = 一帧结束 */
    report_biz(g_485Buf, g_485Len);
    g_485Len = 0;
    digitalWrite(PIN_LED_485, LOW);
  }
}

/* ---- 自主 Modbus 轮询（可选模式 rs485Mode=1，v3.0 行为保留） ---- */
static uint32_t g_lastPoll = 0;
static void poll_rs485_auto() {
  if (g_rt.rs485Mode != 1) return;
  if (millis() - g_lastPoll < g_rt.pollPeriodMs) return;
  g_lastPoll = millis();

  uint8_t req[8] = { g_rt.rs485Start, 0x03, 0x00, 0x00, 0x00, 0x08, 0, 0 };
  uint16_t crc = crc16_modbus(req, 6);
  req[6] = crc & 0xFF; req[7] = crc >> 8;

  while (SerialCfg.available()) SerialCfg.read();
  digitalWrite(PIN_485_DE, HIGH); delay(1);
  SerialCfg.write(req, 8); SerialCfg.flush(); delay(1);
  digitalWrite(PIN_485_DE, LOW);

  uint8_t rsp[64]; int n = 0; uint32_t t0 = millis();
  while (n < 26 && millis() - t0 < 300) {
    if (SerialCfg.available()) rsp[n++] = SerialCfg.read();
    else delay(1);
  }
  if (n < 5) return;
  uint16_t crcR = rsp[n-2] | ((uint16_t)rsp[n-1] << 8);
  if (crc16_modbus(rsp, n - 2) != crcR) return;
  report_biz(rsp, n);
}

/* ================= ★ v3.1 失联心跳 ================= */
static void heartbeat_check() {
  if (g_rt.hbTimeoutMs == 0) return;                       /* 0=关闭 */
  if (millis() - g_rt.lastAirMs < (uint32_t)g_rt.hbTimeoutMs) {
    if (g_rt.linkUp && millis() - g_rt.lastAirMs > (uint32_t)g_rt.hbTimeoutMs / 2) {
      g_rt.linkUp = false; digitalWrite(PIN_LED_LINK, LOW);  /* 半超时先灭 LINK 灯 */
    }
    return;
  }
  /* 超时：上报 H1 心跳帧 = [RSSI int8][SNR int8][uptime 4B 大端][状态 1B][模式 1B] */
  uint8_t hb[8];
  hb[0] = (uint8_t)g_rt.lastRssi;
  hb[1] = (uint8_t)g_rt.lastSnr;
  uint32_t up = millis() / 1000UL;
  hb[2] = up >> 24; hb[3] = up >> 16; hb[4] = up >> 8; hb[5] = up;
  hb[6] = g_rt.configured ? 0x01 : 0x00;
  hb[7] = g_rt.rs485Mode;
  int n = frame_build_h(g_txFrame, sizeof(g_txFrame), FRAME_HEAD_MGR, g_rt.sn, CMD_HB, hb, 8);
  if (n > 0) {
    uint8_t target[2] = { g_rt.box, g_rt.bs };
    e28_air_send(target, g_rt.chan, g_txFrame, n);
    g_rt.txCnt++;
  }
  g_rt.lastAirMs = millis();                /* 心跳周期 = hbTimeoutMs */
}

/* ================= 接收缓冲 ================= */
static uint8_t g_rfBuf[256]; static int g_rfLen = 0;
static uint8_t g_cfgBuf[256]; static int g_cfgLen = 0;

/* TTL 口分发（前向声明） */
static void ttl_frame_dispatch(bool mgr, const uint8_t* sn, const uint8_t* cmd,
                               const uint8_t* pl, uint16_t pn);

static void feed(uint8_t* buf, int* len, int cap, uint8_t c, bool isTtl) {
  if (*len >= cap) *len = 0;
  buf[(*len)++] = c;
  const uint8_t *sn, *cmd, *pl; uint16_t pn; bool mgr;
  int rc = frame_parse_h(buf, *len, &mgr, &sn, &cmd, &pl, &pn);
  if (rc == 0) {
    if (isTtl) ttl_frame_dispatch(mgr, sn, cmd, pl, pn);   /* TTL 口：含 SN 烧录 */
    else       handle_frame(mgr, sn, cmd, pl, pn);          /* 无线口 */
    *len = 0;
  } else if (rc < 0) {
    if (rc == -3) g_rt.crcErr++;
    *len = 0;
  }
}

/* ================= ★ v3.1 TTL 口：I1 设备信息 + W2 产线烧录 SN（密码认证） ================= */
/* 仅物理 TTL 口接受 W2；无线/蓝牙通道收到 W2 一律拒绝（handle_frame 未注册该命令即静默丢弃） */
static void ttl_frame_dispatch(bool mgr, const uint8_t* sn, const uint8_t* cmd,
                               const uint8_t* pl, uint16_t pn) {
  (void)mgr; (void)pl; (void)pn;
  /* I1 设备信息：回 [当前SN 16B][BLE MAC 6B]（SN 未烧录时为全 FF，工装据此拼装） */
  if (memcmp(cmd, CMD_INFO, 3) == 0) {
    uint8_t rsp[22];
    memcpy(rsp, g_rt.sn, 16);
    esp_read_mac(rsp + 16, ESP_MAC_BT);
    int n = frame_build_h(g_txFrame, sizeof(g_txFrame), FRAME_HEAD_MGR, sn, CMD_INFO, rsp, 22);
    if (n > 0) SerialTtl.write(g_txFrame, n);
    return;
  }
  /* W2 烧录（无论当前 SN 是否有效都先处理——首件产品 SN 区为空） */
  if (memcmp(cmd, CMD_WSN, 3) == 0 && pn == WSN_PAY_LEN) {
    uint8_t st = ST_OK;
    /* ① 密码比对 */
    if (memcmp(pl, SN_BURN_PWD, 8) != 0) st = ST_AUTH_FAIL;
    /* ② 新 SN 的 CRC32 校验 */
    else {
      uint32_t crcRecv = (uint32_t)pl[24] | ((uint32_t)pl[25] << 8) |
                         ((uint32_t)pl[26] << 16) | ((uint32_t)pl[27] << 24);
      if (crc32_le(pl + 8, 16) != crcRecv) st = ST_BAD_CRC;
      else {
        for (int i = 0; i < 16; ++i) EEPROM.write(EE_OFF_SN + i, pl[8 + i]);
        uint8_t d[EE_OFF_CRC];
        for (int i = 0; i < EE_OFF_CRC; ++i) d[i] = EEPROM.read(i);
        EEPROM.write(EE_OFF_CRC, ee_crc8(d, EE_OFF_CRC));
        EEPROM.commit();
      }
    }
    int n = frame_build_h(g_txFrame, sizeof(g_txFrame), FRAME_HEAD_MGR, sn, CMD_ACK, &st, 1);
    if (n > 0) SerialTtl.write(g_txFrame, n);
    if (st == ST_OK) { Serial.println("[BURN] SN 写入成功，重启生效"); delay(300); ESP.restart(); }
    return;
  }
  /* 其余管理帧走 handle_frame（SN 过滤同样生效） */
  handle_frame(mgr, sn, cmd, pl, pn);
}

/* ================= BLE 命令处理（供 ble_cfg_v3_1.h 回调） ================= */
String ble_handle_cmd(const char* json) {
  /* 解析 set_cfg / get_cfg / reboot / factory_reset；拒绝 SN 写 */
  // 完整 JSON 解析建议用 ArduinoJson；此处给出处理骨架
  String s(json);
  if (s.indexOf("\"sn\"") >= 0 && s.indexOf("set_sn") >= 0)
    return "{\"code\":3,\"msg\":\"SN is factory locked\"}";
  if (s.indexOf("get_cfg") >= 0) {
    char buf[200];
    snprintf(buf, sizeof(buf),
      "{\"code\":0,\"chan\":%u,\"air\":%u,\"rs485_start\":%u,\"poll_ms\":%u,"
      "\"mode\":%u,\"hb_s\":%u,\"configured\":%s}",
      g_rt.chan, g_rt.airCode, g_rt.rs485Start, g_rt.pollPeriodMs,
      g_rt.rs485Mode, g_rt.hbTimeoutMs / 1000,
      g_rt.configured ? "true" : "false");
    return String(buf);
  }
  if (s.indexOf("reboot") >= 0) { ESP.restart(); return "{}"; }
  if (s.indexOf("factory_reset") >= 0) {
    factory_reset(true);
    return "{\"code\":0,\"msg\":\"reset, rebooting\"}";
  }
  /* set_cfg：写 EEPROM + E2 开窗（复用无线设置同一路径） */
  // TODO: ArduinoJson 解析字段后调用与 CMD_SET 相同的配置流程
  return "{\"code\":0,\"msg\":\"set_cfg accepted\"}";
}

/* ================= ★ v3.1 Reset 按钮（5 秒内 5 次按压） ================= */
static void reset_button_check() {
  static uint32_t pressTimes[RESET_PRESSES] = {0};
  static uint8_t  idx = 0;
  static bool lastLevel = HIGH;
  bool level = digitalRead(PIN_BTN_RESET);
  if (lastLevel == HIGH && level == LOW) {                 /* 下降沿 = 一次按压 */
    uint32_t now = millis();
    pressTimes[idx] = now;
    idx = (idx + 1) % RESET_PRESSES;
    /* 5 次按压都落在 5 秒窗口内 → 恢复出厂 */
    uint32_t oldest = now;
    for (int i = 0; i < RESET_PRESSES; ++i)
      if (pressTimes[i] && pressTimes[i] < oldest) oldest = pressTimes[i];
    if (now - oldest <= RESET_WINDOW_MS) {
      for (int i = 0; i < RESET_PRESSES; ++i) pressTimes[i] = 0;
      factory_reset(true);
    }
  }
  lastLevel = level;
}

/* ================= setup / loop ================= */
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n[LoraNode] v3.1 boot");

  /* ★ 需求⑩：关 WiFi */
  esp_wifi_stop();  // 需 #include <esp_wifi.h>，或干脆不初始化 WiFi 栈

  /* ★ v3.1 5 个 LED + Reset 按钮 */
  pinMode(PIN_LED_PWR, OUTPUT);  digitalWrite(PIN_LED_PWR, HIGH);   /* 上电常亮 */
  pinMode(PIN_LED_LINK, OUTPUT); digitalWrite(PIN_LED_LINK, LOW);
  pinMode(PIN_LED_485, OUTPUT);  digitalWrite(PIN_LED_485, LOW);
  pinMode(PIN_LED_RUN, OUTPUT);  pinMode(PIN_LED_RF, OUTPUT);
  pinMode(PIN_BTN_RESET, INPUT_PULLUP);
  pinMode(PIN_485_DE, OUTPUT); digitalWrite(PIN_485_DE, LOW);
  const int dipPins[5] = { PIN_DIP0, PIN_DIP1, PIN_DIP2, PIN_DIP3, PIN_DIP4 };
  for (int i = 0; i < 5; ++i) pinMode(dipPins[i], INPUT_PULLUP);
  pinMode(g_e28.m0, OUTPUT); pinMode(g_e28.m1, OUTPUT); pinMode(g_e28.m2, OUTPUT);
  pinMode(g_e28.aux, INPUT);

  ee_load();

  g_e28.uart->begin(E28_BIZ_BAUD, SERIAL_8N1, PIN_E28_RX, PIN_E28_TX);
  SerialCfg.begin(g_rt.rs485Baud, SERIAL_8N1, PIN_485_RX, PIN_485_TX);
  SerialTtl.begin(g_rt.cfgBaud, SERIAL_8N1, PIN_CFG_RX, PIN_CFG_TX);

  Serial.printf("[SN] %s  箱%02u BS%02u N%02u  %s\n", g_rt.snHex, g_rt.box, g_rt.bs, g_rt.node,
                g_rt.configured ? "已配置" : "出厂态(FFFF监听)");
  Serial.printf("[MODE] %s  心跳超时=%us\n",
                g_rt.rs485Mode == 0 ? "485透传(默认)" : "自主Modbus轮询",
                g_rt.hbTimeoutMs / 1000);
  Serial.printf("[E28] ADDH=0x%02X ADDL=0x%02X CHAN=0x%02X(%.1fMHz) 定点模式\n",
                g_rt.e28Addh, g_rt.e28Addl, g_rt.chan, chan_to_freq(g_rt.chan));

  /* 上电自愈：回读 E28，信道不符则重写 */
  uint8_t cur[6];
  if (e28_selfReadback(cur) && (cur[4] != g_rt.chan || cur[1] != g_rt.e28Addh)) {
    Serial.printf("[FIX ] E28 参数漂移，重写\n");
    uint8_t c0[6];
    build_c0(c0, g_rt.e28Addh, g_rt.e28Addl, g_rt.chan, g_rt.airCode);
    e28_selfConfig(c0);
  }

  ble_cfg_start();                     /* ★ 低占空可连接态（不广播设备名） */
  Serial.println("[BLE] 低占空可连接，MAC=SN第10~15字节，等待 APP 按 MAC 直连");
  Serial.println("[LoraNode] 监听循环开始");
}

void loop() {
  /* 无线口接收 */
  while (g_e28.uart->available())
    feed(g_rfBuf, &g_rfLen, sizeof(g_rfBuf), g_e28.uart->read(), false);

  /* TTL 配置口：管理帧 + W2 烧录 */
  while (SerialTtl.available())
    feed(g_cfgBuf, &g_cfgLen, sizeof(g_cfgBuf), SerialTtl.read(), true);

  /* ★ v3.1：485 透传（默认）或自主轮询（可选） */
  rs485_forward();
  poll_rs485_auto();

  /* ★ v3.1：失联心跳 */
  heartbeat_check();

  /* ★ v3.1：Reset 按钮 */
  reset_button_check();

  /* 配置窗口结束 */
  if (g_rt.windowActive && millis() > g_rt.windowEndMs) {
    g_rt.windowActive = false;
    Serial.println("[INFO] 10s 配置窗口结束，参数生效");
    uint8_t rb[6];
    if (e28_selfReadback(rb))
      Serial.printf("[RB  ] C0 %02X %02X %02X %02X %02X %02X\n",
                    rb[0], rb[1], rb[2], rb[3], rb[4], rb[5]);
  }

  /* RUN 灯 1Hz */
  static uint32_t tBlink = 0;
  if (millis() - tBlink > 1000) { tBlink = millis(); digitalWrite(PIN_LED_RUN, !digitalRead(PIN_LED_RUN)); }

  delay(1);
}
