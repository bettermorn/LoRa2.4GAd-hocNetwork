#include "lora_proto.h"

namespace lora {

uint16_t crc16_modbus(const uint8_t* p, size_t n) {
  uint16_t crc = 0xFFFF;
  while (n--) {
    crc ^= *p++;
    for (int i = 0; i < 8; ++i) crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
  }
  return crc;
}

uint32_t crc32_update(uint32_t c, const uint8_t* p, size_t n) {
  while (n--) {
    c ^= *p++;
    for (int i = 0; i < 8; ++i) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return c;
}

int frame_build(uint8_t* out, size_t cap, bool mgr, const uint8_t sn[16],
                const uint8_t cmd[3], const uint8_t* payload, uint16_t plen) {
  size_t total = (size_t)FRAME_OVERHEAD + plen;
  if (cap < total) return -1;
  if (plen && !payload) return -1;
  size_t p = 0;
  memcpy(out, mgr ? HEAD_MGR : HEAD_BIZ, HEAD_LEN); p += HEAD_LEN;
  memcpy(out + p, sn, SN_LEN); p += SN_LEN;
  memcpy(out + p, cmd, CMD_LEN); p += CMD_LEN;
  out[p++] = (uint8_t)(plen >> 8);
  out[p++] = (uint8_t)(plen & 0xFF);
  if (plen) { memcpy(out + p, payload, plen); p += plen; }
  uint16_t crc = crc16_modbus(out + HEAD_LEN, p - HEAD_LEN);
  out[p++] = (uint8_t)(crc & 0xFF);
  out[p++] = (uint8_t)(crc >> 8);
  out[p++] = 0x0D;
  out[p++] = 0x0A;
  return (int)p;
}

/* ---------------- FrameParser ---------------- */
FrameParser::FrameParser(uint8_t* buf, uint16_t cap, uint16_t maxPayload)
    : crcErr(0), tailErr(0), lenErr(0), okCnt(0), buf_(buf), cap_(cap), maxPayload_(maxPayload), len_(0), consumed_(0) {}

void FrameParser::dropFront(uint16_t n) {
  if (n >= len_) { len_ = 0; return; }
  memmove(buf_, buf_ + n, len_ - n);
  len_ = (uint16_t)(len_ - n);
}

/* buf_[0..] 是否为某个帧头的（部分）前缀 */
bool FrameParser::isHeadPrefix(uint16_t at) const {
  uint16_t avail = (uint16_t)(len_ - at);
  uint16_t n = avail < HEAD_LEN ? avail : (uint16_t)HEAD_LEN;
  return memcmp(buf_ + at, HEAD_BIZ, n) == 0 || memcmp(buf_ + at, HEAD_MGR, n) == 0;
}

void FrameParser::resync() {
  while (len_ > 0 && !isHeadPrefix(0)) dropFront(1);
}

bool FrameParser::push(uint8_t c, Frame& out) {
  if (consumed_) { dropFront(consumed_); consumed_ = 0; }
  if (len_ >= cap_) dropFront(1);
  buf_[len_++] = c;
  return poll(out);
}

bool FrameParser::poll(Frame& out) {
  if (consumed_) { dropFront(consumed_); consumed_ = 0; }
  for (;;) {
    resync();
    if (len_ < HDR_LEN) return false;
    uint16_t plen = get_u16be(buf_ + HEAD_LEN + SN_LEN + CMD_LEN);
    if (plen > maxPayload_) { lenErr++; dropFront(1); continue; }
    uint16_t total = (uint16_t)(FRAME_OVERHEAD + plen);
    if (total > cap_) { lenErr++; dropFront(1); continue; }
    if (len_ < total) return false;
    if (buf_[total - 2] != 0x0D || buf_[total - 1] != 0x0A) { tailErr++; dropFront(1); continue; }
    uint16_t crcRecv = (uint16_t)(buf_[HDR_LEN + plen] | (buf_[HDR_LEN + plen + 1] << 8));
    uint16_t crcCalc = crc16_modbus(buf_ + HEAD_LEN, (size_t)(SN_LEN + CMD_LEN + LEN_LEN + plen));
    if (crcRecv != crcCalc) { crcErr++; dropFront(1); continue; }
    out.mgr = (memcmp(buf_, HEAD_MGR, HEAD_LEN) == 0);
    out.sn = buf_ + HEAD_LEN;
    out.cmd = buf_ + HEAD_LEN + SN_LEN;
    out.payload = buf_ + HDR_LEN;
    out.plen = plen;
    out.raw = buf_;
    out.rawLen = total;
    consumed_ = total;
    okCnt++;
    return true;
  }
}

/* ---------------- E28 参数 ---------------- */
void build_c0(uint8_t out[6], uint8_t addh, uint8_t addl, uint8_t chan, uint8_t air, uint8_t pwr) {
  out[0] = 0xC0; out[1] = addh; out[2] = addl;
  out[3] = make_sped(air); out[4] = chan; out[5] = make_option(pwr);
}

void normalize_c0(uint8_t c0[6]) {
  c0[0] = 0xC0;
  c0[3] = (uint8_t)((c0[3] & 0x07) | (E28_UART_CODE << 3));
  c0[5] = (uint8_t)((c0[5] & 0x03) | 0x84);
}

bool chan_valid(uint8_t chan, uint8_t air) {
  switch (air) {
    case AIR_1K: case AIR_5K: case AIR_10K: return chan <= 200;
    case AIR_50K: case AIR_100K: return chan <= 100;
    case AIR_1M: return chan <= 66;
    case AIR_2M: return chan <= 40;
    default: return false;
  }
}

float chan_to_freq(uint8_t chan, uint8_t air) {
  switch (air) {
    case AIR_50K: case AIR_100K:
      return chan <= 50 ? 2400.0f + chan * 2 : 2400.0f + (chan - 50) * 2 - 1.0f;
    case AIR_1M:
      return chan <= 33 ? 2400.0f + chan * 3 : 2400.0f + (chan - 33) * 3 - 1.5f;
    case AIR_2M:
      return chan <= 20 ? 2400.0f + chan * 5 : 2400.0f + (chan - 20) * 5 - 2.5f;
    default:
      return chan <= 100 ? 2400.0f + chan : 2400.0f + (chan - 100) - 0.5f;
  }
}

int baud_to_code(uint32_t baud) {
  for (int i = 0; i < 8; ++i) if (BAUD_TABLE[i] == baud) return i;
  return -1;
}

/* ---------------- 12B 设置/回读载荷 ---------------- */
void cfg_pack(const NodeCfg& c, uint8_t out[12]) {
  out[0] = 0xC0; out[1] = c.addh; out[2] = c.addl; out[3] = c.sped; out[4] = c.chan; out[5] = c.option;
  out[6] = c.station; out[7] = c.baudCode; out[8] = c.poll100ms; out[9] = c.cfgBaudCode;
  out[10] = c.mode; out[11] = c.hb10s;
}

bool cfg_unpack(const uint8_t in[12], NodeCfg& c) {
  if (in[0] != 0xC0 && in[0] != 0xC2) return false;
  c.addh = in[1]; c.addl = in[2]; c.sped = in[3]; c.chan = in[4]; c.option = in[5];
  c.station = in[6]; c.baudCode = in[7]; c.poll100ms = in[8]; c.cfgBaudCode = in[9];
  c.mode = in[10]; c.hb10s = in[11];
  return true;
}

uint8_t cfg_validate(const NodeCfg& c) {
  if (!chan_valid(c.chan, c.sped & 0x07)) return ST_BAD_PARAM;
  if ((c.option & 0x80) == 0) return ST_BAD_PARAM;          /* 必须定点模式 */
  if (((c.sped >> 3) & 0x07) != E28_UART_CODE) return ST_BAD_PARAM;
  if (c.baudCode > 7 || c.cfgBaudCode > 7) return ST_BAD_PARAM;
  if (c.mode > 1) return ST_BAD_PARAM;
  if (c.station < 1 || c.station > 247) return ST_BAD_PARAM;
  if (c.mode == 1 && c.poll100ms < 1) return ST_BAD_PARAM;
  return ST_OK;
}

/* ---------------- 节点表记录（32B） ---------------- */
void noderec_pack(const NodeRec& r, uint8_t out[32]) {
  memset(out, 0, NODEREC_LEN);
  memcpy(out, r.sn, 16);
  out[16] = r.slot; out[17] = r.chan; out[18] = r.air; out[19] = r.addl;
  out[20] = r.station; out[21] = r.baudCode; out[22] = r.poll100ms; out[23] = r.state;
  out[24] = r.mode; out[25] = r.hb10s; out[26] = r.pwr;
}

void noderec_unpack(const uint8_t in[32], NodeRec& r) {
  memcpy(r.sn, in, 16);
  r.slot = in[16]; r.chan = in[17]; r.air = in[18]; r.addl = in[19];
  r.station = in[20]; r.baudCode = in[21]; r.poll100ms = in[22]; r.state = in[23];
  r.mode = in[24]; r.hb10s = in[25]; r.pwr = in[26];
}

void noderec_expect(const NodeRec& r, uint8_t box, uint8_t out[12]) {
  build_c0(out, box, r.addl, r.chan, r.air, r.pwr);
  out[6] = r.station; out[7] = r.baudCode; out[8] = r.poll100ms; out[9] = 7;
  out[10] = r.mode; out[11] = r.hb10s;
}

bool noderec_empty(const NodeRec& r) {
  bool allFF = true, all00 = true;
  for (int i = 0; i < 16; ++i) { if (r.sn[i] != 0xFF) allFF = false; if (r.sn[i] != 0x00) all00 = false; }
  return allFF || all00;
}

/* ---------------- 工具 ---------------- */
void sn_to_hex(const uint8_t sn[16], char out[33]) {
  for (int i = 0; i < 16; ++i) {
    uint8_t hi = sn[i] >> 4, lo = sn[i] & 0x0F;
    out[i * 2] = (char)(hi < 10 ? '0' + hi : 'A' + hi - 10);
    out[i * 2 + 1] = (char)(lo < 10 ? '0' + lo : 'A' + lo - 10);
  }
  out[32] = 0;
}

int hex_to_bytes(const char* hex, uint8_t* out, int maxLen) {
  int n = 0, nib = -1;
  for (const char* p = hex; *p; ++p) {
    int v;
    if (*p >= '0' && *p <= '9') v = *p - '0';
    else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
    else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
    else continue;
    if (nib < 0) nib = v;
    else { if (n >= maxLen) return n; out[n++] = (uint8_t)((nib << 4) | v); nib = -1; }
  }
  return n;
}

}  // namespace lora
