'use strict';
var F = window.LoraFrame, $ = function (id) { return document.getElementById(id); };
var port = null, reader = null, writer = null, parser = new F.Parser(), waiters = [], stopFlag = false, tbl = [];
var ALL_FF = 'FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF';

function log(s) { var t = new Date().toTimeString().slice(0, 8), d = $('log'); d.textContent += '[' + t + '] ' + s + '\n'; d.scrollTop = d.scrollHeight; }
document.querySelectorAll('nav button').forEach(function (b) {
  b.onclick = function () {
    document.querySelectorAll('nav button,.page').forEach(function (x) { x.classList.remove('on'); });
    b.classList.add('on'); $(b.dataset.p).classList.add('on');
  };
});
$('btnClearLog').onclick = function () { $('log').textContent = ''; };

/* ---------- 串口 ---------- */
function setConn(on) {
  $('cst').textContent = on ? '已连接 ' + $('baud').value : '未连接';
  $('btnConn').disabled = on; $('btnDisc').disabled = !on;
}
$('btnConn').onclick = async function () {
  if (!('serial' in navigator)) { log('[ERR] 此浏览器不支持 Web Serial，请使用 Chrome/Edge 89 及以上，并通过 https 或 localhost 打开'); return; }
  try {
    port = await navigator.serial.requestPort();
    await port.open({ baudRate: parseInt($('baud').value, 10), dataBits: 8, stopBits: 1, parity: 'none' });
    parser = new F.Parser(); writer = port.writable.getWriter();
    setConn(true); log('[OK] 串口已连接'); readLoop();
  } catch (e) { log('[ERR] 连接失败：' + e.message); port = null; }
};
$('btnDisc').onclick = async function () {
  try {
    if (reader) await reader.cancel();
    if (writer) { writer.releaseLock(); writer = null; }
    if (port) await port.close();
  } catch (e) { log('[WARN] 断开：' + e.message); }
  port = null; setConn(false); log('[OK] 已断开');
};
async function readLoop() {
  while (port && port.readable) {
    reader = port.readable.getReader();
    try {
      for (;;) {
        var r = await reader.read();
        if (r.done) break;
        if (r.value) onBytes(Array.from(r.value));
      }
    } catch (e) { log('[WARN] 串口读取中断：' + e.message); }
    finally { reader.releaseLock(); reader = null; }
    if (!port || !port.readable) break;
  }
}
function onBytes(bytes) {
  parser.feed(bytes).forEach(function (fr) {
    log('[RX ] ' + (fr.mgr ? 'AT$$&&' : 'AT@@&&') + ' SN=' + F.bytesToHex(fr.sn, '') + ' CMD=' + F.bytesToHex(fr.cmd, '') + ' PAY=' + F.bytesToHex(fr.payload));
    for (var i = 0; i < waiters.length; i++) {
      var w = waiters[i];
      if (w.match(fr)) { waiters.splice(i, 1); w.resolve(fr); return; }
    }
  });
}
async function sendRaw(bytes) {
  if (!port || !writer) throw new Error('未连接串口');
  log('[TX ] ' + F.bytesToHex(bytes));
  await writer.write(new Uint8Array(bytes));
}
/* 发送并等待命令字匹配的应答；sn 为 null 时不比对 SN；超时返回 null */
function request(raw, cmds, sn, ms) {
  return new Promise(function (resolve, reject) {
    var timer = null;
    var w = {
      match: function (fr) {
        return cmds.some(function (c) { return F.cmdEq(fr.cmd, c); }) &&
          (!sn || fr.sn.every(function (v, i) { return v === sn[i]; }));
      },
      resolve: function (v) { clearTimeout(timer); resolve(v); }
    };
    waiters.push(w);
    timer = setTimeout(function () {
      var i = waiters.indexOf(w); if (i >= 0) waiters.splice(i, 1);
      resolve(null);
    }, ms);
    sendRaw(raw).catch(function (e) {
      clearTimeout(timer);
      var i = waiters.indexOf(w); if (i >= 0) waiters.splice(i, 1);
      reject(e);
    });
  });
}
function tsn() { return F.snFromHex($('tsn').value); }
function tms() { return parseInt($('tout').value, 10) || 3000; }
function stName(fr) { return fr ? (F.ST_NAMES[fr.payload[0]] || ('状态码 ' + fr.payload[0])) : '无应答(超时)'; }
function isOk(fr) { return !!fr && fr.payload.length >= 1 && fr.payload[0] === 0; }
function guard(fn) { return async function () { try { await fn(); } catch (e) { log('[ERR] ' + e.message); } }; }

/* ---------- 设备操作 ---------- */
$('btnI1').onclick = guard(async function () {
  var fr = await request(F.build(F.SN_BROADCAST, F.CMD.INFO, [], true), [F.CMD.INFO], null, tms());
  if (!fr || fr.payload.length !== 22) { log('[ERR] I1 无应答或格式错误'); return; }
  $('curSn').value = F.bytesToHex(fr.payload.slice(0, 16), '');
  $('curMac').value = F.bytesToHex(fr.payload.slice(16, 22), '');
  log('[OK] I1：SN=' + $('curSn').value + ' MAC=' + $('curMac').value + '（SN 全 FF 表示未烧录）');
});
$('btnBurn').onclick = guard(async function () {
  var mac = F.hexToBytes($('curMac').value || ''), ser = F.hexToBytes($('serial').value || '');
  if (mac.length !== 6) throw new Error('请先点“读设备信息”获取 BLE MAC');
  if (ser.length !== 6) throw new Error('流水号必须为 6 字节 HEX（MES 发码）');
  var pw = $('pwd').value;
  if (!pw) throw new Error('请输入烧录密码');
  var sn = [0xCF, 0x01].concat(F.hexToBytes($('model').value), ser, mac);
  var pb = Array.from(new TextEncoder().encode(pw)).slice(0, 8);
  while (pb.length < 8) pb.push(0);
  var payload = pb.concat(sn, F.u32le(F.crc32(sn)));
  if (!confirm('确认将 SN ' + F.bytesToHex(sn, '') + ' 烧录到当前设备？烧录后不可通过无线/蓝牙修改。')) return;
  $('burnMsg').textContent = '烧录中…';
  var fr = await request(F.build(F.SN_BROADCAST, F.CMD.WSN, payload, true), [F.CMD.ACK], null, tms());
  var ok = isOk(fr);
  $('burnMsg').textContent = (ok ? '成功：' : '失败：') + stName(fr) + (ok ? '，设备将重启，请再读设备信息核对' : '');
  $('burnMsg').className = ok ? 'ok' : 'bad';
  log('[W2] ' + stName(fr));
});
$('btnRead4').onclick = guard(async function () {
  var sn = tsn();
  var fr = await request(F.build(sn, F.CMD.G_READTBL, [], true), [F.CMD.G_READTBL], sn, tms());
  if (!fr) { log('[ERR] G4 无应答'); return; }
  var t = F.tableUnpack(fr.payload);
  $('g4out').textContent = '信道 0x' + t.chan.toString(16).toUpperCase() + '（' + F.chanToFreq(t.chan, t.air) + ' MHz），节点 ' + t.recs.length + ' 条：' +
    t.recs.map(function (r) { return 'N' + r.slot + '/addl=' + r.addl.toString(16).toUpperCase() + '/状态' + r.state; }).join('；');
  log('[OK] G4 读回节点表 ' + t.recs.length + ' 条');
});
$('btnStart').onclick = guard(async function () {
  var sn = tsn(), fr = await request(F.build(sn, F.CMD.G_START, [1, 0], true), [F.CMD.ACK], sn, tms());
  log('[G2] ' + stName(fr));
});
$('btnProg').onclick = guard(async function () {
  var sn = tsn(), fr = await request(F.build(sn, F.CMD.G_STATUS, [], true), [F.CMD.G_STATUS], sn, tms());
  if (!fr || fr.payload.length !== 4) { log('[ERR] G3 无应答'); return; }
  log('[G3] 运行=' + fr.payload[0] + ' OK=' + fr.payload[1] + ' FAIL=' + fr.payload[2] + ' OTA状态=' + fr.payload[3]);
});

/* ---------- 配置表 ---------- */
function renderTable() {
  var tb = $('ctbl');
  tb.innerHTML = '<tr><th>SN</th><th>基站</th><th>位号</th><th>E28 地址</th><th>CHAN</th><th>频点</th><th>485站号</th><th>挂载</th></tr>';
  tbl.forEach(function (r) {
    var tr = document.createElement('tr'), x = r.rec;
    [F.bytesToHex(x.sn, ''), 'BS' + x.bs, 'N' + x.slot, F.bytesToHex([x.box, x.addl], ' '),
      '0x' + x.chan.toString(16).toUpperCase(), F.chanToFreq(x.chan, x.air) + ' MHz', x.station, r.mount].forEach(function (v) {
      var td = document.createElement('td'); td.textContent = v; tr.appendChild(td);
    });
    tb.appendChild(tr);
  });
}
$('btnParse').onclick = function () {
  var r = F.parseCsv($('csv').value);
  tbl = r.rows; renderTable();
  $('csvst').textContent = ' 有效 ' + r.rows.length + ' 条，错误 ' + r.errors.length + ' 条';
  $('csverr').textContent = r.errors.map(function (e) { return '第 ' + e.line + ' 行：' + e.msg; }).join('\n');
  log('配置表解析：有效 ' + r.rows.length + '，错误 ' + r.errors.length);
};
$('btnFile').onclick = function () { $('fileIn').click(); };
$('fileIn').onchange = function () {
  var f = $('fileIn').files[0]; if (!f) return;
  var rd = new FileReader();
  rd.onload = function () { $('csv').value = rd.result; $('btnParse').click(); };
  rd.readAsText(f);
};

/* ---------- 批量配置 ---------- */
function bsSn(box, bs) { return [0xCF, 0x01, 0x02, 0x01, 0, 0, box, bs, 0, 0, 0, 0, 0, 0, 0, 0]; }
function sleep(ms) { return new Promise(function (r) { setTimeout(r, ms); }); }
$('btnStop').onclick = function () { stopFlag = true; $('bst').textContent = '正在停止…'; };
$('btnBatch').onclick = guard(async function () {
  if (!tbl.length) throw new Error('请先在“配置表”页解析配置表');
  var groups = {};
  tbl.forEach(function (r) {
    var k = r.rec.box + '-' + r.rec.bs;
    (groups[k] = groups[k] || { box: r.rec.box, bs: r.rec.bs, recs: [] }).recs.push(r.rec);
  });
  var keys = Object.keys(groups).sort(); stopFlag = false;
  var tb = $('btb'); tb.innerHTML = '';
  var rows = {};
  keys.forEach(function (k) {
    var g = groups[k], tr = document.createElement('tr');
    tr.innerHTML = '<td>B' + g.box + '-BS' + g.bs + '</td><td>' + g.recs.length + '</td><td>—</td><td>—</td><td>—</td>';
    tb.appendChild(tr); rows[k] = tr;
  });
  var manual = $('tsn').value.replace(/\s/g, '').toUpperCase();
  var useManual = manual !== ALL_FF && keys.length === 1;
  for (var i = 0; i < keys.length && !stopFlag; i++) {
    var g = groups[keys[i]], c = rows[keys[i]].children;
    var sn = useManual ? F.snFromHex(manual) : bsSn(g.box, g.bs);
    try {
      var first = g.recs[0];
      var t = F.tablePack(first.chan, first.air, first.pwr, g.recs);
      $('bst').textContent = '处理 B' + g.box + '-BS' + g.bs + '…';
      var a1 = await request(F.build(sn, F.CMD.G_TABLE, t, true), [F.CMD.ACK], sn, tms());
      c[2].textContent = stName(a1); c[2].className = isOk(a1) ? 'ok' : 'bad';
      if (!isOk(a1)) continue;
      var a2 = await request(F.build(sn, F.CMD.G_START, [1, 0], true), [F.CMD.ACK], sn, tms());
      c[3].textContent = stName(a2); c[3].className = isOk(a2) ? 'ok' : 'bad';
      if (!isOk(a2)) continue;
      for (var n = 0; n < 40 && !stopFlag; n++) {
        await sleep(1500);
        var p = await request(F.build(sn, F.CMD.G_STATUS, [], true), [F.CMD.G_STATUS], sn, tms());
        if (p && p.payload.length === 4) {
          c[4].textContent = p.payload[1] + ' / ' + p.payload[2] + (p.payload[0] ? '（进行中）' : '（完成）');
          if (!p.payload[0]) break;
        }
      }
    } catch (e) {
      c[2].textContent = '异常：' + e.message; c[2].className = 'bad';
    }
  }
  $('bst').textContent = stopFlag ? '已停止' : '全部处理完成';
});

/* ---------- 帧构造器 ---------- */
function buildFromForm() {
  var sn = F.snFromHex($('fsn').value), cmd = F.hexToBytes($('fcmd').value);
  var pay = $('fpay').value.trim() ? F.hexToBytes($('fpay').value) : [];
  return { sn: sn, cmd: cmd, raw: F.build(sn, cmd, pay, $('fhead').value === 'mgr') };
}
$('btnBuild').onclick = guard(async function () {
  var f = buildFromForm();
  $('fout').textContent = F.bytesToHex(f.raw) + '（共 ' + f.raw.length + ' 字节）';
});
$('btnSend').onclick = guard(async function () {
  var f = buildFromForm();
  $('fout').textContent = F.bytesToHex(f.raw);
  var fr = await request(f.raw, [f.cmd, F.CMD.ACK, F.CMD.RBCFG, F.CMD.PONG, F.CMD.RSSI_R], null, tms());
  log(fr ? '[OK] 收到应答 CMD=' + F.bytesToHex(fr.cmd, '') : '[WARN] 无应答(超时)');
});

/* ---------- 链路测试 ---------- */
$('btnPing').onclick = guard(async function () {
  var sn = tsn(), n = parseInt($('pcnt').value, 10) || 20, to = parseInt($('ptout').value, 10) || 2000;
  var got = 0, sum = 0, max = 0;
  stopFlag = false;
  for (var i = 0; i < n && !stopFlag; i++) {
    var t0 = performance.now();
    var fr = await request(F.build(sn, F.CMD.PING, [i & 255], true), [F.CMD.PONG], null, to);
    if (fr) { var d = performance.now() - t0; got++; sum += d; if (d > max) max = d; }
    $('r-cnt').textContent = (i + 1) + ' / ' + got;
  }
  var sent = $('r-cnt').textContent.split(' / ')[0] * 1 || n;
  $('r-rtt').textContent = got ? (sum / got).toFixed(0) + ' ms' : '—';
  $('r-max').textContent = got ? max.toFixed(0) + ' ms' : '—';
  var loss = ((sent - got) * 100 / sent);
  $('r-loss').textContent = loss.toFixed(1) + ' %' + (loss < 1 ? '（达标）' : '（未达标）');
  log('[PING] 发送 ' + sent + '，收到 ' + got);
});
$('btnRssi').onclick = guard(async function () {
  var sn = tsn(), fr = await request(F.build(sn, F.CMD.RSSI, [], true), [F.CMD.RSSI_R], null, tms());
  if (!fr || fr.payload.length !== 2) { $('r-rssi').textContent = '无应答'; return; }
  var rssi = fr.payload[0] > 127 ? fr.payload[0] - 256 : fr.payload[0];
  var snr = fr.payload[1] > 127 ? fr.payload[1] - 256 : fr.payload[1];
  $('r-rssi').textContent = (rssi === -128 ? '未知' : rssi + ' dBm') + ' / ' + (rssi === -128 ? '未知' : snr + ' dB');
});
