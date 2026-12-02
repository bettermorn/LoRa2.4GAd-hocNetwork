/* lora_frame.js - 帧协议核心（与固件 lora_proto / 网关 protocol.py 字节级一致，规范 v3.1 §5/§6）
 * 浏览器与 Node 通用：浏览器挂 window.LoraFrame，Node 用 module.exports。
 * 帧：[帧头6B][SN16B][CMD3B][LEN2B大端][PAYLOAD][CRC16 2B小端][0D 0A]，CRC 覆盖 SN->PAYLOAD */
(function (root) {
  'use strict';
  var HEAD_BIZ = [0x41, 0x54, 0x40, 0x40, 0x26, 0x26]; /* AT@@&& */
  var HEAD_MGR = [0x41, 0x54, 0x24, 0x24, 0x26, 0x26]; /* AT$$&& */
  var HDR_LEN = 27, OVERHEAD = 31, LINK_PAYLOAD_MAX = 512;
  var TABLE_LEN = 264, NODEREC_LEN = 32, TABLE_HDR_LEN = 8, BS_SLOTS = 8;

  function asc(s) { var o = []; for (var i = 0; i < s.length; i++) o.push(s.charCodeAt(i)); return o; }
  var CMD = {
    SET: [0xE2, 0xE2, 0xE2], QUERY: [0xC1, 0xC1, 0xC1], RBCFG: [0xC0, 0xC0, 0xC0], ACK: [0xA0, 0xA0, 0xA0],
    DATAUP: [0xD0, 0xD0, 0xD0], DATADN: [0xD1, 0xD1, 0xD1], PING: asc('P11'), PONG: asc('P22'),
    RSSI: asc('R11'), RSSI_R: asc('R22'), HB: asc('H11'), HBCFG: asc('H22'),
    OTA_BEGIN: asc('F00'), OTA_DATA: asc('F11'), OTA_END: asc('F22'), OTA_ABORT: asc('F33'),
    WSN: asc('W22'), INFO: asc('I11'),
    G_TABLE: asc('G11'), G_START: asc('G22'), G_STATUS: asc('G33'), G_READTBL: asc('G44')
  };
  var ST_NAMES = { 0: '成功', 1: 'CRC错', 2: '长度错', 3: '参数非法', 4: 'E28忙', 6: '写入失败', 7: '回读失败',
    8: 'SN不符/拒绝', 9: '密码错误', 10: 'OTA序号错', 11: 'OTA Flash失败', 12: 'OTA整包校验失败' };

  function crc16(a) {
    var c = 0xFFFF;
    for (var i = 0; i < a.length; i++) { c ^= a[i]; for (var k = 0; k < 8; k++) c = (c & 1) ? ((c >>> 1) ^ 0xA001) : (c >>> 1); }
    return c & 0xFFFF;
  }
  function crc32(a) {
    var c = 0xFFFFFFFF;
    for (var i = 0; i < a.length; i++) { c ^= a[i]; for (var k = 0; k < 8; k++) c = (c >>> 1) ^ (0xEDB88320 & (0 - (c & 1))); }
    return (c ^ 0xFFFFFFFF) >>> 0;
  }
  function u32le(v) { return [v & 255, (v >>> 8) & 255, (v >>> 16) & 255, (v >>> 24) & 255]; }
  function u32be(v) { return [(v >>> 24) & 255, (v >>> 16) & 255, (v >>> 8) & 255, v & 255]; }

  function hexToBytes(h) {
    var s = String(h).replace(/0x/gi, '').replace(/[^0-9a-fA-F]/g, '');
    if (s.length % 2) throw new Error('HEX 长度必须为偶数');
    var o = []; for (var i = 0; i < s.length; i += 2) o.push(parseInt(s.substr(i, 2), 16));
    return o;
  }
  function bytesToHex(a, sep) {
    return Array.prototype.map.call(a, function (x) { return (x < 16 ? '0' : '') + x.toString(16).toUpperCase(); }).join(sep === undefined ? ' ' : sep);
  }
  function snFromHex(h) {
    var b = hexToBytes(h);
    if (b.length !== 16) throw new Error('SN 必须为 16 字节(32 位 HEX)，当前 ' + b.length + ' 字节');
    return b;
  }
  var SN_BROADCAST = new Array(16).fill(0xFF);
  function snLocate(sn) { return { box: sn[6], bs: sn[7], slot: sn[8] }; }
  function nodeAddl(bs, slot) { return (bs * 16 + slot - 1) & 0xFF; }

  function build(sn, cmd, payload, mgr) {
    payload = payload || [];
    if (sn.length !== 16 || cmd.length !== 3) throw new Error('SN/CMD 长度错误');
    if (payload.length > LINK_PAYLOAD_MAX) throw new Error('PAYLOAD 过长');
    var body = [].concat(sn, cmd, [(payload.length >> 8) & 255, payload.length & 255], payload);
    var c = crc16(body);
    return [].concat(mgr === false ? HEAD_BIZ : HEAD_MGR, body, [c & 255, c >> 8, 0x0D, 0x0A]);
  }

  function Parser(maxPayload) {
    this.buf = []; this.max = maxPayload || LINK_PAYLOAD_MAX;
    this.ok = 0; this.crcErr = 0; this.tailErr = 0; this.lenErr = 0;
  }
  Parser.prototype._head = function () {
    var b = this.buf;
    for (var i = 0; i + 6 <= b.length; i++) {
      if (b[i] !== 0x41 || b[i + 1] !== 0x54 || b[i + 4] !== 0x26 || b[i + 5] !== 0x26) continue;
      if ((b[i + 2] === 0x40 && b[i + 3] === 0x40) || (b[i + 2] === 0x24 && b[i + 3] === 0x24)) return i;
    }
    return -1;
  };
  /* 喂入字节，返回本次解出的帧数组；坏帧只丢 1 字节后重新找头，不吞后续好帧 */
  Parser.prototype.feed = function (data) {
    var out = [], b;
    for (var i = 0; i < data.length; i++) this.buf.push(data[i]);
    for (;;) {
      b = this.buf;
      var h = this._head();
      if (h < 0) { if (b.length > 5) b.splice(0, b.length - 5); break; }
      if (h > 0) b.splice(0, h);
      if (b.length < HDR_LEN) break;
      var plen = (b[25] << 8) | b[26];
      if (plen > this.max) { this.lenErr++; b.shift(); continue; }
      var total = OVERHEAD + plen;
      if (b.length < total) break;
      if (b[total - 2] !== 0x0D || b[total - 1] !== 0x0A) { this.tailErr++; b.shift(); continue; }
      var recv = b[HDR_LEN + plen] | (b[HDR_LEN + plen + 1] << 8);
      if (recv !== crc16(b.slice(6, HDR_LEN + plen))) { this.crcErr++; b.shift(); continue; }
      out.push({ mgr: b[2] === 0x24, sn: b.slice(6, 22), cmd: b.slice(22, 25), payload: b.slice(HDR_LEN, HDR_LEN + plen), raw: b.slice(0, total) });
      b.splice(0, total); this.ok++;
    }
    if (this.buf.length > 8192) this.buf.splice(0, this.buf.length - 8192);
    return out;
  };
  function cmdEq(a, b) { return a[0] === b[0] && a[1] === b[1] && a[2] === b[2]; }

  /* ---- E28 / 12B 配置 ---- */
  function makeSped(air) { return (2 << 3) | (air & 7); }      /* 串口 9600 8N1 */
  function makeOption(pwr) { return 0x84 | (pwr & 3); }        /* 定点 + 推挽 */
  function chanValid(chan, air) {
    if (air >= 1 && air <= 3) return chan >= 0 && chan <= 200;
    if (air === 4 || air === 5) return chan >= 0 && chan <= 100;
    if (air === 6) return chan >= 0 && chan <= 66;
    if (air === 7) return chan >= 0 && chan <= 40;
    return false;
  }
  function chanToFreq(chan, air) {
    if (air === 4 || air === 5) return chan <= 50 ? 2400 + chan * 2 : 2400 + (chan - 50) * 2 - 1;
    if (air === 6) return chan <= 33 ? 2400 + chan * 3 : 2400 + (chan - 33) * 3 - 1.5;
    if (air === 7) return chan <= 20 ? 2400 + chan * 5 : 2400 + (chan - 20) * 5 - 2.5;
    return chan <= 100 ? 2400 + chan : 2400 + (chan - 100) - 0.5;
  }
  /* c: {addh,addl,air,chan,pwr,station,baudCode,poll100ms,cfgBaudCode,mode,hb10s} */
  function cfgPack(c) {
    return [0xC0, c.addh, c.addl, makeSped(c.air), c.chan, makeOption(c.pwr || 0),
      c.station, c.baudCode, c.poll100ms, c.cfgBaudCode === undefined ? 7 : c.cfgBaudCode, c.mode || 0, c.hb10s === undefined ? 6 : c.hb10s];
  }
  function cfgUnpack(b) {
    if (b.length !== 12 || (b[0] !== 0xC0 && b[0] !== 0xC2)) throw new Error('12B 配置格式错误');
    return { addh: b[1], addl: b[2], air: b[3] & 7, uartCode: (b[3] >> 3) & 7, chan: b[4], option: b[5], pwr: b[5] & 3,
      station: b[6], baudCode: b[7], poll100ms: b[8], cfgBaudCode: b[9], mode: b[10], hb10s: b[11] };
  }
  function cfgValidate(c) {
    if (!chanValid(c.chan, c.air)) return '信道超出空速允许范围';
    if (c.station < 1 || c.station > 247) return '485 站号须为 1~247';
    if (c.baudCode < 0 || c.baudCode > 7) return '波特率码须为 0~7';
    if (c.mode !== 0 && c.mode !== 1) return '运行模式须为 0 或 1';
    if (c.mode === 1 && c.poll100ms < 1) return '自主轮询周期须 >= 1';
    return null;
  }

  /* ---- 节点记录 / 264B 节点表 ---- */
  function recFromRow(row) {
    var sn = snFromHex(row.sn), loc = snLocate(sn);
    if (loc.bs < 1 || loc.bs > 6 || loc.slot < 1 || loc.slot > 8) throw new Error('SN 中基站号/位号越界：bs=' + loc.bs + ' slot=' + loc.slot);
    return { sn: sn, slot: loc.slot, chan: row.chan, air: row.air === undefined ? 3 : row.air, addl: nodeAddl(loc.bs, loc.slot),
      station: row.station === undefined ? loc.slot : row.station, baudCode: row.baudCode === undefined ? 3 : row.baudCode,
      poll100ms: row.poll100ms === undefined ? 10 : row.poll100ms, state: row.state || 0, mode: row.mode || 0,
      hb10s: row.hb10s === undefined ? 6 : row.hb10s, pwr: row.pwr || 0, bs: loc.bs, box: loc.box };
  }
  function recPack(r) {
    var o = new Array(NODEREC_LEN).fill(0);
    for (var i = 0; i < 16; i++) o[i] = r.sn[i];
    o[16] = r.slot; o[17] = r.chan; o[18] = r.air; o[19] = r.addl; o[20] = r.station; o[21] = r.baudCode;
    o[22] = r.poll100ms; o[23] = r.state; o[24] = r.mode; o[25] = r.hb10s; o[26] = r.pwr;
    return o;
  }
  function recUnpack(b) {
    return { sn: b.slice(0, 16), slot: b[16], chan: b[17], air: b[18], addl: b[19], station: b[20], baudCode: b[21],
      poll100ms: b[22], state: b[23], mode: b[24], hb10s: b[25], pwr: b[26] };
  }
  function recEmpty(r) {
    var ff = true, z = true;
    for (var i = 0; i < 16; i++) { if (r.sn[i] !== 0xFF) ff = false; if (r.sn[i] !== 0) z = false; }
    return ff || z;
  }
  function tablePack(chan, air, pwr, recs) {
    if (recs.length > BS_SLOTS) throw new Error('每基站最多 8 个节点');
    var o = new Array(TABLE_LEN).fill(0);
    o[0] = chan; o[1] = air; o[2] = pwr;
    recs.forEach(function (r, i) { recPack(r).forEach(function (v, k) { o[TABLE_HDR_LEN + i * NODEREC_LEN + k] = v; }); });
    return o;
  }
  function tableUnpack(b) {
    if (b.length !== TABLE_LEN) throw new Error('节点表长度应为 264');
    var recs = [];
    for (var i = 0; i < BS_SLOTS; i++) {
      var r = recUnpack(b.slice(TABLE_HDR_LEN + i * NODEREC_LEN, TABLE_HDR_LEN + (i + 1) * NODEREC_LEN));
      if (!recEmpty(r)) recs.push(r);
    }
    return { chan: b[0], air: b[1], pwr: b[2], recs: recs };
  }

  /* ---- CSV 配置表：SN_HEX,槽位,CHAN,空速,485站号,485波特率码,轮询周期,挂载设备 ---- */
  function parseChan(s) { s = String(s).trim(); return /^0x/i.test(s) ? parseInt(s, 16) : parseInt(s, 10); }
  function parseCsv(text) {
    var rows = [], errors = [], seen = {};
    String(text).split(/\r?\n/).forEach(function (line, idx) {
      line = line.trim();
      if (!line || line[0] === '#') return;
      var f = line.split(',').map(function (x) { return x.trim(); });
      if (/^sn/i.test(f[0]) && !/^[0-9a-f]{32}$/i.test(f[0].replace(/\s/g, ''))) return; /* 表头行 */
      try {
        if (f.length < 7) throw new Error('至少需要 7 列');
        var chan = parseChan(f[2]), air = parseInt(f[3], 10);
        var row = { sn: f[0], chan: chan, air: air, station: parseInt(f[4], 10), baudCode: parseInt(f[5], 10),
          poll100ms: parseInt(f[6], 10), mount: f[7] || '' };
        [chan, air, row.station, row.baudCode, row.poll100ms].forEach(function (v) { if (isNaN(v)) throw new Error('数值列含非数字'); });
        var r = recFromRow(row);
        var msg = cfgValidate({ chan: chan, air: air, station: row.station, baudCode: row.baudCode, mode: 0, poll100ms: row.poll100ms });
        if (msg) throw new Error(msg);
        var key = r.box + '-' + r.bs + '-' + r.slot;
        if (seen[key]) throw new Error('位号重复（与第 ' + seen[key] + ' 行）');
        seen[key] = idx + 1;
        rows.push(Object.assign({}, row, { rec: r }));
      } catch (e) { errors.push({ line: idx + 1, msg: e.message }); }
    });
    return { rows: rows, errors: errors };
  }

  var api = {
    HEAD_BIZ: HEAD_BIZ, HEAD_MGR: HEAD_MGR, OVERHEAD: OVERHEAD, TABLE_LEN: TABLE_LEN, CMD: CMD, ST_NAMES: ST_NAMES,
    SN_BROADCAST: SN_BROADCAST, crc16: crc16, crc32: crc32, u32le: u32le, u32be: u32be, hexToBytes: hexToBytes,
    bytesToHex: bytesToHex, snFromHex: snFromHex, snLocate: snLocate, nodeAddl: nodeAddl, build: build, Parser: Parser,
    cmdEq: cmdEq, makeSped: makeSped, makeOption: makeOption, chanValid: chanValid, chanToFreq: chanToFreq,
    cfgPack: cfgPack, cfgUnpack: cfgUnpack, cfgValidate: cfgValidate, recFromRow: recFromRow, recPack: recPack,
    recUnpack: recUnpack, tablePack: tablePack, tableUnpack: tableUnpack, parseCsv: parseCsv
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = api; else root.LoraFrame = api;
})(typeof window !== 'undefined' ? window : this);
