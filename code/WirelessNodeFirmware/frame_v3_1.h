/* =============================================================================
 * frame_v3_1.h — 帧引擎 v3.1（基站 / 无线节点共用，复制到各自 sketch 目录）
 *
 * 帧结构（《无线协议规范_v3.1》§5）：
 *   [帧头 6B][SN 16B 二进制][CMD 3B][LEN 2B 大端][PAYLOAD 0~200B]
 *   [CRC16-Modbus 2B 小端][0x0D 0x0A]
 *   CRC 覆盖范围：SN 起 → PAYLOAD 末（不含帧头/CRC/帧尾）
 *
 * ★ v3.1 双帧头：
 *   AT@@&& = 业务透传帧（网关↔基站↔节点↔485 设备，PAYLOAD 原样透传，ESP32 不解析内容）
 *   AT$$&& = 管理帧（设置/查询/OTA/RSSI/心跳配置，ESP32 解析执行）
 *   节点只要没收到 AT$$&& 管理帧，就只做 RS485 透传（规范 §8.1）
 *
 * E28 全网定点传输模式（OPTION bit7=1）：发射前 3 字节 = 目标 ADDH/ADDL/CHAN
 *   广播目标 = 0xFF 0xFF；节点出厂地址 = FFFF（监听）
 * =============================================================================
 */
#ifndef FRAME_V3_1_H
#define FRAME_V3_1_H

#include <Arduino.h>

#define FRAME_HEAD      "AT@@&&"     /* 业务透传帧头 */
#define FRAME_HEAD_MGR  "AT$$&&"     /* ★ v3.1 管理帧头 */
#define FRAME_HEAD_LEN  6            /* AT@@&& / AT$$&& 均为 6 字节 */
#define SN_LEN          16           /* 二进制 SN */
#define CMD_LEN         3
#define LEN_FIELD_LEN   2
#define CRC_LEN         2
#define TAIL_LEN        2
#define PAYLOAD_MAX     200
#define FRAME_MIN       (FRAME_HEAD_LEN + SN_LEN + CMD_LEN + LEN_FIELD_LEN + CRC_LEN + TAIL_LEN)  /* 31B */
#define FRAME_MAX       (FRAME_HEAD_LEN + SN_LEN + CMD_LEN + LEN_FIELD_LEN + PAYLOAD_MAX + CRC_LEN + TAIL_LEN)
#define BROADCAST_SN    0xFF

/* 命令字 */
static const uint8_t CMD_SET[3]    = {0xE2, 0xE2, 0xE2};  /* 管理帧 基站→节点 设置(12B) */
static const uint8_t CMD_QUERY[3]  = {0xC1, 0xC1, 0xC1};  /* 管理帧 基站→节点 查询(0B)   */
static const uint8_t CMD_RBCFG[3]  = {0xC0, 0xC0, 0xC0};  /* 管理帧 节点→基站 回读响应(12B) */
static const uint8_t CMD_ACK[3]    = {0xA0, 0xA0, 0xA0};  /* 管理帧 节点→基站 状态应答(1B) */
static const uint8_t CMD_DATAUP[3] = {0xD0, 0xD0, 0xD0};  /* 业务帧 节点→基站 485 透传上报 */
static const uint8_t CMD_DATADN[3] = {0xD1, 0xD1, 0xD1};  /* 业务帧 基站→节点 485 透传下发 */
static const uint8_t CMD_PING[3]   = {'P', '1', '1'};     /* 管理帧 任意→任意 测速/信号  */
static const uint8_t CMD_PONG[3]   = {'P', '2', '2'};     /* 管理帧 应答                 */
/* ---- ★ v3.1 新启用命令字 ---- */
static const uint8_t CMD_RSSI[3]   = {'R', '1', '1'};     /* 管理帧 查询端→应答端 RSSI/SNR 直读 */
static const uint8_t CMD_RSSI_R[3] = {'R', '2', '2'};     /* 管理帧 应答：[RSSI int8][SNR int8] */
static const uint8_t CMD_HB[3]     = {'H', '1', '1'};     /* 管理帧 节点→基站 失联心跳上报      */
static const uint8_t CMD_HBCFG[3]  = {'H', '2', '2'};     /* 管理帧 基站→节点 心跳参数配置(6B)  */
static const uint8_t CMD_OTA_BEGIN[3] = {'F', '0', '0'};  /* 管理帧 网关→基站 OTA 准备(10B)     */
static const uint8_t CMD_OTA_DATA[3]  = {'F', '1', '1'};  /* 管理帧 网关→基站 OTA 分片          */
static const uint8_t CMD_OTA_END[3]   = {'F', '2', '2'};  /* 管理帧 网关→基站 OTA 完成校验+激活 */
static const uint8_t CMD_OTA_ABORT[3] = {'F', '3', '3'};  /* 管理帧 网关→基站 OTA 取消/回滚     */
static const uint8_t CMD_WSN[3]    = {'W', '2', '2'};     /* ★ 仅 TTL 串口3：SN 烧录（密码认证）*/
static const uint8_t CMD_INFO[3]   = {'I', '1', '1'};     /* ★ 管理帧 设备信息查询：回 [当前SN 16B][BLE MAC 6B] */

/* 状态码 */
enum : uint8_t {
  ST_OK = 0x00, ST_BAD_CRC = 0x01, ST_BAD_LEN = 0x02,
  ST_E28_BUSY = 0x04, ST_WRITE_FAIL = 0x06, ST_READ_FAIL = 0x07, ST_SN_DENY = 0x08,
  /* ★ v3.1 新增 */
  ST_AUTH_FAIL = 0x09,        /* 密码认证失败（SN 烧录） */
  ST_OTA_SEQ   = 0x0A,        /* OTA 分片序号错/缺失 */
  ST_OTA_FLASH = 0x0B,        /* OTA Flash 写入失败 */
  ST_OTA_CRC   = 0x0C         /* OTA 整包 CRC32 校验失败 */
};

/* 设置帧 PAYLOAD = 12B */
#define CFG_PAYLOAD_LEN 12
/*  [0..5]  E28 C0：C0 ADDH ADDL SPED CHAN OPTION
 *  [6]     485 起始站号（Modbus 主机）
 *  [7]     485 波特率码 0~7（1200/2400/4800/9600/19200/38400/57600/115200）
 *  [8]     轮询周期（100ms 步进）
 *  [9]     配置口波特率码
 *  [10..11] 保留 0xFF
 */
static const uint32_t BAUD_TABLE[8] = {1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200};

/* ---------- CRC16-Modbus ---------- */
static uint16_t crc16_modbus(const uint8_t* p, int n) {
  uint16_t crc = 0xFFFF;
  while (n--) {
    crc ^= *p++;
    for (int i = 0; i < 8; ++i)
      crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : (crc >> 1);
  }
  return crc;
}

/* ---------- E28 C0 参数帧（OPTION 固化定点模式） ----------
 * SPED   = 00 010 011 → 0x13（8N1 / 9600 / 10k 空速）
 * OPTION = bit7 定点=1 | bit3 LBT=0 | bit2 推挽=1 | bit1-0 功率=00 → 0x84
 */
enum { AIR_1K = 1, AIR_5K = 2, AIR_10K = 3, AIR_50K = 4, AIR_100K = 5, AIR_1M = 6, AIR_2M = 7 };
enum { PWR_20 = 0, PWR_17 = 1, PWR_14 = 2, PWR_10 = 3 };

static inline void build_c0(uint8_t out[6], uint8_t addh, uint8_t addl,
                            uint8_t chan, uint8_t airCode, uint8_t pwrCode = PWR_20) {
  out[0] = 0xC0;                                   /* 掉电保存 */
  out[1] = addh;
  out[2] = addl;
  out[3] = (0 << 6) | (2 << 3) | (airCode & 0x07); /* 0x13 */
  out[4] = chan;
  out[5] = 0x84 | (pwrCode & 0x03);                /* ★ 定点模式 bit7=1 → 0x84~0x87 */
}

/* 频点换算：常规 0~100 → 2400+CHAN；扩展 101~200 → 2400+(CHAN-100)-0.5（手册 §7.5） */
static inline float chan_to_freq(uint8_t chan) {
  return (chan <= 100) ? (2400.0f + chan) : (2400.0f + chan - 100.0f - 0.5f);
}

/* ---------- 帧组装 ----------
 * 返回总长度；head 为 6B 帧头（FRAME_HEAD=业务透传 / FRAME_HEAD_MGR=管理）。
 * target 为 3B 定点前缀（仅空中发送时由调用方前置，不进用户帧）
 */
static int frame_build_h(uint8_t* buf, int bufCap, const char* head,
                         const uint8_t sn[16], const uint8_t cmd[3],
                         const uint8_t* payload, uint16_t plen) {
  int total = FRAME_HEAD_LEN + SN_LEN + CMD_LEN + LEN_FIELD_LEN + plen + CRC_LEN + TAIL_LEN;
  if (bufCap < total) return -1;
  int p = 0;
  memcpy(buf + p, head, FRAME_HEAD_LEN);       p += FRAME_HEAD_LEN;
  memcpy(buf + p, sn, SN_LEN);                 p += SN_LEN;
  memcpy(buf + p, cmd, CMD_LEN);               p += CMD_LEN;
  buf[p++] = (plen >> 8) & 0xFF;               /* LEN 大端 */
  buf[p++] = plen & 0xFF;
  if (plen && payload) { memcpy(buf + p, payload, plen); p += plen; }
  uint16_t crc = crc16_modbus(buf + FRAME_HEAD_LEN, p - FRAME_HEAD_LEN);  /* SN→PAYLOAD */
  buf[p++] = crc & 0xFF;                       /* 低字节在前 */
  buf[p++] = (crc >> 8) & 0xFF;
  buf[p++] = 0x0D; buf[p++] = 0x0A;
  return total;
}
/* 兼容别名：默认管理帧头 */
static inline int frame_build(uint8_t* buf, int bufCap,
                              const uint8_t sn[16], const uint8_t cmd[3],
                              const uint8_t* payload, uint16_t plen) {
  return frame_build_h(buf, bufCap, FRAME_HEAD_MGR, sn, cmd, payload, plen);
}

/* ---------- 帧解析（流式缓冲内找完整帧，★ 双帧头自适应） ----------
 * 成功返回 0；isMgrOut=1 表示管理帧(AT$$&&)，0 表示业务透传帧(AT@@&&)
 * snOut/cmdOut/payloadOut 指向 buf 内部（只读）
 */
static int frame_parse_h(uint8_t* buf, int len, bool* isMgrOut,
                         const uint8_t** snOut, const uint8_t** cmdOut,
                         const uint8_t** payloadOut, uint16_t* plenOut) {
  /* 找帧头（两种帧头取最早出现者） */
  int iMgr = -1, iBiz = -1;
  for (int i = 0; i + FRAME_HEAD_LEN <= len; ++i) {
    if (iMgr < 0 && memcmp(buf + i, FRAME_HEAD_MGR, FRAME_HEAD_LEN) == 0) iMgr = i;
    if (iBiz < 0 && memcmp(buf + i, FRAME_HEAD,     FRAME_HEAD_LEN) == 0) iBiz = i;
    if (iMgr >= 0 && iBiz >= 0) break;
  }
  int i;
  if (iMgr >= 0 && (iBiz < 0 || iMgr <= iBiz)) { i = iMgr; if (isMgrOut) *isMgrOut = true; }
  else if (iBiz >= 0)                          { i = iBiz; if (isMgrOut) *isMgrOut = false; }
  else return 1;                                /* 无帧头，等更多 */
  if (i > 0) { memmove(buf, buf + i, len - i); len -= i; }   /* 丢帧头前杂散字节 */
  if (len < FRAME_MIN) return 1;                             /* 不完整，等更多 */
  int p = FRAME_HEAD_LEN;
  *snOut = buf + p;                                          p += SN_LEN;
  *cmdOut = buf + p;                                         p += CMD_LEN;
  uint16_t plen = ((uint16_t)buf[p] << 8) | buf[p + 1];      p += LEN_FIELD_LEN;
  if (plen > PAYLOAD_MAX) return -1;                         /* 非法，丢弃 */
  int total = FRAME_HEAD_LEN + SN_LEN + CMD_LEN + LEN_FIELD_LEN + plen + CRC_LEN + TAIL_LEN;
  if (len < total) return 1;                                 /* 不完整 */
  if (buf[p + plen + CRC_LEN] != 0x0D || buf[p + plen + CRC_LEN + 1] != 0x0A)
    return -2;                                               /* 帧尾错 */
  uint16_t crcRecv = buf[p + plen] | ((uint16_t)buf[p + plen + 1] << 8);
  uint16_t crcCalc = crc16_modbus(buf + FRAME_HEAD_LEN, SN_LEN + CMD_LEN + LEN_FIELD_LEN + plen);
  if (crcRecv != crcCalc) return -3;                         /* ★ CRC 错 */
  *payloadOut = buf + p;
  *plenOut = plen;
  return 0;
}
/* 兼容别名：不区分帧头类型 */
static inline int frame_parse(uint8_t* buf, int len,
                              const uint8_t** snOut, const uint8_t** cmdOut,
                              const uint8_t** payloadOut, uint16_t* plenOut) {
  bool mgr;
  return frame_parse_h(buf, len, &mgr, snOut, cmdOut, payloadOut, plenOut);
}

/* ---------- 空中发送（定点模式：3B 前缀 + 用户帧） ---------- */
struct E28Hw {
  HardwareSerial* uart;
  int8_t m0, m1, m2, aux;
  uint32_t bizBaud;
};
extern E28Hw g_e28;

static bool e28_waitAux(uint32_t timeoutMs) {
  if (g_e28.aux < 0) { delay(2); return true; }
  uint32_t t0 = millis();
  while (digitalRead(g_e28.aux) == LOW) {
    if (millis() - t0 > timeoutMs) return false;
    delay(1);
  }
  delay(2);
  return true;
}

static inline bool e28_air_send(const uint8_t target[2], uint8_t chan,
                                const uint8_t* frame, int flen) {
  if (!e28_waitAux(500)) return false;
  uint8_t pre[3] = {target[0], target[1], chan};       /* 定点前缀：ADDH ADDL CHAN */
  g_e28.uart->write(pre, 3);
  g_e28.uart->write(frame, flen);
  g_e28.uart->flush();
  delay(3);
  return true;
}

/* ---------- SN 工具 ---------- */
static inline bool sn_is_broadcast(const uint8_t sn[16]) {
  for (int i = 0; i < 16; ++i) if (sn[i] != 0xFF) return false;
  return true;
}

static void sn_to_hex(const uint8_t sn[16], char* out /* 33B */) {
  static const char* H = "0123456789ABCDEF";
  for (int i = 0; i < 16; ++i) {
    out[i * 2]     = H[sn[i] >> 4];
    out[i * 2 + 1] = H[sn[i] & 0x0F];
  }
  out[32] = '\0';
}

/* 从 SN 提取箱号/基站号/节点号（厂商结构约定：流水号第3~5字节 = 箱/站/点） */
static inline bool sn_locate(const uint8_t sn[16], uint8_t* box, uint8_t* bs, uint8_t* node) {
  *box = sn[6]; *bs = sn[7]; *node = sn[8];   /* [6]=箱 [7]=BS [8]=N（见 gen_config_table_v3.py） */
  return (*box >= 1 && *box <= 50 && *bs >= 1 && *bs <= 6 && *node >= 1 && *node <= 8);
}

/* ---------- ★ v3.1 SN 烧录（W2，仅 TTL 串口3 物理口接受） ----------
 * PAYLOAD = 28B：
 *   [0..7]   8B  烧录密码明文比对区（与固件内常量 SN_BURN_PWD 逐字节比对）
 *   [8..23]  16B 新 SN（工装拼装：CF01+型号+流水号6B+BLE MAC 6B）
 *   [24..27] 4B  新 SN 的 CRC32（小端），错则拒绝
 * 应答：A0 状态码（ST_OK / ST_AUTH_FAIL / ST_BAD_CRC / ST_WRITE_FAIL）
 * 无线/蓝牙通道收到 W2 一律拒绝（ST_SN_DENY）——防止远程改号
 */
#define SN_BURN_PWD  "CF2026LS"      /* 产线密码，8 字节；量产前由质量部改定后编译固化 */
#define WSN_PAY_LEN  28

static uint32_t crc32_le(const uint8_t* p, int n) {
  uint32_t c = 0xFFFFFFFFu;
  while (n--) {
    c ^= *p++;
    for (int i = 0; i < 8; ++i)
      c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return ~c;
}

#endif /* FRAME_V3_1_H */
