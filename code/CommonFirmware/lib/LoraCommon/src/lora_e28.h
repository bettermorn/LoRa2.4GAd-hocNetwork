#ifndef LORA_E28_H
#define LORA_E28_H

#include <Arduino.h>
#include "lora_proto.h"

namespace lora {

/* E28-2G4TxxSX 驱动（手册 §6~§7）
 * 传输模式 M2M1M0 = 1 0 0；配置模式 = 1 1 1；M2=0 为低功耗，禁止使用。
 * 模块串口全网统一 9600 8N1，配置模式与传输模式无需切换波特率。 */
class E28 {
 public:
  E28(HardwareSerial& u, int m0, int m1, int m2, int aux)
      : u_(u), m0_(m0), m1_(m1), m2_(m2), aux_(aux), cfgMode_(false) {}

  void begin(int rx, int tx) {
    pinMode(m0_, OUTPUT); pinMode(m1_, OUTPUT); pinMode(m2_, OUTPUT);
    if (aux_ >= 0) pinMode(aux_, INPUT);
    u_.begin(E28_UART_BAUD, SERIAL_8N1, rx, tx);
    setMode(false);
  }

  /* AUX 高电平后再等 2ms 才算就绪（手册 §5.6/§6.1） */
  bool waitAux(uint32_t ms) {
    if (aux_ < 0) { delay(2); return true; }
    uint32_t t0 = millis();
    while (digitalRead(aux_) == LOW) {
      if ((uint32_t)(millis() - t0) > ms) return false;
      delay(1);
    }
    delay(2);
    return true;
  }

  bool setMode(bool cfg) {
    if (!waitAux(500)) return false;
    digitalWrite(m2_, HIGH);
    digitalWrite(m1_, cfg ? HIGH : LOW);
    digitalWrite(m0_, cfg ? HIGH : LOW);
    delay(20);
    cfgMode_ = cfg;
    return waitAux(500);
  }

  /* C1C1C1 读回 6 字节参数 */
  bool readConfig(uint8_t out6[6]) {
    if (!setMode(true)) { setMode(false); return false; }
    while (u_.available()) u_.read();
    const uint8_t c1[3] = {0xC1, 0xC1, 0xC1};
    u_.write(c1, 3); u_.flush();
    uint32_t t0 = millis(); uint8_t n = 0;
    while (n < 6 && (uint32_t)(millis() - t0) < 500) {
      if (u_.available()) out6[n++] = (uint8_t)u_.read(); else delay(1);
    }
    setMode(false);
    return n == 6 && out6[0] == 0xC0;
  }

  /* C0 写参数（掉电保存）；写入前强制归一化，防止把模块配失联 */
  bool writeConfig(const uint8_t c0in[6]) {
    uint8_t c0[6]; memcpy(c0, c0in, 6); normalize_c0(c0);
    if (!setMode(true)) { setMode(false); return false; }
    while (u_.available()) u_.read();
    u_.write(c0, 6); u_.flush();
    delay(100);
    while (u_.available()) u_.read();
    return setMode(false);
  }

  /* E2E2E2：传输模式下开 10s 配置窗口，其间可用 C0 改参（手册 §7 指令6） */
  bool openWindow() {
    if (!setMode(false)) return false;
    const uint8_t e2[3] = {0xE2, 0xE2, 0xE2};
    u_.write(e2, 3); u_.flush();
    delay(50);
    return true;
  }

  /* 定点发送：[ADDH][ADDL][CHAN] + 用户帧 */
  bool airSend(uint8_t addh, uint8_t addl, uint8_t chan, const uint8_t* frame, size_t len) {
    if (cfgMode_ && !setMode(false)) return false;
    if (!waitAux(500)) return false;
    uint8_t pre[3] = {addh, addl, chan};
    u_.write(pre, 3);
    u_.write(frame, len);
    u_.flush();
    return true;
  }

  int available() { return u_.available(); }
  int read() { return u_.read(); }
  HardwareSerial& serial() { return u_; }
  bool inConfigMode() const { return cfgMode_; }

 private:
  HardwareSerial& u_;
  int m0_, m1_, m2_, aux_;
  bool cfgMode_;
};

}  // namespace lora

#endif /* LORA_E28_H */
