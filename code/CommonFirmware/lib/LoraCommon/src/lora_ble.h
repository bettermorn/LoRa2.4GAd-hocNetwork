#ifndef LORA_BLE_H
#define LORA_BLE_H

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "lora_proto.h"

namespace lora {

#define LORA_UUID_SVC   "0000CF00-0000-1000-8000-00805F9B34FB"
#define LORA_UUID_INFO  "0000CF01-0000-1000-8000-00805F9B34FB"
#define LORA_UUID_PAGE  "0000CF02-0000-1000-8000-00805F9B34FB"
#define LORA_UUID_RX    "0000CF03-0000-1000-8000-00805F9B34FB"
#define LORA_UUID_TX    "0000CF04-0000-1000-8000-00805F9B34FB"

enum { BLE_CMD_MAX = 256, BLE_QUEUE_DEPTH = 4, BLE_PAGE_CHUNK = 512 };

struct BleCmd {
  uint16_t len;
  char json[BLE_CMD_MAX];
};

/* 主循环实现：解析 JSON 并执行，返回应答 JSON（SN 写操作必须拒绝） */
typedef String (*BleCmdHandler)(const char* json);

class BleCfg {
 public:
  /* page：配置网页 HTML（PROGMEM 常量）；info：DEV_INFO JSON 生成回调 */
  void begin(const char* devName, const char* page, String (*infoFn)(), BleCmdHandler handler) {
    page_ = page; infoFn_ = infoFn; handler_ = handler;
    q_ = xQueueCreate(BLE_QUEUE_DEPTH, sizeof(BleCmd));

    NimBLEDevice::init(devName);
    NimBLEDevice::setPower(ESP_PWR_LVL_N12);          /* -12dBm */
    srv_ = NimBLEDevice::createServer();
    srv_->setCallbacks(new SrvCb(this));
    NimBLEService* svc = srv_->createService(LORA_UUID_SVC);

    info_ = svc->createCharacteristic(LORA_UUID_INFO, NIMBLE_PROPERTY::READ);
    page_c_ = svc->createCharacteristic(LORA_UUID_PAGE, NIMBLE_PROPERTY::READ);
    page_c_->setCallbacks(new PageCb(this));
    rx_ = svc->createCharacteristic(LORA_UUID_RX, NIMBLE_PROPERTY::WRITE);
    rx_->setCallbacks(new RxCb(this));
    tx_ = svc->createCharacteristic(LORA_UUID_TX, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    svc->start();
    refreshInfo();

    /* 低占空可连接态：不放设备名，间隔 1.28s（2048×0.625ms） */
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    adv->setScanResponse(false);
    adv->setMinInterval(2048);
    adv->setMaxInterval(2048);
    adv->start();
  }

  void refreshInfo() {
    if (info_ && infoFn_) info_->setValue(std::string(infoFn_().c_str()));
  }

  /* 主循环调用：取出一条待执行命令并执行，应答经 CMD_TX Notify */
  void service() {
    if (!q_) return;
    BleCmd c;
    while (xQueueReceive(q_, &c, 0) == pdTRUE) {
      String rsp = handler_ ? handler_(c.json) : String("{\"code\":1}");
      tx_->setValue(std::string(rsp.c_str()));
      tx_->notify();
      refreshInfo();
    }
    if (restartAdv_) { restartAdv_ = false; NimBLEDevice::getAdvertising()->start(); }
  }

  bool connected() const { return connected_; }

 private:
  struct SrvCb : NimBLEServerCallbacks {
    BleCfg* o; explicit SrvCb(BleCfg* b) : o(b) {}
    void onConnect(NimBLEServer*) override { o->connected_ = true; }
    void onDisconnect(NimBLEServer*) override { o->connected_ = false; o->restartAdv_ = true; }
  };
  /* PAGE_DL 分块读：每次读取返回下一块，读完回到起点 */
  struct PageCb : NimBLECharacteristicCallbacks {
    BleCfg* o; explicit PageCb(BleCfg* b) : o(b) {}
    void onRead(NimBLECharacteristic* c) override {
      size_t total = strlen(o->page_);
      size_t n = total - o->pageOff_;
      if (n > BLE_PAGE_CHUNK) n = BLE_PAGE_CHUNK;
      c->setValue((const uint8_t*)(o->page_ + o->pageOff_), n);
      o->pageOff_ += n;
      if (o->pageOff_ >= total) o->pageOff_ = 0;
    }
  };
  /* CMD_RX 写：仅投递，不在回调里执行 */
  struct RxCb : NimBLECharacteristicCallbacks {
    BleCfg* o; explicit RxCb(BleCfg* b) : o(b) {}
    void onWrite(NimBLECharacteristic* c) override {
      std::string v = c->getValue();
      BleCmd cmd;
      cmd.len = v.size() < BLE_CMD_MAX - 1 ? (uint16_t)v.size() : (uint16_t)(BLE_CMD_MAX - 1);
      memcpy(cmd.json, v.data(), cmd.len);
      cmd.json[cmd.len] = 0;
      xQueueSend(o->q_, &cmd, 0);
    }
  };

  const char* page_ = nullptr;
  String (*infoFn_)() = nullptr;
  BleCmdHandler handler_ = nullptr;
  QueueHandle_t q_ = nullptr;
  NimBLEServer* srv_ = nullptr;
  NimBLECharacteristic *info_ = nullptr, *page_c_ = nullptr, *rx_ = nullptr, *tx_ = nullptr;
  volatile bool connected_ = false;
  volatile bool restartAdv_ = false;
  size_t pageOff_ = 0;
};

}  // namespace lora

#endif /* LORA_BLE_H */
