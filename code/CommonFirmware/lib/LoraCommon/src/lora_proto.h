/* =============================================================================
 * lora_proto.h — Lora 2.4G 自组网 帧协议核心（v3.1 实现版，节点/基站共用）
 *
 * 纯 C++（不依赖 Arduino），可在主机上单元测试（firmware/test/test_proto.cpp）。
 * 依据《无线协议规范_v3.1》§5/§6：
 *   [帧头 6B][SN 16B][CMD 3B][LEN 2B 大端][PAYLOAD][CRC16-Modbus 2B 小端][0D 0A]
 *   CRC 覆盖：SN 起 → PAYLOAD 末
 *   帧头：AT@@&& = 业务透传帧；AT$$&& = 管理帧
 * =============================================================================
 */
#ifndef LORA_PROTO_H
#define LORA_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define LORA_FW_VER_STR "3.1.0"

namespace lora {

/* ---------------- 帧结构常量 ---------------- */
enum {
  HEAD_LEN = 6, SN_LEN = 16, CMD_LEN = 3, LEN_LEN = 2, CRC_LEN = 2, TAIL_LEN = 2,
  HDR_LEN = HEAD_LEN + SN_LEN + CMD_LEN + LEN_LEN,   /* 27：PAYLOAD 起始偏移 */
  FRAME_OVERHEAD = HDR_LEN + CRC_LEN + TAIL_LEN,     /* 31：最短帧 */
  AIR_PAYLOAD_MAX = 200,                             /* 空口（E28 单包限制，规范 §5.1） */
  LINK_PAYLOAD_MAX = 512                             /* 以太网/TTL 链路（G1/G4 节点表 264B） */
};

static const uint8_t HEAD_BIZ[6] = {'A', 'T', '@', '@', '&', '&'};
static const uint8_t HEAD_MGR[6] = {'A', 'T', '$', '$', '&', '&'};
static const uint8_t SN_BROADCAST[16] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                         0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

/* ---------------- 命令字（规范 §6） ---------------- */
static const uint8_t CMD_SET[3]       = {0xE2, 0xE2, 0xE2};
static const uint8_t CMD_QUERY[3]     = {0xC1, 0xC1, 0xC1};
static const uint8_t CMD_RBCFG[3]     = {0xC0, 0xC0, 0xC0};
static const uint8_t CMD_ACK[3]       = {0xA0, 0xA0, 0xA0};
static const uint8_t CMD_DATAUP[3]    = {0xD0, 0xD0, 0xD0};
static const uint8_t CMD_DATADN[3]    = {0xD1, 0xD1, 0xD1};
static const uint8_t CMD_PING[3]      = {'P', '1', '1'};
static const uint8_t CMD_PONG[3]      = {'P', '2', '2'};
static const uint8_t CMD_RSSI[3]      = {'R', '1', '1'};
static const uint8_t CMD_RSSI_R[3]    = {'R', '2', '2'};
static const uint8_t CMD_HB[3]        = {'H', '1', '1'};
static const uint8_t CMD_HBCFG[3]     = {'H', '2', '2'};
static const uint8_t CMD_OTA_BEGIN[3] = {'F', '0', '0'};
static const uint8_t CMD_OTA_DATA[3]  = {'F', '1', '1'};
static const uint8_t CMD_OTA_END[3]   = {'F', '2', '2'};
static const uint8_t CMD_OTA_ABORT[3] = {'F', '3', '3'};
static const uint8_t CMD_WSN[3]       = {'W', '2', '2'};
static const uint8_t CMD_INFO[3]      = {'I', '1', '1'};
/* 基站专属（网关/笔记本 ↔ 基站，链路侧管理帧） */
static const uint8_t CMD_G_TABLE[3]   = {'G', '1', '1'};   /* 下发节点表 264B          */
static const uint8_t CMD_G_START[3]   = {'G', '2', '2'};   /* 启动配置 [pipeline][force][slotMask] */
static const uint8_t CMD_G_STATUS[3]  = {'G', '3', '3'};   /* 查询进度（应答同命令字） */
static const uint8_t CMD_G_READTBL[3] = {'G', '4', '4'};   /* 读回节点表（对账）       */

/* ---------------- 状态码（规范 §6.2） ---------------- */
enum Status : uint8_t {
  ST_OK = 0x00, ST_BAD_CRC = 0x01, ST_BAD_LEN = 0x02, ST_BAD_PARAM = 0x03,
  ST_E28_BUSY = 0x04, ST_WRITE_FAIL = 0x06, ST_READ_FAIL = 0x07, ST_SN_DENY = 0x08,
  ST_AUTH_FAIL = 0x09, ST_OTA_SEQ = 0x0A, ST_OTA_FLASH = 0x0B, ST_OTA_CRC = 0x0C
};

inline bool cmd_eq(const uint8_t* a, const uint8_t* b) { return memcmp(a, b, 3) == 0; }

/* ---------------- 校验 ---------------- */
uint16_t crc16_modbus(const uint8_t* p, size_t n);
uint32_t crc32_update(uint32_t crc, const uint8_t* p, size_t n);   /* 初值 0xFFFFFFFF，未取反 */
inline uint32_t crc32_le(const uint8_t* p, size_t n) { return ~crc32_update(0xFFFFFFFFu, p, n); }

/* ---------------- 帧组装：返回帧总长；cap 不足返回 -1 ---------------- */
int frame_build(uint8_t* out, size_t cap, bool mgr, const uint8_t sn[16],
                const uint8_t cmd[3], const uint8_t* payload, uint16_t plen);

/* ---------------- 流式解析 ---------------- */
struct Frame {
  bool mgr;
  const uint8_t* sn;
  const uint8_t* cmd;
  const uint8_t* payload;
  uint16_t plen;
  const uint8_t* raw;      /* 整帧原始字节（原样转发用） */
  uint16_t rawLen;
};

/* 逐字节喂入 push()；有完整有效帧时返回 true（out 内指针在下一次 push/poll 前有效）。
 * 坏帧（LEN 越界/帧尾错/CRC 错）只丢 1 字节后重新找帧头，不吞后续好帧；
 * 读完一批字节后应 while(poll(f)) 取出缓冲内残留的完整帧。 */
class FrameParser {
 public:
  FrameParser(uint8_t* buf, uint16_t cap, uint16_t maxPayload);
  bool push(uint8_t c, Frame& out);
  bool poll(Frame& out);
  void reset() { len_ = 0; consumed_ = 0; }
  uint32_t crcErr, tailErr, lenErr, okCnt;

 private:
  bool isHeadPrefix(uint16_t at) const;
  void dropFront(uint16_t n);
  void resync();
  uint8_t* buf_;
  uint16_t cap_, maxPayload_, len_, consumed_;
};

/* ---------------- E28 参数（手册 §7.5） ---------------- */
enum { AIR_AUTO = 0, AIR_1K = 1, AIR_5K = 2, AIR_10K = 3, AIR_50K = 4, AIR_100K = 5, AIR_1M = 6, AIR_2M = 7 };
enum { PWR_20 = 0, PWR_17 = 1, PWR_14 = 2, PWR_10 = 3 };
enum { E28_UART_1200 = 0, E28_UART_4800 = 1, E28_UART_9600 = 2, E28_UART_19200 = 3,
       E28_UART_57600 = 4, E28_UART_115200 = 5 };
/* ★ 实现修正：模块串口全网统一 9600 8N1（=配置模式固定波特率，免切换，且 MCU 侧一致） */
#define E28_UART_CODE lora::E28_UART_9600
#define E28_UART_BAUD 9600UL
#define CHAN_FACTORY  0x13

inline uint8_t make_sped(uint8_t air) { return (uint8_t)((E28_UART_CODE << 3) | (air & 0x07)); }
inline uint8_t make_option(uint8_t pwr) { return (uint8_t)(0x80 | 0x04 | (pwr & 0x03)); } /* 定点+推挽，LBT 关 */
void build_c0(uint8_t out[6], uint8_t addh, uint8_t addl, uint8_t chan, uint8_t air, uint8_t pwr);
/* 强制项归一化：HEAD=C0、SPED 串口=9600/8N1、OPTION 定点+推挽（防止误配导致模块"失联"） */
void normalize_c0(uint8_t c0[6]);
bool chan_valid(uint8_t chan, uint8_t air);
float chan_to_freq(uint8_t chan, uint8_t air);

/* ---------------- 12B 设置/回读载荷（规范 §6.1） ---------------- */
enum { CFG_LEN = 12 };
static const uint32_t BAUD_TABLE[8] = {1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200};
inline uint32_t baud_from_code(uint8_t c) { return BAUD_TABLE[c & 0x07]; }
int baud_to_code(uint32_t baud);   /* 不在表中返回 -1 */

struct NodeCfg {
  uint8_t addh, addl, sped, chan, option;
  uint8_t station;      /* [6]  节点自身 485 站号 N */
  uint8_t baudCode;     /* [7]  485 波特率码 */
  uint8_t poll100ms;    /* [8]  自主轮询周期（100ms） */
  uint8_t cfgBaudCode;  /* [9]  配置口波特率码 */
  uint8_t mode;         /* [10] 0=透传 1=自主轮询 */
  uint8_t hb10s;        /* [11] 失联心跳超时（10s，0=关） */
};
void cfg_pack(const NodeCfg& c, uint8_t out[12]);
bool cfg_unpack(const uint8_t in[12], NodeCfg& c);
uint8_t cfg_validate(const NodeCfg& c);     /* ST_OK / ST_BAD_PARAM */

/* ---------------- 基站节点表（G1/G4 线上格式） ----------------
 * 表 = [hdr 8B: chan, air, pwr, rsv×5] + 8 × NodeRec(32B) = 264B */
enum { NODEREC_LEN = 32, BS_SLOTS = 8, TABLE_HDR_LEN = 8,
       TABLE_LEN = TABLE_HDR_LEN + BS_SLOTS * NODEREC_LEN };
enum { REC_UNCONFIGURED = 0, REC_CONFIGURED = 1, REC_DISABLED = 2 };
struct NodeRec {
  uint8_t sn[16];
  uint8_t slot;        /* 1~8 */
  uint8_t chan;
  uint8_t air;
  uint8_t addl;        /* BS×16 + slot − 1 */
  uint8_t station;
  uint8_t baudCode;
  uint8_t poll100ms;
  uint8_t state;
  uint8_t mode;
  uint8_t hb10s;
  uint8_t pwr;
};
void noderec_pack(const NodeRec& r, uint8_t out[32]);
void noderec_unpack(const uint8_t in[32], NodeRec& r);
void noderec_expect(const NodeRec& r, uint8_t box, uint8_t out[12]);
bool noderec_empty(const NodeRec& r);

/* ---------------- 工具 ---------------- */
inline bool sn_is_broadcast(const uint8_t sn[16]) { return memcmp(sn, SN_BROADCAST, 16) == 0; }
void sn_to_hex(const uint8_t sn[16], char out[33]);
int hex_to_bytes(const char* hex, uint8_t* out, int maxLen);
inline uint8_t node_addl(uint8_t bs, uint8_t slot) { return (uint8_t)(bs * 16 + slot - 1); }
inline void put_u32be(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
inline void put_u32le(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
inline uint32_t get_u32be(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
inline uint32_t get_u32le(const uint8_t* p) { return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0]; }
inline uint16_t get_u16be(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
/* millis() 回绕安全的到期判断 */
inline bool time_reached(uint32_t now, uint32_t deadline) { return (int32_t)(now - deadline) >= 0; }

}  // namespace lora

#endif /* LORA_PROTO_H */
