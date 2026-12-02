/* =============================================================================
 * node_config_v3_1.h — 无线节点全局配置（v3.1）
 * 硬件：ESP32-WROOM-32E（3 串口 + BLE）
 *   UART1 → E28-2G4T20SX（无线口）
 *   UART2 → RS485（数据口，v3.1 默认【透传】：网关查询经节点透传给下挂设备）
 *   UART3 → TTL 配置口（有线配置/诊断 + SN 产线烧录 W2）
 * ★ v3.1 新增：Reset 按钮（5 秒内 5 次按压恢复出厂）、5 个 LED 指示灯
 * =============================================================================
 */
#ifndef NODE_CONFIG_V3_1_H
#define NODE_CONFIG_V3_1_H

#include <Arduino.h>

/* ---------------- 引脚 ---------------- */
#define PIN_E28_RX       16
#define PIN_E28_TX       17
#define PIN_E28_M0       25
#define PIN_E28_M1       26
#define PIN_E28_M2       27
#define PIN_E28_AUX      34

#define PIN_485_RX       18
#define PIN_485_TX       19
#define PIN_485_DE       21

#define PIN_CFG_RX       32      /* UART3 TTL 配置口 */
#define PIN_CFG_TX       33

#define PIN_DIP0         35
#define PIN_DIP1         36
#define PIN_DIP2         39
#define PIN_DIP3          4
#define PIN_DIP4          5

/* ---- ★ v3.1 5 个 LED 指示灯 ----
 * PWR  ：上电常亮（电源指示）
 * LINK ：与基站无线链路状态（心跳超时内收到过基站帧=亮；失联=灭）
 * RS485：485 收发时亮
 * LORA ：Lora 空口收发时闪烁
 * RUN  ：ESP32 运行周期闪烁（1Hz）
 */
#define PIN_LED_PWR      23
#define PIN_LED_LINK     22
#define PIN_LED_485      13
#define PIN_LED_RUN       2
#define PIN_LED_RF       15      /* = LORA 灯 */

/* ★ v3.1 Reset 按钮（可复用 BOOT 键 GPIO0）：5 秒内按压 5 次 → 恢复出厂 */
#define PIN_BTN_RESET     0
#define RESET_PRESSES     5
#define RESET_WINDOW_MS   5000UL

/* ---------------- 串口 ---------------- */
#define E28_BIZ_BAUD     115200
#define CFG_BAUD_DEFAULT  115200  /* TTL 配置口默认 */
#define RS485_BAUD_DEFAULT 9600

/* ---------------- EEPROM ---------------- */
#define EEPROM_SIZE       512
#define EE_OFF_SN         0x00   /* 16B 二进制 SN（出厂烧录，无线/蓝牙不可改写） */
#define EE_OFF_CHAN       0x10
#define EE_OFF_AIR        0x11
#define EE_OFF_RS485_ST   0x12   /* 485 起始站号（Modbus 主机） */
#define EE_OFF_RS485_BAUD 0x13   /* 1B 波特率码 */
#define EE_OFF_POLL       0x14   /* 轮询周期（100ms 步进，仅自主轮询模式用） */
#define EE_OFF_CFG_BAUD   0x15   /* 配置口波特率码 */
#define EE_OFF_FLAG       0x16   /* 0x5A=已配置 */
#define EE_OFF_MODE       0x17   /* ★ v3.1 运行模式：0x00=透传（默认） 0x01=自主Modbus轮询 */
#define EE_OFF_HB         0x18   /* ★ v3.1 失联心跳超时（10s 步进，0=关闭，默认 6=60s） */
#define EE_OFF_CRC        0x19

#define CFG_FLAG_DONE     0x5A

/* ---------------- 拨码（v3.0 语义） ----------------
 * 5 位拨码 0~23 → 24 个整数 MHz 信道（见下表）
 * 拨码值 24~31 或全 OFF → 拨码无效，使用 EEPROM 已存信道（半步信道只能这样配置）
 */
static const uint8_t DIP2CHAN[24] = {
  0x00, 0x02, 0x04, 0x06, 0x08, 0x0A,   /* 2400 2402 2404 2406 2408 2410 */
  0x18, 0x1A, 0x1C, 0x1E, 0x20, 0x22,   /* 2424 2426 2428 2430 2432 2434 */
  0x28, 0x2A, 0x2C, 0x2E, 0x30, 0x32,   /* 2440 2442 2444 2446 2448 2450 */
  0x38, 0x3A, 0x3C, 0x3E, 0x40, 0x42    /* 2456 2458 2460 2462 2464 2466 */
};
#define CHAN_DEFAULT      0x13           /* 2430MHz 出厂兜底 */
#define DIP_INVALID       0xFF

/* ---------------- 运行时 ---------------- */
struct NodeRuntime {
  uint8_t  sn[16];
  char     snHex[33];
  uint8_t  box, bs, node;              /* 从 SN 提取 */
  uint8_t  e28Addh, e28Addl;           /* 当前 E28 地址（出厂=FF FF） */
  uint8_t  chan;
  uint8_t  airCode;
  uint8_t  rs485Start;                 /* 485 起始站号（自主轮询模式用） */
  uint32_t rs485Baud;
  uint16_t pollPeriodMs;
  uint32_t cfgBaud;
  bool     configured;
  bool     windowActive;               /* E2 10s 窗口 */
  uint32_t windowEndMs;
  uint8_t  lastCfg[12];
  uint32_t rxOk, txCnt, crcErr;
  /* ★ v3.1 */
  uint8_t  rs485Mode;                  /* 0=透传（默认） 1=自主Modbus轮询 */
  uint16_t hbTimeoutMs;                /* 失联心跳超时（0=关闭） */
  uint32_t lastAirMs;                  /* 最近一次收到基站帧的时刻 */
  int8_t   lastRssi, lastSnr;          /* 最近一帧 RSSI/SNR（R2 上报用） */
  bool     linkUp;                     /* LINK 灯状态 */
  uint8_t  sendSlot;                   /* 485 透传上行的发送槽位序号 */
};

extern NodeRuntime g_rt;

static inline uint8_t ee_crc8(const uint8_t* p, int n) {
  uint8_t c = 0;
  for (int i = 0; i < n; ++i) c ^= p[i];
  return c;
}

/* 拨码读取：返回 0~23 或 DIP_INVALID */
static uint8_t dip_read() {
  const int pins[5] = { PIN_DIP0, PIN_DIP1, PIN_DIP2, PIN_DIP3, PIN_DIP4 };
  uint8_t v = 0;
  for (int i = 0; i < 5; ++i) v |= (digitalRead(pins[i]) == LOW ? 0 : 1) << i;
  v = (~v) & 0x1F;                     /* ON=计1 */
  if (v == 0 || v > 24) return DIP_INVALID;
  return (uint8_t)(v - 1);
}

#endif /* NODE_CONFIG_V3_H */
