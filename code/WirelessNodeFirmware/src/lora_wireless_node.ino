/* =============================================================================
 * lora_wireless_node.ino — 无线节点固件 v3.1（ESP32-WROOM-32E + E28-2G4T20SX）
 * 依赖库：lib/LoraCommon（lora_proto / lora_e28 / lora_ble），NimBLE-Arduino
 * 串口：UART1->E28，UART2->RS485，UART0->TTL 配置口（与 USB 复用，量产关闭日志）
 * 行为：默认 485 透传；仅 AT$$&& 管理帧由本机解析；W2/I1 只在 TTL 口生效
 * ============================================================================= */
#include <Arduino.h>
#include <EEPROM.h>
#include "esp_system.h"
#include "node_config.h"
#include "lora_e28.h"
#include "lora_ble.h"
#include "node_page.h"

using namespace lora;

#define SN_BURN_PWD "CF2026LS"   /* 量产前由质量部改定后重新编译 */
#define WSN_PAY_LEN 28
#define U(x) ((unsigned)(x))

NodeRuntime g_rt;
static E28 g_e28(Serial1, PIN_E28_M0, PIN_E28_M1, PIN_E28_M2, PIN_E28_AUX);
static HardwareSerial& Rs485 = Serial2;
static HardwareSerial& Ttl = Serial;
static BleCfg g_ble;

static uint8_t g_tx[FRAME_OVERHEAD + AIR_PAYLOAD_MAX];
static uint8_t g_rfBuf[256], g_ttlBuf[256];
static FrameParser g_rf(g_rfBuf, sizeof(g_rfBuf), AIR_PAYLOAD_MAX);
static FrameParser g_ttl(g_ttlBuf, sizeof(g_ttlBuf), AIR_PAYLOAD_MAX);
static uint32_t g_hbJitterMs = 0;

/* ---------------- LED 非阻塞脉冲 ---------------- */
static bool g_rfOn = false, g_485On = false;
static uint32_t g_rfOff = 0, g_485Off = 0;
static void pulseRf() { digitalWrite(PIN_LED_RF, HIGH); g_rfOn = true; g_rfOff = millis() + 30; }
static void pulse485() { digitalWrite(PIN_LED_485, HIGH); g_485On = true; g_485Off = millis() + 30; }
static void led_service() {
  uint32_t n = millis();
  if (g_rfOn && time_reached(n, g_rfOff)) { digitalWrite(PIN_LED_RF, LOW); g_rfOn = false; }
  if (g_485On && time_reached(n, g_485Off)) { digitalWrite(PIN_LED_485, LOW); g_485On = false; }
  static uint32_t tRun = 0;
  if ((uint32_t)(n - tRun) >= 500) { tRun = n; digitalWrite(PIN_LED_RUN, !digitalRead(PIN_LED_RUN)); }
}

/* ---------------- EEPROM：SN 独立区 + 运行配置 A/B 双份 ---------------- */
static void sn_load() {
  uint8_t raw[EE_SN_LEN];
  for (int i = 0; i < EE_SN_LEN; ++i) raw[i] = EEPROM.read(EE_SN_OFF + i);
  uint16_t crc = (uint16_t)(raw[16] | (raw[17] << 8));
  bool allFF = true;
  for (int i = 0; i < 16; ++i) if (raw[i] != 0xFF) allFF = false;
  g_rt.snValid = !allFF && crc16_modbus(raw, 16) == crc;
  if (g_rt.snValid) memcpy(g_rt.sn, raw, 16); else memset(g_rt.sn, 0xFF, 16);
  sn_to_hex(g_rt.sn, g_rt.snHex);
  g_rt.box = g_rt.sn[6]; g_rt.bs = g_rt.sn[7]; g_rt.slot = g_rt.sn[8];
}

static bool slot_read(int off, uint32_t& ver, uint8_t cfg[12]) {
  uint8_t b[19];
  for (int i = 0; i < 19; ++i) b[i] = EEPROM.read(off + i);
  if (b[0] != CFG_MAGIC) return false;
  if (crc16_modbus(b, 17) != (uint16_t)(b[17] | (b[18] << 8))) return false;
  ver = get_u32be(b + 1);
  memcpy(cfg, b + 5, 12);
  return true;
}

static void slot_write(int off, uint32_t ver, const uint8_t cfg[12]) {
  uint8_t b[19];
  b[0] = CFG_MAGIC; put_u32be(b + 1, ver); memcpy(b + 5, cfg, 12);
  uint16_t crc = crc16_modbus(b, 17);
  b[17] = (uint8_t)(crc & 0xFF); b[18] = (uint8_t)(crc >> 8);
  for (int i = 0; i < 19; ++i) EEPROM.write(off + i, b[i]);
}

static void default_cfg(NodeCfg& c) {
  c.addh = 0xFF; c.addl = 0xFF; c.sped = make_sped(AIR_10K); c.chan = CHAN_FACTORY;
  c.option = make_option(PWR_20); c.station = 1; c.baudCode = 3; c.poll100ms = 10;
  c.cfgBaudCode = 7; c.mode = 0; c.hb10s = 6;
}

static void derive_rt() {
  g_rt.configured = !(g_rt.cfg.addh == 0xFF && g_rt.cfg.addl == 0xFF);
  g_rt.rs485Baud = baud_from_code(g_rt.cfg.baudCode);
  g_rt.hbTimeoutMs = (uint32_t)g_rt.cfg.hb10s * 10000UL;
  g_rt.pollPeriodMs = (uint32_t)g_rt.cfg.poll100ms * 100UL;
}

static void cfg_load() {
  uint32_t va = 0, vb = 0; uint8_t ra[12], rb[12];
  bool a = slot_read(EE_CFG_A_OFF, va, ra), b = slot_read(EE_CFG_B_OFF, vb, rb);
  NodeCfg c; default_cfg(c);
  g_rt.cfgVersion = 0;
  const uint8_t* pick = nullptr;
  if (a && (!b || va >= vb)) { pick = ra; g_rt.cfgVersion = va; }
  else if (b) { pick = rb; g_rt.cfgVersion = vb; }
  if (pick) { NodeCfg t; if (cfg_unpack(pick, t) && cfg_validate(t) == ST_OK) c = t; }
  g_rt.cfg = c;
  derive_rt();
}

/* 版本号奇偶决定槽位：新版本永远写进旧槽，掉电只会丢本次修改，不会损坏现有配置 */
static void cfg_save() {
  uint8_t raw[12]; cfg_pack(g_rt.cfg, raw);
  g_rt.cfgVersion++;
  slot_write((g_rt.cfgVersion & 1) ? EE_CFG_A_OFF : EE_CFG_B_OFF, g_rt.cfgVersion, raw);
  EEPROM.commit();
}

static uint8_t dip_read() {
  const int pins[5] = {PIN_DIP0, PIN_DIP1, PIN_DIP2, PIN_DIP3, PIN_DIP4};
  uint8_t v = 0;
  for (int i = 0; i < 5; ++i) v |= (uint8_t)((digitalRead(pins[i]) == LOW ? 1 : 0) << i);
  if (v == 0 || v > 24) return DIP_INVALID;
  return (uint8_t)(v - 1);
}

/* ---------------- 发送 ---------------- */
static void send_frame(bool ttl, bool mgr, const uint8_t* cmd, const uint8_t* pl, uint16_t n) {
  int len = frame_build(g_tx, sizeof(g_tx), mgr, g_rt.sn, cmd, pl, n);
  if (len <= 0) return;
  if (ttl) { Ttl.write(g_tx, (size_t)len); return; }
  if (g_rt.box < 1 || g_rt.box > 50 || g_rt.bs < 1 || g_rt.bs > 6) return;
  if (g_e28.airSend(g_rt.box, g_rt.bs, g_rt.cfg.chan, g_tx, (size_t)len)) { g_rt.txCnt++; pulseRf(); }
  else g_rt.e28Busy++;
}

static void rs485_write(const uint8_t* p, uint16_t n) {
  pulse485();
  while (Rs485.available()) Rs485.read();
  digitalWrite(PIN_485_DE, HIGH); delayMicroseconds(200);
  Rs485.write(p, n); Rs485.flush();
  delayMicroseconds(200); digitalWrite(PIN_485_DE, LOW);
}

/* ---------------- E28 参数应用：归一化 -> 校验 -> C0 写入 -> C1 回读比对 -> 保存 ---------------- */
static uint8_t apply_cfg(NodeCfg c) {
  uint8_t c0[6] = {0xC0, c.addh, c.addl, c.sped, c.chan, c.option};
  normalize_c0(c0);
  c.sped = c0[3]; c.option = c0[5];
  uint8_t st = cfg_validate(c);
  if (st != ST_OK) return st;
  if (!g_e28.writeConfig(c0)) return ST_WRITE_FAIL;
  uint8_t rb[6];
  if (!g_e28.readConfig(rb) || memcmp(rb, c0, 6) != 0) return ST_READ_FAIL;
  g_rt.cfg = c;
  derive_rt();
  Rs485.updateBaudRate(g_rt.rs485Baud);
  cfg_save();
  return ST_OK;
}

static void factory_reset() {
  NodeCfg c; default_cfg(c);
  uint8_t c0[6]; build_c0(c0, 0xFF, 0xFF, CHAN_FACTORY, AIR_10K, PWR_20);
  g_e28.writeConfig(c0);
  g_rt.cfg = c; derive_rt();
  cfg_save();
  delay(200);
  ESP.restart();
}

/* ---------------- TTL 口专属：I1 设备信息、W2 烧录 ---------------- */
static void ttl_info() {
  uint8_t rsp[22];
  memcpy(rsp, g_rt.sn, 16);
  esp_read_mac(rsp + 16, ESP_MAC_BT);
  send_frame(true, true, CMD_INFO, rsp, 22);
}

static void ttl_burn(const Frame& f) {
  uint8_t st = ST_OK;
  if (f.plen != WSN_PAY_LEN) st = ST_BAD_LEN;
  else if (memcmp(f.payload, SN_BURN_PWD, 8) != 0) st = ST_AUTH_FAIL;
  else if (crc32_le(f.payload + 8, 16) != get_u32le(f.payload + 24)) st = ST_BAD_CRC;
  else {
    uint8_t raw[EE_SN_LEN];
    memcpy(raw, f.payload + 8, 16);
    uint16_t crc = crc16_modbus(raw, 16);
    raw[16] = (uint8_t)(crc & 0xFF); raw[17] = (uint8_t)(crc >> 8);
    for (int i = 0; i < EE_SN_LEN; ++i) EEPROM.write(EE_SN_OFF + i, raw[i]);
    if (!EEPROM.commit()) st = ST_WRITE_FAIL;
  }
  send_frame(true, true, CMD_ACK, &st, 1);
  if (st == ST_OK) { Ttl.flush(); delay(300); ESP.restart(); }
}

/* ---------------- 帧处理 ---------------- */
static void handle_frame(const Frame& f, bool ttl) {
  if (ttl && f.mgr) {
    if (cmd_eq(f.cmd, CMD_INFO)) { ttl_info(); return; }
    if (cmd_eq(f.cmd, CMD_WSN)) { ttl_burn(f); return; }
  }
  if (!ttl && !g_rt.snValid) return;               /* 未烧录 SN 的设备不响应无线帧 */
  if (!(sn_is_broadcast(f.sn) || memcmp(f.sn, g_rt.sn, 16) == 0)) return;
  if (!ttl) { g_rt.rxOk++; g_rt.lastAirMs = millis(); pulseRf(); }

  if (!f.mgr) {                                    /* AT@@&& 业务帧：payload 原样写 485 */
    if (f.plen) rs485_write(f.payload, f.plen);
    return;
  }

  if (cmd_eq(f.cmd, CMD_SET)) {
    uint8_t st = ST_OK; NodeCfg c;
    if (!ttl && sn_is_broadcast(f.sn)) st = ST_SN_DENY;     /* 广播设置会让全网同地址，禁止 */
    else if (f.plen != CFG_LEN || !cfg_unpack(f.payload, c)) st = ST_BAD_LEN;
    else { if (c.hb10s == 0xFF) c.hb10s = g_rt.cfg.hb10s; st = apply_cfg(c); }
    send_frame(ttl, true, CMD_ACK, &st, 1);
    return;
  }
  if (cmd_eq(f.cmd, CMD_QUERY)) {
    uint8_t rb6[6];
    if (!g_e28.readConfig(rb6)) { uint8_t st = ST_READ_FAIL; send_frame(ttl, true, CMD_ACK, &st, 1); return; }
    uint8_t out[CFG_LEN];
    memcpy(out, rb6, 6);
    out[6] = g_rt.cfg.station; out[7] = g_rt.cfg.baudCode; out[8] = g_rt.cfg.poll100ms;
    out[9] = g_rt.cfg.cfgBaudCode; out[10] = g_rt.cfg.mode; out[11] = g_rt.cfg.hb10s;
    send_frame(ttl, true, CMD_RBCFG, out, CFG_LEN);
    return;
  }
  if (cmd_eq(f.cmd, CMD_PING)) { send_frame(ttl, true, CMD_PONG, f.payload, f.plen); return; }
  if (cmd_eq(f.cmd, CMD_RSSI)) {
    uint8_t rs[2] = {(uint8_t)g_rt.lastRssi, (uint8_t)g_rt.lastSnr};
    send_frame(ttl, true, CMD_RSSI_R, rs, 2);
    return;
  }
  if (cmd_eq(f.cmd, CMD_HBCFG) && f.plen == 2) {
    NodeCfg c = g_rt.cfg;
    c.hb10s = f.payload[0];
    if (f.payload[1] <= 1) c.mode = f.payload[1];
    uint8_t st = cfg_validate(c);
    if (st == ST_OK) { g_rt.cfg = c; derive_rt(); cfg_save(); }
    send_frame(ttl, true, CMD_ACK, &st, 1);
    return;
  }
}

/* ---------------- RS485：透传上报（静默聚合）与自主轮询 ---------------- */
static uint8_t g_485buf[AIR_PAYLOAD_MAX];
static uint16_t g_485len = 0;
static uint32_t g_485last = 0;

static void flush_485() {
  if (g_485len && g_rt.snValid && g_rt.configured) send_frame(false, false, CMD_DATAUP, g_485buf, g_485len);
  g_485len = 0;
}

static void rs485_service() {
  while (Rs485.available()) {
    uint8_t c = (uint8_t)Rs485.read();
    if (g_485len >= sizeof(g_485buf)) flush_485();
    g_485buf[g_485len++] = c;
    g_485last = millis();
    pulse485();
  }
  uint32_t gap = 38500UL / g_rt.rs485Baud + 2;      /* 约 3.5 字符时间 */
  if (gap < 5) gap = 5;
  if (g_485len && (uint32_t)(millis() - g_485last) >= gap) flush_485();

  if (g_rt.cfg.mode == 1 && g_rt.configured && g_rt.pollPeriodMs) {   /* 自主轮询：请求发出，应答走同一上报路径 */
    static uint32_t tPoll = 0;
    if ((uint32_t)(millis() - tPoll) >= g_rt.pollPeriodMs) {
      tPoll = millis();
      uint8_t req[8] = {g_rt.cfg.station, 0x03, 0x00, 0x00, 0x00, 0x08, 0, 0};
      uint16_t crc = crc16_modbus(req, 6);
      req[6] = (uint8_t)(crc & 0xFF); req[7] = (uint8_t)(crc >> 8);
      rs485_write(req, 8);
    }
  }
}

/* ---------------- 失联心跳 H1（按 SN 加抖动，避免惊群） ---------------- */
static void heartbeat_service() {
  uint32_t now = millis();
  uint32_t t = g_rt.hbTimeoutMs ? g_rt.hbTimeoutMs : 120000UL;
  bool up = g_rt.rxOk > 0 && (uint32_t)(now - g_rt.lastAirMs) < t;
  if (up != g_rt.linkUp) { g_rt.linkUp = up; digitalWrite(PIN_LED_LINK, up ? HIGH : LOW); }
  if (up || !g_rt.hbTimeoutMs || !g_rt.configured || !g_rt.snValid) return;
  if (!time_reached(now, g_rt.lastAirMs + g_rt.hbTimeoutMs)) return;
  if (!time_reached(now, g_rt.lastHbMs + g_rt.hbTimeoutMs + g_hbJitterMs)) return;
  uint8_t hb[8];
  uint32_t up_s = now / 1000UL;
  hb[0] = (uint8_t)g_rt.lastRssi; hb[1] = (uint8_t)g_rt.lastSnr;
  put_u32be(hb + 2, up_s);
  hb[6] = g_rt.configured ? 1 : 0; hb[7] = g_rt.cfg.mode;
  send_frame(false, true, CMD_HB, hb, 8);
  g_rt.lastHbMs = now;
}

/* ---------------- Reset 按钮：5 秒内按压 5 次 ---------------- */
static void reset_service() {
  static bool last = HIGH;
  static uint32_t times[RESET_PRESSES], lastEdge = 0;
  static uint8_t cnt = 0, idx = 0;
  bool lvl = digitalRead(PIN_BTN_RESET);
  uint32_t now = millis();
  if (last == HIGH && lvl == LOW && (uint32_t)(now - lastEdge) >= BTN_DEBOUNCE_MS) {
    lastEdge = now;
    times[idx] = now;
    idx = (uint8_t)((idx + 1) % RESET_PRESSES);
    if (cnt < RESET_PRESSES) cnt++;
    if (cnt == RESET_PRESSES && (uint32_t)(now - times[idx]) <= RESET_WINDOW_MS) factory_reset();
  }
  last = lvl;
}

/* ---------------- BLE：DEV_INFO 与命令处理（在主循环中执行） ---------------- */
static String ble_info() {
  char b[320];
  snprintf(b, sizeof(b),
    R"J({"code":0,"sn":"%s","model":"CF0200","fw":"%s","configured":%s,"chan":%u,"air":%u,"station":%u,"baud_code":%u,"poll":%u,"mode":%u,"hb_s":%u})J",
    g_rt.snHex, LORA_FW_VER_STR, g_rt.configured ? "true" : "false",
    U(g_rt.cfg.chan), U(g_rt.cfg.sped & 7), U(g_rt.cfg.station), U(g_rt.cfg.baudCode),
    U(g_rt.cfg.poll100ms), U(g_rt.cfg.mode), U(g_rt.cfg.hb10s) * 10U);
  return String(b);
}

static bool jnum(const char* j, const char* key, long& out) {
  char pat[28];
  snprintf(pat, sizeof(pat), R"("%s")", key);
  const char* p = strstr(j, pat);
  if (!p) return false;
  p = strchr(p + strlen(pat), ':');
  if (!p) return false;
  out = strtol(p + 1, nullptr, 0);
  return true;
}

static String ble_handle(const char* j) {
  if (strstr(j, R"("sn")")) return String(R"J({"code":3,"msg":"SN is factory locked"})J");
  if (strstr(j, "get_cfg")) return ble_info();
  if (strstr(j, "factory_reset")) { factory_reset(); return String(R"J({"code":0})J"); }
  if (strstr(j, "reboot")) { delay(100); ESP.restart(); return String(R"J({"code":0})J"); }
  if (strstr(j, "set_cfg")) {
    NodeCfg c = g_rt.cfg; long v;
    if (jnum(j, "chan", v)) c.chan = (uint8_t)v;
    if (jnum(j, "air", v)) c.sped = (uint8_t)((c.sped & ~7) | (v & 7));
    if (jnum(j, "pwr", v)) c.option = (uint8_t)((c.option & ~3) | (v & 3));
    if (jnum(j, "start", v)) c.station = (uint8_t)v;
    if (jnum(j, "baud_code", v)) c.baudCode = (uint8_t)v;
    if (jnum(j, "poll", v)) c.poll100ms = (uint8_t)v;
    else if (jnum(j, "poll_ms", v)) c.poll100ms = (uint8_t)(v / 100);
    if (jnum(j, "mode", v)) c.mode = (uint8_t)v;
    if (jnum(j, "hb_s", v)) c.hb10s = (uint8_t)(v / 10);
    uint8_t st = apply_cfg(c);
    char b[40];
    snprintf(b, sizeof(b), R"J({"code":%u})J", U(st));
    return String(b);
  }
  return String(R"J({"code":1,"msg":"unknown cmd"})J");
}

/* ---------------- setup / loop ---------------- */
void setup() {
  Ttl.begin(CFG_BAUD_DEFAULT);                     /* UART0：TTL 配置口，WiFi 栈从不初始化（永久关闭） */
  pinMode(PIN_LED_PWR, OUTPUT);  digitalWrite(PIN_LED_PWR, HIGH);
  pinMode(PIN_LED_LINK, OUTPUT); digitalWrite(PIN_LED_LINK, LOW);
  pinMode(PIN_LED_485, OUTPUT);  digitalWrite(PIN_LED_485, LOW);
  pinMode(PIN_LED_RF, OUTPUT);   digitalWrite(PIN_LED_RF, LOW);
  pinMode(PIN_LED_RUN, OUTPUT);  digitalWrite(PIN_LED_RUN, LOW);
  pinMode(PIN_BTN_RESET, INPUT_PULLUP);
  pinMode(PIN_485_DE, OUTPUT);   digitalWrite(PIN_485_DE, LOW);
  const int dip[5] = {PIN_DIP0, PIN_DIP1, PIN_DIP2, PIN_DIP3, PIN_DIP4};
  for (int i = 0; i < 5; ++i) pinMode(dip[i], INPUT_PULLUP);   /* 35/36/39 需外部上拉 */

  EEPROM.begin(EEPROM_SIZE);
  sn_load();
  cfg_load();
  if (!g_rt.configured) {                          /* 出厂态：拨码有效则用拨码信道，否则用已存信道 */
    uint8_t d = dip_read();
    if (d != DIP_INVALID) g_rt.cfg.chan = DIP2CHAN[d];
  }

  g_e28.begin(PIN_E28_RX, PIN_E28_TX);
  Rs485.begin(g_rt.rs485Baud, SERIAL_8N1, PIN_485_RX, PIN_485_TX);

  /* 上电自愈：回读 E28，与期望参数不符则重写 */
  uint8_t want[6] = {0xC0, g_rt.cfg.addh, g_rt.cfg.addl, g_rt.cfg.sped, g_rt.cfg.chan, g_rt.cfg.option};
  normalize_c0(want);
  uint8_t cur[6];
  if (!g_e28.readConfig(cur) || memcmp(cur, want, 6) != 0) g_e28.writeConfig(want);

  g_rt.lastRssi = -128; g_rt.lastSnr = 0;
  g_rt.lastAirMs = millis();
  g_hbJitterMs = ((uint32_t)g_rt.sn[15] * 37U + g_rt.sn[14]) % 3000U;

  g_ble.begin("", CFG_PAGE_HTML, ble_info, ble_handle);   /* 低占空可连接，广播不带设备名 */
}

static void feed(FrameParser& ps, int c, bool ttl) {
  Frame f;
  if (ps.push((uint8_t)c, f)) {
    handle_frame(f, ttl);
    while (ps.poll(f)) handle_frame(f, ttl);
  }
}

void loop() {
  while (g_e28.available()) feed(g_rf, g_e28.read(), false);
  while (Ttl.available()) feed(g_ttl, Ttl.read(), true);
  rs485_service();
  heartbeat_service();
  reset_service();
  g_ble.service();
  led_service();
  delay(1);
}
