const assert = require('assert');
const F = require('../src/lora_frame.js');
let pass = 0;
function t(name, fn) { try { fn(); pass++; } catch (e) { console.error('FAIL ' + name + ': ' + e.message); process.exitCode = 1; } }
const SN = [0xCF, 1, 2, 0, 0, 0, 17, 3, 6, 0, 0xA4, 0xCF, 0x12, 17, 3, 6];
const bytes = (s) => Array.from(Buffer.from(s));

t('crc standard values', () => {
  assert.strictEqual(F.crc16(bytes('123456789')), 0x4B37);
  assert.strictEqual(F.crc32(bytes('123456789')), 0xCBF43926);
});

t('mgr frame roundtrip', () => {
  const pay = [0xC0, 0x11, 0x35, 0x13, 0x18, 0x84, 6, 3, 10, 7, 0, 6];
  const raw = F.build(SN, F.CMD.SET, pay, true);
  assert.strictEqual(raw.length, F.OVERHEAD + 12);
  assert.deepStrictEqual(raw.slice(0, 6), F.HEAD_MGR);
  assert.deepStrictEqual(raw.slice(-2), [0x0D, 0x0A]);
  const p = new F.Parser();
  const fr = p.feed(raw);
  assert.strictEqual(fr.length, 1);
  assert.ok(fr[0].mgr);
  assert.deepStrictEqual(fr[0].sn, SN);
  assert.ok(F.cmdEq(fr[0].cmd, F.CMD.SET));
  assert.deepStrictEqual(fr[0].payload, pay);
});

t('biz frame is not mgr', () => {
  const fr = new F.Parser().feed(F.build(SN, F.CMD.DATAUP, [1, 2, 3], false));
  assert.strictEqual(fr.length, 1);
  assert.strictEqual(fr[0].mgr, false);
});

t('resync after bad frame, chunked input', () => {
  const good = F.build(SN, F.CMD.ACK, [0]);
  const biz = F.build(SN, F.CMD.DATAUP, [1, 2], false);
  const bad = good.slice();
  bad[27] ^= 0xFF;
  const stream = [0x55, 0x41, 0x54].concat(bad, biz, good);
  const p = new F.Parser();
  let out = [];
  for (let i = 0; i < stream.length; i += 7) out = out.concat(p.feed(stream.slice(i, i + 7)));
  assert.strictEqual(out.length, 2);
  assert.ok(p.crcErr >= 1);
  assert.strictEqual(out[0].mgr, false);
  assert.strictEqual(out[1].mgr, true);
});

t('len overflow and tail error rejected', () => {
  const g = F.build(SN, F.CMD.ACK, [0]);
  const l = g.slice(); l[25] = 0xFF; l[26] = 0xFF;
  const p1 = new F.Parser();
  assert.strictEqual(p1.feed(l).length, 0);
  assert.ok(p1.lenErr >= 1);
  const tl = g.slice(); tl[tl.length - 1] = 0;
  const p2 = new F.Parser();
  assert.strictEqual(p2.feed(tl).length, 0);
  assert.ok(p2.tailErr >= 1);
});

t('cfg pack/unpack/validate', () => {
  const c = { addh: 0x11, addl: 0x35, air: 3, chan: 0x18, pwr: 0, station: 6, baudCode: 3, poll100ms: 10, cfgBaudCode: 7, mode: 0, hb10s: 6 };
  assert.deepStrictEqual(F.cfgPack(c), [0xC0, 0x11, 0x35, 0x13, 0x18, 0x84, 6, 3, 10, 7, 0, 6]);
  const u = F.cfgUnpack(F.cfgPack(c));
  assert.strictEqual(u.station, 6);
  assert.strictEqual(u.hb10s, 6);
  assert.strictEqual(F.cfgValidate(c), null);
  assert.ok(F.cfgValidate(Object.assign({}, c, { chan: 201 })));
  assert.ok(F.cfgValidate(Object.assign({}, c, { station: 0 })));
  assert.ok(F.cfgValidate(Object.assign({}, c, { mode: 2 })));
  assert.throws(() => F.cfgUnpack([0, 1, 2]));
});

t('chan freq', () => {
  assert.strictEqual(F.chanToFreq(0x13, 3), 2419);
  assert.strictEqual(F.chanToFreq(113, 3), 2412.5);
  assert.strictEqual(F.chanToFreq(101, 3), 2400.5);
  assert.ok(F.chanValid(200, 3) && !F.chanValid(201, 3) && !F.chanValid(101, 4));
});

t('node table 264B', () => {
  const r = F.recFromRow({ sn: F.bytesToHex(SN, ''), chan: 0x18 });
  assert.strictEqual(r.addl, 0x35);
  assert.strictEqual(r.station, 6);
  const tbl = F.tablePack(0x18, 3, 0, [r]);
  assert.strictEqual(tbl.length, F.TABLE_LEN);
  const u = F.tableUnpack(tbl);
  assert.strictEqual(u.recs.length, 1);
  assert.deepStrictEqual(u.recs[0].sn, SN);
  assert.throws(() => F.tablePack(0, 3, 0, new Array(9).fill(r)));
  assert.throws(() => F.recFromRow({ sn: F.bytesToHex(SN.slice(0, 7).concat([7, 1], SN.slice(9)), ''), chan: 1 }));
});

t('snFromHex validates length', () => {
  assert.deepStrictEqual(F.snFromHex('CF 01 02 00 00 00 11 03 06 00 A4 CF 12 11 03 06'), SN);
  assert.throws(() => F.snFromHex('CF01'));
});

t('csv parse with errors', () => {
  const hex = F.bytesToHex(SN, '');
  const hex2 = F.bytesToHex(SN.slice(0, 8).concat([5], SN.slice(9)), '');
  const csv = ['SN_HEX,slot,CHAN,air,station,baud,poll,mount', hex + ',6,0x18,3,6,3,10,INV17-03-06', hex + ',6,0x18,3,6,3,10,dup', hex2 + ',5,300,3,5,3,10,bad', 'zz,1,1,3,1,3,10,x'].join(String.fromCharCode(10));
  const r = F.parseCsv(csv);
  assert.strictEqual(r.rows.length, 1);
  assert.strictEqual(r.rows[0].rec.addl, 0x35);
  assert.strictEqual(r.errors.length, 3);
});

console.log('pass=' + pass + (process.exitCode ? ' (有失败)' : ' fail=0'));
