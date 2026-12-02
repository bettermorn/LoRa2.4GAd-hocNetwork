/* ble_core.js - 手机蓝牙配置核心（v3.1，规范 §10）
 * 浏览器与 Node 通用：浏览器挂 window.BleCore，Node 用 module.exports。
 * 流程：扫 SN -> 取 BLE MAC(SN 第10~15字节) -> 直连 -> DEV_INFO -> PAGE_DL 分块读 -> WebView -> CMD_RX 写 / CMD_TX Notify */
(function (root) {
  'use strict';
  var UUID = {
    SVC: '0000cf00-0000-1000-8000-00805f9b34fb',
    INFO: '0000cf01-0000-1000-8000-00805f9b34fb',
    PAGE: '0000cf02-0000-1000-8000-00805f9b34fb',
    RX: '0000cf03-0000-1000-8000-00805f9b34fb',
    TX: '0000cf04-0000-1000-8000-00805f9b34fb'
  };
  var PAGE_CHUNK = 512, PAGE_MAX = 16384, CMD_MAX = 255;

  function normalizeSn(text) {
    var s = String(text || '').replace(/0x/gi, '').replace(/[^0-9a-fA-F]/g, '').toUpperCase();
    if (s.length !== 32) throw new Error('SN 必须为 32 位 HEX（16 字节），当前 ' + s.length + ' 位');
    return s;
  }
  /* SN 第 10~15 字节 = HEX 第 20~31 位 = BLE MAC */
  function macFromSn(text) {
    var s = normalizeSn(text), h = s.substr(20, 12), out = [];
    for (var i = 0; i < 12; i += 2) out.push(h.substr(i, 2));
    return out.join(':');
  }
  function snKind(text) {
    var s = normalizeSn(text), model = s.substr(4, 4);
    return model === '0200' ? '节点' : model === '0201' ? '基站' : '未知型号 ' + model;
  }
  function isUnburned(text) { return /^F{32}$/.test(normalizeSn(text)); }

  /* 分块读取 PAGE_DL：readChunk() 返回 Promise<Uint8Array>。
   * 固件读完最后一块会回到起点，所以必须主动判定结束：块长 < PAGE_CHUNK，或已拼出 </html>，或超过上限 */
  function downloadPage(readChunk, chunk) {
    chunk = chunk || PAGE_CHUNK;
    var parts = [], total = 0;
    function step() {
      return readChunk().then(function (u8) {
        if (!u8 || u8.length === 0) return finish();
        parts.push(u8); total += u8.length;
        if (total > PAGE_MAX) throw new Error('网页超过 ' + PAGE_MAX + ' 字节上限，可能未能识别结束');
        var tail = decode(concat(parts, total));
        if (u8.length < chunk || /<\/html>\s*$/i.test(tail)) return finish();
        return step();
      });
    }
    function finish() { return decode(concat(parts, total)); }
    return step();
  }
  function concat(parts, total) {
    var o = new Uint8Array(total), p = 0;
    parts.forEach(function (a) { o.set(a, p); p += a.length; });
    return o;
  }
  function decode(u8) {
    if (typeof TextDecoder !== 'undefined') return new TextDecoder('utf-8').decode(u8);
    return Buffer.from(u8).toString('utf8');
  }
  function encode(s) {
    if (typeof TextEncoder !== 'undefined') return new TextEncoder().encode(s);
    return new Uint8Array(Buffer.from(s, 'utf8'));
  }

  /* 命令构造：字段名以固件 ble_handle 实际识别为准（start / baud_code / poll），不用规范 §10.3 的 start_station / poll_ms */
  function buildSetCfg(c) {
    var o = { cmd: 'set_cfg' };
    if (c.chan !== undefined || c.air !== undefined || c.pwr !== undefined) {
      o.e28 = {};
      if (c.chan !== undefined) o.e28.chan = int(c.chan, 0, 200, '信道');
      if (c.air !== undefined) o.e28.air = int(c.air, 1, 7, '空速');
      if (c.pwr !== undefined) o.e28.pwr = int(c.pwr, 0, 3, '功率');
    }
    if (c.start !== undefined || c.baud_code !== undefined || c.poll !== undefined) {
      o.rs485 = {};
      if (c.start !== undefined) o.rs485.start = int(c.start, 1, 247, '485 站号');
      if (c.baud_code !== undefined) o.rs485.baud_code = int(c.baud_code, 0, 7, '波特率码');
      if (c.poll !== undefined) o.rs485.poll = int(c.poll, 1, 255, '轮询周期');
    }
    return finishCmd(o);
  }
  function buildSimple(name) {
    if (['get_cfg', 'reboot', 'factory_reset'].indexOf(name) < 0) throw new Error('未知命令 ' + name);
    return finishCmd({ cmd: name });
  }
  function int(v, lo, hi, name) {
    var n = Number(v);
    if (!isFinite(n) || Math.floor(n) !== n || n < lo || n > hi) throw new Error(name + ' 须为 ' + lo + '~' + hi + ' 的整数');
    return n;
  }
  function finishCmd(o) {
    var s = JSON.stringify(o);
    if (encode(s).length > CMD_MAX) throw new Error('命令超过 ' + CMD_MAX + ' 字节（固件 BLE_CMD_MAX=256）');
    return s;
  }

  var CODE_MSG = { 0: '成功', 1: '未知命令', 3: 'SN 出厂锁定，禁止修改', 4: '设备忙或未烧录 SN' };
  /* 应答：设备 CMD_TX 返回 JSON {"code":n}；code!=0 视为失败 */
  function parseReply(text) {
    var j;
    try { j = JSON.parse(text); } catch (e) { throw new Error('应答不是合法 JSON：' + text); }
    var code = j.code === undefined ? -1 : j.code;
    return { ok: code === 0, code: code, msg: CODE_MSG[code] || j.msg || ('状态码 ' + code), data: j };
  }

  var api = { UUID: UUID, PAGE_CHUNK: PAGE_CHUNK, normalizeSn: normalizeSn, macFromSn: macFromSn, snKind: snKind,
    isUnburned: isUnburned, downloadPage: downloadPage, buildSetCfg: buildSetCfg, buildSimple: buildSimple,
    parseReply: parseReply, encode: encode, decode: decode };
  if (typeof module !== 'undefined' && module.exports) module.exports = api; else root.BleCore = api;
})(typeof window !== 'undefined' ? window : this);
