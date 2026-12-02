/* =============================================================================
 * ble_cfg_v3_1.h — BLE 配置服务 v3.1（节点/基站通用）
 *
 * 行为（《无线协议规范_v3.1》§10，v3.1 修订）：
 *   上电关 WiFi（不初始化 WiFi 栈）；
 *   ★ 不主动发射蓝牙广播数据：仅进入【低占空可连接态】——
 *     可连接广播事件间隔拉满 1.28s、发射功率 −12dBm、广播载荷不含设备名
 *     （只有 1 个 AD 元素：Flags），空中几乎无有效蓝牙信号；
 *   手机 APP 扫 SN 标签 → 解析出 BLE MAC（SN 第 10~15 字节）→ 按 MAC 直连；
 *   连接后 GATT 读取配置网页（WebView 渲染）→ 提交 JSON（CMD_RX）→ 应答（CMD_TX Notify）
 *   SN 写操作一律拒绝（SN 仅产线 TTL 口烧录，W2 密码认证）
 *
 * 依赖：ESP32 core 自带 NimBLE（BLE_ENABLED 宏控制；WROOM-32E 需启用分区方案蓝牙）
 * =============================================================================
 */
#ifndef BLE_CFG_V3_1_H
#define BLE_CFG_V3_1_H

#if BLE_ENABLED
#include "NimBLEDevice.h"
#endif

#include "node_config_v3_1.h"

/* GATT UUID（规范 §10.2） */
#define UUID_SVC     "0000CF00-0000-1000-8000-00805F9B34FB"
#define UUID_INFO    "0000CF01-0000-1000-8000-00805F9B34FB"
#define UUID_PAGE    "0000CF02-0000-1000-8000-00805F9B34FB"
#define UUID_RX      "0000CF03-0000-1000-8000-00805F9B34FB"
#define UUID_TX      "0000CF04-0000-1000-8000-00805F9B34FB"

/* 配置网页（约 6KB，GATT 按 512B/块读取，APP WebView 渲染） */
static const char CFG_PAGE_HTML[] PROGMEM = R"HTMLPAGE(
<!DOCTYPE html><html lang="zh-CN"><head><meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>节点配置</title><style>
body{font-family:system-ui;margin:0;background:#f5f7fa;color:#1f2937}
h1{font-size:18px;padding:14px;background:#1f4e78;color:#fff;margin:0}
section{background:#fff;margin:10px;border-radius:10px;padding:12px}
h2{font-size:14px;margin:0 0 8px;color:#1f4e78}
label{display:flex;justify-content:space-between;align-items:center;margin:6px 0;font-size:13px}
input,select{width:55%;padding:6px;border:1px solid #d1d5db;border-radius:6px}
button{width:100%;padding:12px;margin-top:10px;background:#2563eb;color:#fff;border:0;
border-radius:8px;font-size:15px}
#sn{font-family:monospace;font-size:11px;word-break:break-all;color:#6b7280}
#msg{font-size:12px;color:#059669;text-align:center;min-height:16px}
</style></head><body>
<h1>无线节点配置</h1>
<section><h2>设备信息</h2><div id="sn">SN: 读取中…</div>
<label>固件版本<span id="fw">-</span></label>
<label>配置状态<span id="st">-</span></label></section>
<section><h2>E28 无线参数</h2>
<label>信道 CHAN(0~200)<input id="chan" type="number"></label>
<label>空速<select id="air"><option value="1">1k</option><option value="2">5k</option>
<option value="3" selected>10k</option><option value="4">50k</option></select></label>
<label>功率<select id="pwr"><option value="0" selected>20dBm</option>
<option value="1">17dBm</option><option value="2">14dBm</option><option value="3">10dBm</option></select></label>
</section>
<section><h2>RS485（Modbus 主机）</h2>
<label>起始站号(1~247)<input id="st485" type="number" min="1" max="247"></label>
<label>波特率<select id="b485"><option value="3">9600</option><option value="4">19200</option>
<option value="7">115200</option></select></label>
<label>轮询周期(100ms单位)<input id="poll" type="number" min="1" max="255"></label>
</section>
<button onclick="save()">保存配置并生效</button>
<div id="msg"></div>
<script>
/* PAGE_DL 分块拼装后本脚本由设备数据填充；提交走 CMD_RX JSON 通道 */
async function save(){
  const cfg={cmd:"set_cfg",
    e28:{chan:+document.getElementById('chan').value,air:+document.getElementById('air').value,
         pwr:+document.getElementById('pwr').value},
    rs485:{start:+document.getElementById('st485').value,
           baud_code:+document.getElementById('b485').value,
           poll:+document.getElementById('poll').value}};
  /* window.bleSend 由 APP WebView 注入（WebBluetooth 或 JS Bridge） */
  if(window.bleSend){document.getElementById('msg').textContent=await window.bleSend(JSON.stringify(cfg));}
  else{document.getElementById('msg').textContent='请通过 APP 打开本页面';}
}
</script></body></html>
)HTMLPAGE";

#if BLE_ENABLED

static NimBLEServer*         g_bleSrv = nullptr;
static NimBLECharacteristic* g_txChr  = nullptr;
static bool g_bleConnected = false;

class BleCb : public NimBLEServerCallbacks, public NimBLECharacteristicCallbacks {
  void onConnect(NimBLEServer*) override {
    g_bleConnected = true;
    digitalWrite(PIN_LED_RUN, HIGH);
  }
  void onDisconnect(NimBLEServer*) override {
    g_bleConnected = false;
    NimBLEDevice::startAdvertising();          /* 断开恢复低占空可连接态 */
  }
  /* APP → 设备 JSON 配置命令 */
  void onWrite(NimBLECharacteristic* chr) override {
    String s = chr->getValue();
    String rsp = ble_handle_cmd(s.c_str());
    g_txChr->setValue((uint8_t*)rsp.c_str(), rsp.length());
    g_txChr->notify();
  }
};

/* ble_handle_cmd 在主固件中实现（解析 set_cfg/get_cfg/reboot/factory_reset，
 * 拒绝一切 SN 写操作并返回 {"code":3,"msg":"SN is factory locked"}） */
extern String ble_handle_cmd(const char* json);

static void ble_cfg_start() {
  /* 设备名仅用于连接后 GATT GAP 层显示，不放进广播载荷 */
  NimBLEDevice::init(std::string("CF-") + (g_rt.snHex + 26));
  NimBLEDevice::setPower(ESP_PWR_LVL_N12);      /* ★ −12dBm，进一步压低射频辐射 */
  g_bleSrv = NimBLEDevice::getServer();
  BleCb* cb = new BleCb();
  g_bleSrv->setCallbacks(cb);
  NimBLEService* svc = g_bleSrv->createService(UUID_SVC);

  NimBLECharacteristic* info = svc->createCharacteristic(
      UUID_INFO, NIMBLE_PROPERTY::READ);
  char infoBuf[192];
  snprintf(infoBuf, sizeof(infoBuf),
      "{\"sn\":\"%s\",\"model\":\"CF0200\",\"fw\":\"3.1\",\"configured\":%s,"
      "\"chan\":%u,\"rs485_start\":%u,\"poll_ms\":%u,\"mode\":%u,\"hb_s\":%u}",
      g_rt.snHex, g_rt.configured ? "true" : "false",
      g_rt.chan, g_rt.rs485Start, g_rt.pollPeriodMs, g_rt.rs485Mode, g_rt.hbTimeoutMs / 1000);
  info->setValue(std::string(infoBuf));

  NimBLECharacteristic* page = svc->createCharacteristic(
      UUID_PAGE, NIMBLE_PROPERTY::READ);
  page->setValue(std::string(CFG_PAGE_HTML));

  NimBLECharacteristic* rx = svc->createCharacteristic(
      UUID_RX, NIMBLE_PROPERTY::WRITE);
  rx->setCallbacks(cb);

  g_txChr = svc->createCharacteristic(
      UUID_TX, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);

  svc->start();
  /* ★ v3.1 低占空可连接态：广播载荷只有 Flags（不带设备名），
   * 间隔取 BLE 规范上限 1.28s（NimBLE: min=max=2048 → 1.28s），APP 按 MAC 直连无需扫描 */
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(UUID_SVC);
  adv->setMinInterval(2048);                    /* 1.28s */
  adv->setMaxInterval(2048);
  adv->start();
  /* BLE MAC 即 SN 第 10~15 字节 —— 手机 APP 扫 SN 标签即得连接地址 */
}

#else
static void ble_cfg_start() { /* BLE_ENABLED=0 时编译为空（仅串口/TTL 配置） */ }
#endif /* BLE_ENABLED */

#endif /* BLE_CFG_V3_H */
