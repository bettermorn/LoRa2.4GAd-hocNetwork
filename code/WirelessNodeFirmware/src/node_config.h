#ifndef NODE_CONFIG_H
#define NODE_CONFIG_H

#include <Arduino.h>
#include "lora_proto.h"

/* ESP32-WROOM-32E 仅有 UART0/1/2：
 *   UART1 -> E28（无线）
 *   UART2 -> RS485（数据口）
 *   UART0 -> TTL 配置口（与 USB 下载/日志复用，产线烧录 SN 走此口）
 * 量产固件关闭调试日志，LOG 宏为空，避免污染 TTL 配置口。 */
#ifndef NODE_DEBUG_LOG
#define NODE_DEBUG_LOG 0
#endif
#if NODE_DEBUG_LOG
#define LOG(...) Serial.printf(__VA_ARGS__)
#else
#define LOG(...) do {} while (0)
#endif

/* ---------------- 引脚 ---------------- */
#define PIN_E28_RX    16
#define PIN_E28_TX    17
#define PIN_E28_M0    25
#define PIN_E28_M1    26
#define PIN_E28_M2    27
#define PIN_E28_AUX   34

#define PIN_485_RX    18
#define PIN_485_TX    19
#define PIN_485_DE    21

/* 拨码：GPIO35/36/39 仅输入且无内部上拉，需外部 10k 上拉；4、5 脚可用内部上拉 */
#define PIN_DIP0      35
#define PIN_DIP1      36
#define PIN_DIP2      39
#define PIN_DIP3       4
#define PIN_DIP4      14

/* 5 个 LED（避开 Strapping 脚 GPIO0/2/5/12/15） */
#define PIN_LED_PWR   23
#define PIN_LED_LINK  22
#define PIN_LED_485   13
#define PIN_LED_RF    32
#define PIN_LED_RUN   33

/* Reset 按钮：5 秒内按压 5 次恢复出厂（独立按键，不占 BOOT 脚） */
#define PIN_BTN_RESET 15
#define RESET_PRESSES  5
#define RESET_WINDOW_MS 5000UL
#define BTN_DEBOUNCE_MS 30UL

/* ---------------- 串口 ---------------- */
#define CFG_BAUD_DEFAULT 115200UL
#define RS485_BAUD_DEFAULT 9600UL

/* ---------------- EEPROM 布局（A/B 双份运行配置 + 独立 SN 区） ---------------- */
#define EEPROM_SIZE     512
#define EE_SN_OFF       0x00   /* 16B SN + 2B CRC16，独立区，仅 W2 烧录可写 */
#define EE_SN_LEN       18
#define EE_CFG_A_OFF    0x40   /* 运行配置 A */
#define EE_CFG_B_OFF    0x80   /* 运行配置 B */
#define EE_CFG_SLOT_LEN 32
#define CFG_MAGIC       0x5A

/* 运行配置槽：magic(1) ver(4) cfg12(12) crc16(2) = 19B，其余补零 */
struct CfgSlot {
  uint8_t  magic;
  uint32_t version;
  uint8_t  cfg[lora::CFG_LEN];
  bool     configured;
};

/* ---------------- 拨码信道表（24 个整数 MHz 信道） ---------------- */
static const uint8_t DIP2CHAN[24] = {
  0x00, 0x02, 0x04, 0x06, 0x08, 0x0A,
  0x18, 0x1A, 0x1C, 0x1E, 0x20, 0x22,
  0x28, 0x2A, 0x2C, 0x2E, 0x30, 0x32,
  0x38, 0x3A, 0x3C, 0x3E, 0x40, 0x42
};
#define DIP_INVALID 0xFF

/* ---------------- 运行时状态 ---------------- */
struct NodeRuntime {
  uint8_t  sn[16];
  char     snHex[33];
  bool     snValid;            /* SN 非全 FF 且 CRC 正确 */
  uint8_t  box, bs, slot;      /* 从 SN[6..8] 提取 */
  lora::NodeCfg cfg;           /* 当前生效配置 */
  bool     configured;
  uint32_t cfgVersion;
  uint32_t rs485Baud;
  uint32_t hbTimeoutMs;        /* 失联心跳超时，uint32_t 防溢出（255*10s 仍可容纳） */
  uint32_t pollPeriodMs;
  uint32_t lastAirMs;          /* 最近一次收到基站帧时刻 */
  uint32_t lastHbMs;           /* 最近一次上报 H1 时刻 */
  int8_t   lastRssi, lastSnr;
  bool     linkUp;
  bool     windowActive;       /* E2 窗口 */
  uint32_t windowEndMs;
  uint32_t rxOk, txCnt, crcErr, uartOverflow, e28Busy, bootCount;
};

extern NodeRuntime g_rt;

#endif /* NODE_CONFIG_H */
