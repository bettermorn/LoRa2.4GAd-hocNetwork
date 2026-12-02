const assert = require('assert');
const B = require('../src/ble_core.js');
let pass = 0;
const queue = [];
function t(name, fn) { queue.push([name, fn]); }
const SN = 'CF01' + '0200' + '00000000A35C' + 'A4CF12345678';   /* 2B 厂商 + 2B 型号 + 6B 流水号 + 6B MAC = 32 位 HEX */
const u8 = (s) => new Uint8Array(Buffer.from(s, 'utf8'));

t('SN 第10~15字节即 MAC', () => {
  assert.strictEqual(B.macFromSn(SN), 'A4:CF:12:34:56:78');
  assert.strictEqual(B.macFromSn(SN.toLowerCase().replace(/(..)/g, '$1 ').trim()), 'A4:CF:12:34:56:78');
});

t('SN 校验与型号识别', () => {
  assert.throws(() => B.normalizeSn('CF01'));
  assert.strictEqual(B.snKind('CF01' + '0200' + '0'.repeat(24)), '节点');
  assert.strictEqual(B.snKind('CF01' + '0201' + '0'.repeat(24)), '基站');
  assert.ok(B.snKind('CF01' + '0300' + '0'.repeat(24)).indexOf('未知型号') >= 0);
  assert.ok(B.isUnburned('F'.repeat(32)));
  assert.ok(!B.isUnburned(SN));
});

t('PAGE_DL 短块结束', async () => {
  const html = '<html>' + 'x'.repeat(1200) + '</html>';
  const bytes = u8(html); let off = 0, calls = 0;
  const page = await B.downloadPage(async () => { calls++; const c = bytes.slice(off, off + 512); off += 512; return c; });
  assert.strictEqual(page, html);
  assert.strictEqual(calls, 3);
});

t('PAGE_DL 恰好整除 512 时靠 </html> 结束，不重复拼接', async () => {
  const body = '<html>' + 'y'.repeat(512 * 2 - 6 - 7) + '</html>';
  assert.strictEqual(body.length, 1024);
  const bytes = u8(body); let off = 0, calls = 0;
  const page = await B.downloadPage(async () => { calls++; const c = bytes.slice(off, off + 512); off = (off + 512) % bytes.length; return c; });
  assert.strictEqual(page, body);
  assert.strictEqual(calls, 2);
});

t('PAGE_DL 无结束标志时超限报错', async () => {
  const chunk = u8('a'.repeat(512));
  await assert.rejects(() => B.downloadPage(async () => chunk), /上限/);
});

t('set_cfg 字段与校验', () => {
  const j = JSON.parse(B.buildSetCfg({ chan: 24, air: 3, pwr: 0, start: 6, baud_code: 3, poll: 10 }));
  assert.deepStrictEqual(j, { cmd: 'set_cfg', e28: { chan: 24, air: 3, pwr: 0 }, rs485: { start: 6, baud_code: 3, poll: 10 } });
  assert.throws(() => B.buildSetCfg({ chan: 201 }), /信道/);
  assert.throws(() => B.buildSetCfg({ start: 0 }), /站号/);
  assert.throws(() => B.buildSetCfg({ poll: 1.5 }), /轮询/);
  assert.deepStrictEqual(JSON.parse(B.buildSimple('get_cfg')), { cmd: 'get_cfg' });
  assert.throws(() => B.buildSimple('rm'));
});

t('应答解析', () => {
  assert.ok(B.parseReply('{"code":0}').ok);
  const r = B.parseReply('{"code":3,"msg":"SN is factory locked"}');
  assert.ok(!r.ok && r.msg.indexOf('锁定') >= 0);
  assert.throws(() => B.parseReply('oops'));
  assert.ok(!B.parseReply('{}').ok);
});

(async () => {
  for (const [name, fn] of queue) {
    try { await fn(); pass++; } catch (e) { console.error('FAIL ' + name + ': ' + e.message); process.exitCode = 1; }
  }
  console.log('pass=' + pass + (process.exitCode ? ' (有失败)' : ' fail=0'));
})();
