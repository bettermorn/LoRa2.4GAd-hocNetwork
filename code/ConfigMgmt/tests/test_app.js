const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const F = require('../src/lora_frame.js');

let pass = 0;
const tests = [];
function t(name, fn) { tests.push([name, fn]); }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const BS_SN = [0xCF, 0x01, 0x02, 0x01, 0, 0, 17, 3, 0, 0, 0, 0, 0, 0, 0, 0];
const NODE_SN = [0xCF, 1, 2, 0, 0, 0, 17, 3, 6, 0, 0xA4, 0xCF, 0x12, 17, 3, 6];

function makeEnv(deviceFn) {
  const els = {};
  const mk = (id) => {
    if (!els[id]) {
      els[id] = { id, value: '', textContent: '', innerHTML: '', className: '', disabled: false, dataset: {}, children: [],
        classList: { add() {}, remove() {} }, appendChild(c) { this.children.push(c); }, click() {}, scrollTop: 0, scrollHeight: 0 };
    }
    return els[id];
  };
  const defaults = { baud: '115200', tsn: 'FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF', tout: '300', pcnt: '3', ptout: '200', fhead: 'mgr',
    fsn: 'FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF', fcmd: 'C1C1C1', fpay: '', csv: '' };
  Object.keys(defaults).forEach((k) => { mk(k).value = defaults[k]; });
  const document = {
    getElementById: mk,
    querySelectorAll: () => ({ forEach() {} }),
    createElement: () => {
      const el = { children: [], appendChild(c) { this.children.push(c); }, textContent: '', className: '', _html: '' };
      Object.defineProperty(el, 'innerHTML', {
        get() { return this._html; },
        set(v) {
          this._html = v;
          this.children = (String(v).match(/<td>[\s\S]*?<\/td>/g) || []).map((x) => ({ textContent: x.replace(/<\/?td>/g, ''), className: '' }));
        }
      });
      return el;
    }
  };
  const sent = [];
  const readQueue = [];
  let readResolve = null;
  const push = (bytes) => { if (readResolve) { const r = readResolve; readResolve = null; r({ done: false, value: new Uint8Array(bytes) }); } else readQueue.push(bytes); };
  const ps = new F.Parser();
  const serialPort = {
    readable: { getReader: () => ({ read: () => (readQueue.length ? Promise.resolve({ done: false, value: new Uint8Array(readQueue.shift()) }) : new Promise((r) => { readResolve = r; })), cancel: async () => {}, releaseLock() {} }) },
    writable: { getWriter: () => ({ write: async (u8) => { const bytes = Array.from(u8); sent.push(bytes); ps.feed(bytes).forEach((fr) => { const rsp = deviceFn(fr); if (rsp) setTimeout(() => push(rsp), 5); }); }, releaseLock() {} }) },
    open: async () => {}, close: async () => {}
  };
  const ctx = { window: { LoraFrame: F }, document, navigator: { serial: { requestPort: async () => serialPort } },
    console, setTimeout, clearTimeout, performance: { now: () => Date.now() }, TextEncoder, confirm: () => true, FileReader: function () {} };
  ctx.window.document = document;
  vm.createContext(ctx);
  vm.runInContext(fs.readFileSync(path.join(__dirname, '../src/app.js'), 'utf8'), ctx);
  return { els, ctx, sent, document };
}

const ack = (sn, st) => F.build(sn, F.CMD.ACK, [st || 0], true);

t('I1 读设备信息填充 SN 与 MAC', async () => {
  const env = makeEnv((fr) => (F.cmdEq(fr.cmd, F.CMD.INFO) ? F.build(NODE_SN, F.CMD.INFO, NODE_SN.concat([1, 2, 3, 4, 5, 6]), true) : null));
  await env.els.btnConn.onclick();
  await env.els.btnI1.onclick();
  await sleep(100);
  assert.strictEqual(env.els.curSn.value, F.bytesToHex(NODE_SN, ''));
  assert.strictEqual(env.els.curMac.value, '010203040506');
});

t('无应答时请求超时不崩溃', async () => {
  const env = makeEnv(() => null);
  await env.els.btnConn.onclick();
  await env.els.btnProg.onclick();
  await sleep(450);
  assert.ok(env.els.log.textContent.indexOf('G3 无应答') >= 0);
});

t('批量配置 G1→G2→G3 全流程', async () => {
  const seen = [];
  const env = makeEnv((fr) => {
    seen.push(F.bytesToHex(fr.cmd, ''));
    if (F.cmdEq(fr.cmd, F.CMD.G_TABLE)) { assert.strictEqual(fr.payload.length, F.TABLE_LEN); return ack(BS_SN, 0); }
    if (F.cmdEq(fr.cmd, F.CMD.G_START)) return ack(BS_SN, 0);
    if (F.cmdEq(fr.cmd, F.CMD.G_STATUS)) return F.build(BS_SN, F.CMD.G_STATUS, [0, 1, 0, 0], true);
    return null;
  });
  const hex = F.bytesToHex(NODE_SN, '');
  env.els.csv.value = hex + ',6,0x18,3,6,3,10,INV';
  await env.els.btnConn.onclick();
  env.els.btnParse.onclick();
  assert.ok(env.els.csvst.textContent.indexOf('有效 1') >= 0);
  await env.els.btnBatch.onclick();
  assert.deepStrictEqual(seen, ['473131', '473232', '473333']);
  assert.ok(env.els.bst.textContent.indexOf('全部处理完成') >= 0);
});

(async () => {
  for (const [name, fn] of tests) {
    try { await fn(); pass++; } catch (e) { console.error('FAIL ' + name + ': ' + e.message); process.exitCode = 1; }
  }
  console.log('pass=' + pass + (process.exitCode ? ' (有失败)' : ' fail=0'));
  process.exit(process.exitCode || 0);
})();
