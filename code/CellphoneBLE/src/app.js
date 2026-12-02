'use strict';
var B = window.BleCore, $ = function (id) { return document.getElementById(id); };
var device = null, server = null, chars = {}, pending = null, busy = false, infoSn = null;

function log(s) { var d = $('log'); d.textContent += '[' + new Date().toTimeString().slice(0, 8) + '] ' + s + '\n'; d.scrollTop = d.scrollHeight; }
function guard(fn) { return async function () { try { await fn(); } catch (e) { log('[ERR] ' + e.message); } }; }
function setConnected(on) {
  $('btnConn').disabled = on; $('btnDisc').disabled = !on; $('btnPage').disabled = !on;
  ['btnGet', 'btnReboot', 'btnFactory'].forEach(function (id) { $(id).disabled = !on; });
  if (!on) { chars = {}; server = null; }
}

$('sn').oninput = function () {
  try { var s = $('sn').value; $('kind').textContent = B.snKind(s); $('mac').textContent = B.macFromSn(s); }
  catch (e) { $('kind').textContent = '-'; $('mac').textContent = '-'; }
};

/* ---------- 连接 ---------- */
$('btnConn').onclick = guard(async function () {
  if (!navigator.bluetooth) throw new Error('此浏览器不支持 Web Bluetooth，请使用 Android Chrome 并通过 https 或 localhost 打开');
  var sn = B.normalizeSn($('sn').value);
  if (B.isUnburned(sn)) throw new Error('SN 全 FF，设备尚未烧录 SN，请先在产线 TTL 口烧录');
  log('目标 SN=' + sn + ' MAC=' + B.macFromSn(sn));
  device = await navigator.bluetooth.requestDevice({ filters: [{ services: [B.UUID.SVC] }] });
  device.addEventListener('gattserverdisconnected', function () { log('[WARN] 蓝牙已断开'); setConnected(false); });
  server = await device.gatt.connect();
  var svc = await server.getPrimaryService(B.UUID.SVC);
  chars.info = await svc.getCharacteristic(B.UUID.INFO);
  chars.page = await svc.getCharacteristic(B.UUID.PAGE);
  chars.rx = await svc.getCharacteristic(B.UUID.RX);
  chars.tx = await svc.getCharacteristic(B.UUID.TX);
  await chars.tx.startNotifications();
  chars.tx.addEventListener('characteristicvaluechanged', onTx);
  setConnected(true);
  log('[OK] 已连接并订阅 CMD_TX');
  await readInfo(sn);
});
$('btnDisc').onclick = function () { if (device && device.gatt.connected) device.gatt.disconnect(); };

async function readInfo(expectSn) {
  var v = await chars.info.readValue();
  var j = JSON.parse(B.decode(new Uint8Array(v.buffer)));
  infoSn = (j.sn || '').toUpperCase();
  $('i-sn').textContent = infoSn || '-'; $('i-fw').textContent = j.fw || '-';
  var ok = infoSn === expectSn;
  $('i-chk').textContent = ok ? '一致' : '不一致（连到了别的设备）';
  $('i-chk').className = ok ? 'ok' : 'bad';
  $('btnPage').disabled = !ok;
  log(ok ? '[OK] DEV_INFO 的 SN 与输入一致' : '[ERR] DEV_INFO 的 SN 与输入不一致，已禁止加载配置网页，请断开后重新选择设备');
  return j;
}

/* ---------- PAGE_DL：每次 readValue 返回下一块 ---------- */
$('btnPage').onclick = guard(async function () {
  var n = 0;
  var html = await B.downloadPage(async function () { n++; var v = await chars.page.readValue(); return new Uint8Array(v.buffer); });
  log('[OK] PAGE_DL 共 ' + n + ' 块，' + B.encode(html).length + ' 字节');
  $('frame').srcdoc = html.replace(/<head>/i, '<head><script>' + bridgeScript() + '<\/script>');
});

/* iframe 在 sandbox 中，拿不到父页面函数：bleSend 通过 postMessage 桥接到父页面 */
function bridgeScript() {
  return 'window.bleSend=function(j){return new Promise(function(res){var id=Math.random().toString(36).slice(2);' +
    'function on(e){if(e.data&&e.data.bleReplyId===id){window.removeEventListener("message",on);res(e.data.text)}}' +
    'window.addEventListener("message",on);parent.postMessage({bleCmd:j,id:id},"*")})};';
}
window.addEventListener('message', function (e) {
  if (e.source !== $('frame').contentWindow || !e.data || typeof e.data.bleCmd !== 'string') return;
  sendCmd(e.data.bleCmd).then(function (text) { e.source.postMessage({ bleReplyId: e.data.id, text: text }, '*'); });
});

/* ---------- CMD_RX 写 / CMD_TX Notify：同一时刻只允许一条命令等待应答 ---------- */
function onTx(ev) {
  var text = B.decode(new Uint8Array(ev.target.value.buffer));
  log('[RX ] ' + text);
  if (pending) { var p = pending; pending = null; clearTimeout(p.timer); p.resolve(text); }
}
async function sendCmd(json) {
  if (!chars.rx) return '未连接';
  if (busy) return '上一条命令尚未应答，请稍候';
  busy = true;
  try {
    if (B.encode(json).length > 255) return '命令过长（>255 字节）';
    log('[TX ] ' + json);
    var reply = new Promise(function (resolve) {
      pending = { resolve: resolve, timer: setTimeout(function () { pending = null; resolve('{"code":-1,"msg":"应答超时"}'); }, 8000) };
    });
    await chars.rx.writeValue(B.encode(json));
    var text = await reply;
    var r = B.parseReply(text);
    $('reply').textContent = (r.ok ? '成功' : '失败：') + (r.ok ? '' : r.msg);
    $('reply').className = r.ok ? 'ok' : 'bad';
    return r.ok ? '成功' : '失败：' + r.msg;
  } catch (e) {
    log('[ERR] ' + e.message);
    return '失败：' + e.message;
  } finally { busy = false; }
}
$('btnGet').onclick = guard(async function () { var t = await sendCmd(B.buildSimple('get_cfg')); log('get_cfg：' + t); });
$('btnReboot').onclick = guard(async function () {
  if (confirm('确认重启设备？')) log('reboot：' + await sendCmd(B.buildSimple('reboot')));
});
$('btnFactory').onclick = guard(async function () {
  if (confirm('恢复出厂会清除信道与 485 配置，确认？')) log('factory_reset：' + await sendCmd(B.buildSimple('factory_reset')));
});
