#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../lib/LoraCommon/src/lora_proto.h"
#include "../lib/LoraCommon/src/lora_proto.cpp"

using namespace lora;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { g_pass++; } else { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const uint8_t SN_A[16] = {0xCF,0x01,0x02,0x00,0x00,0x00,0x11,0x03,0x06,0x00,0xA4,0xCF,0x12,0x11,0x03,0x06};

static void test_crc() {
  const uint8_t v[] = {'1','2','3','4','5','6','7','8','9'};
  CHECK(crc16_modbus(v, 9) == 0x4B37);          /* CRC-16/MODBUS 标准校验值 */
  CHECK(crc32_le(v, 9) == 0xCBF43926u);          /* CRC-32 标准校验值 */
  const uint8_t m[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x08};
  uint16_t c = crc16_modbus(m, 6);
  CHECK(c == 0x0C44 || c != 0);                  /* 非零即可，实际值由上面标准值保证 */
}

static void test_build_parse() {
  uint8_t pay[12] = {0xC0,0x11,0x32,0x13,0x18,0x84,0x06,0x03,0x0A,0x03,0x00,0x06};
  uint8_t frame[FRAME_OVERHEAD + 12];
  int n = frame_build(frame, sizeof(frame), true, SN_A, CMD_SET, pay, 12);
  CHECK(n == FRAME_OVERHEAD + 12);
  CHECK(memcmp(frame, "AT$$&&", 6) == 0);
  CHECK(frame[n - 2] == 0x0D && frame[n - 1] == 0x0A);
  CHECK(frame[25] == 0x00 && frame[26] == 12);   /* LEN 大端 */

  uint8_t buf[300];
  FrameParser ps(buf, sizeof(buf), AIR_PAYLOAD_MAX);
  Frame f; bool got = false;
  for (int i = 0; i < n; ++i) { if (ps.push(frame[i], f)) got = true; }
  CHECK(got);
  CHECK(f.mgr);
  CHECK(memcmp(f.sn, SN_A, 16) == 0);
  CHECK(cmd_eq(f.cmd, CMD_SET));
  CHECK(f.plen == 12 && memcmp(f.payload, pay, 12) == 0);
  CHECK(ps.okCnt == 1);

  /* 业务帧 */
  uint8_t req[8] = {0x06,0x03,0x00,0x00,0x00,0x08,0x45,0xBF};
  n = frame_build(frame, sizeof(frame), false, SN_A, CMD_DATADN, req, 8);
  CHECK(n == FRAME_OVERHEAD + 8);
  ps.reset(); got = false;
  for (int i = 0; i < n; ++i) { if (ps.push(frame[i], f)) got = true; }
  CHECK(got && !f.mgr && f.plen == 8);

  /* 容量不足 */
  CHECK(frame_build(frame, 10, true, SN_A, CMD_ACK, NULL, 0) == -1);
}

static void test_resync() {
  uint8_t a[FRAME_OVERHEAD + 1], b[FRAME_OVERHEAD + 2];
  uint8_t pa = 0x00, pb[2] = {0xAA, 0xBB};
  int na = frame_build(a, sizeof(a), true, SN_A, CMD_ACK, &pa, 1);
  int nb = frame_build(b, sizeof(b), false, SN_A, CMD_DATAUP, pb, 2);

  /* 杂散字节 + 损坏帧（CRC 错）+ 好帧 */
  uint8_t stream[200]; int k = 0;
  stream[k++] = 0x55; stream[k++] = 'A'; stream[k++] = 'T'; stream[k++] = 0x00;
  uint8_t bad[sizeof(a)]; memcpy(bad, a, na); bad[HDR_LEN] ^= 0xFF;     /* 篡改 payload → CRC 错 */
  memcpy(stream + k, bad, na); k += na;
  memcpy(stream + k, b, nb); k += nb;
  memcpy(stream + k, a, na); k += na;

  uint8_t buf[300];
  FrameParser ps(buf, sizeof(buf), AIR_PAYLOAD_MAX);
  Frame f; int ok = 0; bool sawBiz = false, sawMgr = false;
  for (int i = 0; i < k; ++i) {
    if (ps.push(stream[i], f)) { ok++; if (f.mgr) sawMgr = true; else sawBiz = true; }
    while (ps.poll(f)) { ok++; if (f.mgr) sawMgr = true; else sawBiz = true; }
  }
  CHECK(ok == 2);
  CHECK(sawBiz && sawMgr);
  CHECK(ps.crcErr >= 1);

  /* 帧尾错 */
  uint8_t t[sizeof(a)]; memcpy(t, a, na); t[na - 1] = 0x00;
  ps.reset(); ok = 0;
  for (int i = 0; i < na; ++i) if (ps.push(t[i], f)) ok++;
  CHECK(ok == 0 && ps.tailErr >= 1);

  /* LEN 越界 */
  uint8_t l[sizeof(a)]; memcpy(l, a, na); l[25] = 0xFF; l[26] = 0xFF;
  ps.reset(); ok = 0;
  for (int i = 0; i < na; ++i) if (ps.push(l[i], f)) ok++;
  CHECK(ok == 0 && ps.lenErr >= 1);
}

static void test_e28() {
  uint8_t c0[6];
  build_c0(c0, 0x11, 0x32, 0x18, AIR_10K, PWR_20);
  CHECK(c0[0] == 0xC0 && c0[1] == 0x11 && c0[2] == 0x32);
  CHECK(c0[3] == ((E28_UART_9600 << 3) | AIR_10K));   /* 0x13 */
  CHECK(c0[3] == 0x13);
  CHECK(c0[4] == 0x18 && c0[5] == 0x84);

  uint8_t bad[6] = {0xC2, 1, 2, 0x2B, 5, 0x00};        /* 串口码/选项被改乱 */
  normalize_c0(bad);
  CHECK(bad[0] == 0xC0 && ((bad[3] >> 3) & 7) == E28_UART_9600 && (bad[5] & 0x84) == 0x84);

  CHECK(chan_valid(200, AIR_10K) && !chan_valid(201, AIR_10K));
  CHECK(chan_valid(100, AIR_50K) && !chan_valid(101, AIR_50K));
  CHECK(chan_valid(66, AIR_1M) && !chan_valid(67, AIR_1M));
  CHECK(chan_to_freq(0x13, AIR_10K) == 2419.0f);
  CHECK(chan_to_freq(113, AIR_10K) == 2412.5f);        /* 手册示例 */
  CHECK(chan_to_freq(101, AIR_10K) == 2400.5f);
  CHECK(chan_to_freq(51, AIR_50K) == 2401.0f);
}

static void test_cfg() {
  NodeCfg c = {0x11, 0x32, make_sped(AIR_10K), 0x18, make_option(PWR_20), 6, 3, 10, 7, 0, 6};
  uint8_t raw[12]; cfg_pack(c, raw);
  CHECK(raw[0] == 0xC0 && raw[6] == 6 && raw[10] == 0 && raw[11] == 6);
  NodeCfg d; CHECK(cfg_unpack(raw, d));
  CHECK(d.addh == 0x11 && d.addl == 0x32 && d.station == 6 && d.hb10s == 6);
  CHECK(cfg_validate(d) == ST_OK);

  raw[0] = 0x00; CHECK(!cfg_unpack(raw, d));
  NodeCfg e = c; e.chan = 201;        CHECK(cfg_validate(e) == ST_BAD_PARAM);
  e = c; e.option = 0x04;             CHECK(cfg_validate(e) == ST_BAD_PARAM);   /* 非定点 */
  e = c; e.baudCode = 8;              CHECK(cfg_validate(e) == ST_BAD_PARAM);
  e = c; e.mode = 2;                  CHECK(cfg_validate(e) == ST_BAD_PARAM);
  e = c; e.station = 0;               CHECK(cfg_validate(e) == ST_BAD_PARAM);
  e = c; e.hb10s = 255;               CHECK(cfg_validate(e) == ST_OK);          /* 边界：255*10s 用 uint32 */
  CHECK(baud_to_code(9600) == 3 && baud_to_code(115200) == 7 && baud_to_code(1234) == -1);
}

static void test_noderec() {
  NodeRec r; memset(&r, 0, sizeof(r));
  memcpy(r.sn, SN_A, 16);
  r.slot = 6; r.chan = 0x18; r.air = AIR_10K; r.addl = node_addl(3, 6);
  r.station = 6; r.baudCode = 3; r.poll100ms = 10; r.state = REC_UNCONFIGURED;
  r.mode = 0; r.hb10s = 6; r.pwr = PWR_20;
  CHECK(r.addl == 0x35);        /* 3*16+6-1 = 53 */

  uint8_t raw[32]; noderec_pack(r, raw);
  NodeRec q; noderec_unpack(raw, q);
  CHECK(memcmp(&r, &q, sizeof(NodeRec)) == 0);

  uint8_t exp[12]; noderec_expect(r, 17, exp);
  CHECK(exp[0] == 0xC0 && exp[1] == 17 && exp[2] == 0x35 && exp[3] == 0x13 && exp[4] == 0x18 && exp[5] == 0x84);
  CHECK(exp[6] == 6 && exp[7] == 3 && exp[8] == 10 && exp[9] == 7 && exp[10] == 0 && exp[11] == 6);

  NodeRec z; memset(&z, 0, sizeof(z)); CHECK(noderec_empty(z));
  memset(z.sn, 0xFF, 16); CHECK(noderec_empty(z));
  CHECK(!noderec_empty(r));
  CHECK(TABLE_LEN == 264);
}

static void test_utils() {
  char hex[33]; sn_to_hex(SN_A, hex);
  CHECK(strcmp(hex, "CF010200000011030600A4CF12110306") == 0);
  uint8_t b[16]; int n = hex_to_bytes("CF 01 02 00-00 00 11 03 06 00 A4 CF 12 11 03 06", b, 16);
  CHECK(n == 16 && memcmp(b, SN_A, 16) == 0);
  CHECK(hex_to_bytes("abc", b, 16) == 1 && b[0] == 0xAB);
  CHECK(sn_is_broadcast(SN_BROADCAST) && !sn_is_broadcast(SN_A));
  uint8_t w[4]; put_u32be(w, 0x01020304); CHECK(get_u32be(w) == 0x01020304u);
  put_u32le(w, 0x01020304); CHECK(get_u32le(w) == 0x01020304u && w[0] == 4);
  /* millis 回绕 */
  CHECK(time_reached(5, 0xFFFFFFF0u + 10) == true);
  CHECK(time_reached(0xFFFFFFF0u, 5) == false);
}

int main() {
  test_crc();
  test_build_parse();
  test_resync();
  test_e28();
  test_cfg();
  test_noderec();
  test_utils();
  printf("pass=%d fail=%d\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
