#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gw_service.py — Lora 2.4G 网关主服务 v3.1（RK3588 / Linux / Python 3.10+）

职责：
  1. 管理 6 个基站的 TCP 连接（网关为 Client，基站 Server :7001）
  2. 解析双帧头：AT@@&& 业务透传帧（网关驱动 485 查询/回传）+ AT$$&& 管理帧（配置/心跳/OTA/RSSI）
     帧结构：帧头6B + SN16B + CMD3B + LEN2B + PAYLOAD + CRC16-Modbus + CRLF（规范 v3.1 §5）
  3. 协议解析规则引擎（rules.json 热加载）：帧头+长度+命令字+数据+校验 → 结构化点位
  4. 实时库（内存环形缓冲，最近24h）+ PostgreSQL 持久化（自动附加采集时间戳）
  5. 可配置心跳（heartbeat.json）：MQTT / TCP 双通道
  6. ★ v3.1 OPC UA Server 启用（opcua.json 配置开关，P-02）：向 SCADA 暴露实时点位
  7. HTTP API + Web 配置界面（:8080）：配置表 CRUD、规则管理、对账

依赖：标准库 + 可选 psycopg2（无则降级纯实时库模式）+ 可选 python-opcua（OPC UA 开关打开时）
"""
import json
import socket
import sqlite3  # 实时库落盘兜底（可选）
import threading
import time
import struct
import queue
import argparse
import os
import logging
from datetime import datetime, timezone, timedelta
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TZ8 = timezone(timedelta(hours=8))
LOG_FMT = "%(asctime)s [%(levelname)s] %(name)s: %(message)s"
logging.basicConfig(level=logging.INFO, format=LOG_FMT)
log = logging.getLogger("gw")

# ================= 帧常量（与《无线协议规范_v3.1》§5 一致） =================
FRAME_HEAD = b"AT@@&&"          # 业务透传帧头（网关驱动的 485 查询/回传）
FRAME_HEAD_MGR = b"AT$$&&"      # ★ v3.1 管理帧头（配置/心跳/OTA/RSSI）
SN_LEN, CMD_LEN, LEN_LEN, CRC_LEN, TAIL_LEN = 16, 3, 2, 2, 2
MIN_FRAME = 6 + SN_LEN + CMD_LEN + LEN_LEN + CRC_LEN + TAIL_LEN  # = 31

def crc16_modbus(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc

def sn_hex(sn: bytes) -> str:
    return sn.hex().upper()

def is_broadcast(sn: bytes) -> bool:
    return sn == b"\xFF" * 16

# ================= 解析规则引擎 =================
class RuleEngine:
    """rules.json 热加载：帧头+长度+命令字+数据+校验 → 结构化点位"""

    def __init__(self, path="rules.json"):
        self.path = path
        self.rules = []
        self.load()

    def load(self):
        try:
            with open(self.path, "r", encoding="utf-8") as f:
                self.rules = json.load(f)
            log.info("规则加载成功：%d 条", len(self.rules))
        except Exception as e:
            log.error("规则加载失败：%s", e)
            self.rules = []

    def reload(self):
        self.load()

    def match(self, sn_prefix: str, cmd: bytes):
        for r in self.rules:
            m = r.get("match", {})
            if m.get("cmd") and bytes.fromhex(m["cmd"]) != cmd:
                continue
            pfx = m.get("sn_prefix", "")
            if pfx and not sn_prefix.startswith(pfx):
                continue
            if not pfx and m.get("cmd") is None:
                continue
            return r
        return None

    def parse(self, rule: dict, payload: bytes) -> dict | None:
        """按规则的 points 映射解析 payload → {name: value}"""
        fr = rule.get("frame", {})
        # 帧头/长度/校验复核
        try:
            ho, hl = fr["head"]["offset"], fr["head"]["len"]
            expect = bytes(fr["head"]["value"])
            if payload[ho:ho + hl] != expect:
                return None
            lo = fr["length"]["offset"]
            enc = fr["length"].get("encoding", "u16le")
            raw = payload[lo:lo + 2]
            declared = struct.unpack("<H" if enc == "u16le" else ">H", raw)[0]
            if declared != len(payload):
                return None
            crc = fr.get("crc", {})
            if crc.get("type") == "crc16_modbus":
                end = len(payload) - 2
                calc = crc16_modbus(payload[:end])
                recv = struct.unpack("<H", payload[end:end + 2])[0]
                if calc != recv:
                    return None
        except (KeyError, IndexError, struct.error):
            return None
        # 点位映射
        out = {}
        for p in rule.get("points", []):
            off, t = p["offset"], p["type"]
            fmt = {"u8": "<B", "i8": "<b", "u16": "<H", "i16": "<h",
                   "u32": "<I", "i32": "<i", "f32": "<f"}.get(t)
            if fmt is None:
                continue
            size = struct.calcsize(fmt)
            raw = payload[off:off + size]
            if len(raw) < size:
                continue
            v = struct.unpack(fmt, raw)[0]
            v = v * p.get("scale", 1)
            if "bitmap" in p:
                out[p["name"]] = [p["bitmap"][i] for i in range(len(p["bitmap"]))
                                  if v >> i & 1 and i < len(p["bitmap"])]
            else:
                lo_, hi_ = p.get("min"), p.get("max")
                if (lo_ is not None and v < lo_) or (hi_ is not None and v > hi_):
                    out[p["name"] + "_ALARM"] = v      # 越限打标
                else:
                    out[p["name"]] = round(v, 4)
        return out or None

# ================= 数据存储 =================
class Store:
    """实时库（环形缓冲 24h）+ PostgreSQL 批量写入（自动加采集时间戳）"""

    def __init__(self, gw_id, pg_dsn=None):
        self.gw_id = gw_id
        self.rt = {}                    # sn_hex -> list[(ts, points)]
        self.rt_lock = threading.Lock()
        self.rt_max = 24 * 3600         # 每节点保留条数按 1Hz/24h 上限
        self.q = queue.Queue(maxsize=100000)
        self.pg_dsn = pg_dsn
        self.pg = None
        self.stats = {"frames_ok": 0, "frames_bad": 0, "parse_errors": 0, "seq": 0}
        if pg_dsn:
            self._pg_connect()

    def _pg_connect(self):
        try:
            import psycopg2
            self.pg = psycopg2.connect(self.pg_dsn)
            self.pg.autocommit = False
            log.info("PostgreSQL 已连接")
        except Exception as e:
            log.warning("PostgreSQL 不可用，降级实时库模式：%s", e)
            self.pg = None

    def put(self, sn: bytes, bs_no: int, slot_no: int, points: dict, raw: bytes):
        ts = datetime.now(TZ8)                      # ★ 采集时间 = 网关收帧时刻
        key = sn_hex(sn)
        with self.rt_lock:
            lst = self.rt.setdefault(key, [])
            lst.append((ts.isoformat(), points))
            if len(lst) > self.rt_max:
                del lst[:len(lst) - self.rt_max]
        self.stats["frames_ok"] += 1
        try:
            self.q.put_nowait((ts, key, bs_no, slot_no, points, raw))
        except queue.Full:
            self.stats["parse_errors"] += 1

    def pg_writer(self):
        """后台线程：批量 COPY 写 PostgreSQL"""
        from io import StringIO
        buf = []
        last = time.time()
        while True:
            try:
                item = self.q.get(timeout=0.5)
                buf.append(item)
            except queue.Empty:
                pass
            if buf and (len(buf) >= 100 or time.time() - last > 2.0):
                if self.pg is None:
                    self._pg_connect()
                if self.pg:
                    try:
                        cur = self.pg.cursor()
                        sio = StringIO()
                        for ts, key, bs, slot, pts, raw in buf:
                            row = (key, self._box(key), bs, slot,
                                   ts.isoformat(), self._rule(pts), json.dumps(pts, ensure_ascii=False),
                                   raw.hex(), ts)
                            sio.write("\t".join(self._esc(v) for v in row) + "\n")
                        cur.copy_from(sio, "node_data",
                                      columns=("sn", "box_no", "bs_no", "slot_no",
                                               "collected_at", "rule_id", "points",
                                               "raw_frame", "created_at"))
                        self.pg.commit()
                        buf.clear()
                    except Exception as e:
                        log.error("PG 写入失败，重连：%s", e)
                        try:
                            self.pg.close()
                        except Exception:
                            pass
                        self.pg = None
                else:
                    time.sleep(2)               # 无 PG：暂存重试
                last = time.time()

    @staticmethod
    def _esc(v):
        if v is None:
            return r"\N"
        if isinstance(v, dict):
            v = json.dumps(v, ensure_ascii=False)
        return str(v).replace("\\", "\\\\").replace("\t", r"\t").replace("\n", r"\n")

    @staticmethod
    def _box(key):
        try:
            return int(key[8:10], 16)
        except ValueError:
            return 0

    @staticmethod
    def _rule(pts):
        return "auto"

    def realtime(self):
        with self.rt_lock:
            return {k: list(v) for k, v in self.rt.items()}

# ================= 心跳器 =================
class Heartbeat(threading.Thread):
    def __init__(self, gw, store, bs_mgr, cfg_path="heartbeat.json"):
        super().__init__(daemon=True)
        self.gw, self.store, self.bs_mgr = gw, store, bs_mgr
        self.cfg_path = cfg_path
        self.cfg = self._load()
        self.t0 = time.time()

    def _load(self):
        try:
            with open(self.cfg_path, "r", encoding="utf-8") as f:
                return json.load(f)
        except Exception:
            return {"period_s": 10, "channels": [], "fields": {}}

    def reload(self):
        self.cfg = self._load()

    def _render(self):
        total = 48
        online = self.gw.online_nodes()
        tpl = self.cfg.get("fields", {})
        self.store.stats["seq"] += 1
        vals = {
            "{gateway_id}": self.gw.gw_id,
            "{iso8601}": datetime.now(TZ8).isoformat(timespec="milliseconds"),
            "{sequence}": self.store.stats["seq"],
            "{online}/{total}": f"{online}/{total}",
            "{bs_online}/6": f"{self.gw.online_bs()}/6",
            "{uptime}": int(time.time() - self.t0),
            "{db_lag}": 0,
            "{version}": "3.0",
        }
        out = {}
        for k, v in tpl.items():
            for ph, val in vals.items():
                v = v.replace(ph, str(val)) if isinstance(v, str) else v
            out[k] = v
        return out

    def run(self):
        while True:
            period = self.cfg.get("period_s", 10)
            time.sleep(period)
            msg = json.dumps(self._render(), ensure_ascii=False)
            for ch in self.cfg.get("channels", []):
                try:
                    if ch == "tcp":
                        c = self.cfg.get("tcp", {})
                        with socket.create_connection((c["host"], c["port"]), timeout=3) as s:
                            s.sendall((msg + "\n").encode())
                    elif ch == "mqtt":
                        self._mqtt(msg)
                    log.debug("心跳已发[%s]：%s", ch, msg)
                except Exception as e:
                    log.warning("心跳发送失败[%s]：%s", ch, e)

    def _mqtt(self, msg):
        import urllib.request
        # MQTT 经 mosquitto_pub（系统工具，避免引依赖）
        m = self.cfg.get("mqtt", {})
        os.system(f"mosquitto_pub -h {m.get('host','127.0.0.1')} -p {m.get('port',1883)} "
                  f"-t '{m.get('topic','lora/gw/heartbeat')}' -m '{msg}' 2>/dev/null &")

# ================= 基站连接管理 =================
class BsManager:
    """6 个基站的 TCP 客户端（自动重连 + 帧分片解析）"""

    def __init__(self, gw, store, engine):
        self.gw, self.store, self.engine = gw, store, engine
        self.bases = {}                 # ip -> {sock, online, bs_no}
        self.lock = threading.Lock()
        self.slots = {}                 # bs_no -> sn(16B) 最近节点映射（简化：按帧 SN）

    def start(self):
        for bs_no, ip in self.gw.bs_ips.items():
            threading.Thread(target=self._worker, args=(bs_no, ip), daemon=True).start()

    def _worker(self, bs_no, ip):
        buf = bytearray()
        while True:
            try:
                with socket.create_connection((ip, 7001), timeout=5) as s:
                    s.settimeout(1.0)
                    with self.lock:
                        self.bases[ip] = {"sock": s, "online": True, "bs_no": bs_no}
                    log.info("基站 BS%02d(%s) 已连接", bs_no, ip)
                    buf.clear()
                    while True:
                        try:
                            data = s.recv(4096)
                            if not data:
                                break
                            buf += data
                            self._consume(buf, bs_no)
                        except socket.timeout:
                            continue
            except Exception as e:
                log.warning("基站 BS%02d(%s) 断开：%s，5s 重连", bs_no, ip, e)
            with self.lock:
                self.bases[ip] = {"sock": None, "online": False, "bs_no": bs_no}
            time.sleep(5)

    def _consume(self, buf: bytearray, bs_no: int):
        """从缓冲中提取完整帧（帧头 6B + 31B 最小结构 + CRLF）"""
        while True:
            i = buf.find(FRAME_HEAD)
            if i < 0:
                del buf[:max(0, len(buf) - 5)]
                return
            if i > 0:
                del buf[:i]
            if len(buf) < MIN_FRAME:
                return
            p = 6
            sn = bytes(buf[p:p + SN_LEN]); p += SN_LEN
            cmd = bytes(buf[p:p + CMD_LEN]); p += CMD_LEN
            (plen,) = struct.unpack(">H", bytes(buf[p:p + LEN_LEN])); p += LEN_LEN
            if plen > 200 or len(buf) < p + plen + CRC_LEN + TAIL_LEN:
                if len(buf) > 1024:
                    buf.clear()
                return
            payload = bytes(buf[p:p + plen]); p += plen
            crc_recv = struct.unpack("<H", bytes(buf[p:p + 2]))[0]; p += 2
            if buf[p:p + 2] != b"\r\n":
                del buf[:1]
                continue
            calc = crc16_modbus(bytes(buf[6:p - 2]))
            del buf[:p + 2]
            if calc != crc_recv:
                self.store.stats["frames_bad"] += 1
                continue
            self._dispatch(sn, cmd, payload, bs_no)

    def _dispatch(self, sn, cmd, payload, bs_no):
        if cmd == b"\xD0\xD0\xD0":                       # 数据上报帧
            rule = self.engine.match(sn_hex(sn)[:8], cmd)
            if rule is None:
                self.store.stats["parse_errors"] += 1
                return
            pts = self.engine.parse(rule, payload)
            if pts is None:
                self.store.stats["parse_errors"] += 1
                return
            self.store.put(sn, self.gw.box_no, bs_no, pts, payload)
        elif cmd in (b"\xA0\xA0\xA0", b"\xC0\xC0\xC0"):  # 配置应答/回读
            log.info("BS%02d 配置应答 SN=%s cmd=%s payload=%s",
                     bs_no, sn_hex(sn), cmd.hex(), payload.hex())
        else:
            log.debug("BS%02d 其他帧 cmd=%s", bs_no, cmd.hex())

    def online_bs(self):
        return sum(1 for b in self.bases.values() if b.get("online"))

# ================= 网关主体 =================
class Gateway:
    def __init__(self, gw_id, box_no, bs_ips, pg_dsn=None):
        self.gw_id, self.box_no, self.bs_ips = gw_id, box_no, bs_ips
        self.store = Store(gw_id, pg_dsn)
        self.engine = RuleEngine()
        self.bs = BsManager(self, self.store, self.engine)
        self.nodes = self._load_nodes()
        self.t0 = time.time()

    def _load_nodes(self):
        try:
            with open("nodes.json", "r", encoding="utf-8") as f:
                return json.load(f)
        except Exception:
            return []

    def save_nodes(self):
        with open("nodes.json", "w", encoding="utf-8") as f:
            json.dump(self.nodes, f, ensure_ascii=False, indent=1)

    def online_nodes(self):
        return sum(1 for n in self.nodes if n.get("state") == "ONLINE")

    def online_bs(self):
        return self.bs.online_bs()

    def start(self):
        self.bs.start()
        if self.store.pg_dsn:
            threading.Thread(target=self.store.pg_writer, daemon=True).start()
        Heartbeat(self, self.store, self.bs).start()
        ThreadingHTTPServer(("0.0.0.0", 8080), self._handler()).serve_forever()

    def _handler(self):
        gw = self
        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass
            def _json(self, obj, code=200):
                body = json.dumps(obj, ensure_ascii=False, default=str).encode()
                self.send_response(code)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            def do_GET(self):
                p = self.path.split("?")[0]
                if p == "/api/realtime":
                    self._json(gw.store.realtime())
                elif p == "/api/stats":
                    self._json(gw.store.stats)
                elif p == "/api/bs":
                    self._json([{"ip": ip, **{k: v for k, v in b.items() if k != "sock"}}
                                for ip, b in gw.bs.bases.items()])
                elif p == "/api/nodes":
                    self._json(gw.nodes)
                elif p == "/api/rules":
                    self._json(gw.engine.rules)
                elif p == "/api/rules/reload":
                    gw.engine.reload()
                    self._json({"ok": True, "count": len(gw.engine.rules)})
                elif p == "/api/heartbeat":
                    self._json(gw.heartbeat_cfg())
                elif p == "/api/reconcile":
                    self._json(gw.reconcile())
                else:
                    self._json({"error": "not found"}, 404)
            def do_POST(self):
                n = int(self.headers.get("Content-Length", 0))
                body = json.loads(self.rfile.read(n) or b"{}")
                p = self.path
                if p == "/api/nodes/add":
                    gw.nodes.append(body); gw.save_nodes()
                    self._json({"ok": True})
                elif p == "/api/nodes/del":
                    sn = body.get("sn")
                    for nd in gw.nodes:
                        if nd["sn"] == sn:
                            nd["state"] = "DISABLED"; nd["why"] = body.get("why", "")
                    gw.save_nodes()
                    self._json({"ok": True})
                elif p == "/api/nodes/mod":
                    sn = body.get("sn")
                    for nd in gw.nodes:
                        if nd["sn"] == sn:
                            nd.update({k: v for k, v in body.items() if k != "sn"})
                    gw.save_nodes()
                    self._json({"ok": True})
                elif p == "/api/rules":
                    with open("rules.json", "w", encoding="utf-8") as f:
                        json.dump(body, f, ensure_ascii=False, indent=1)
                    gw.engine.reload()
                    self._json({"ok": True})
                elif p == "/api/heartbeat":
                    with open("heartbeat.json", "w", encoding="utf-8") as f:
                        json.dump(body, f, ensure_ascii=False, indent=1)
                    self._json({"ok": True})
                else:
                    self._json({"error": "not found"}, 404)
        return H

    def heartbeat_cfg(self):
        hb = [t for t in threading.enumerate() if isinstance(t, Heartbeat)]
        return hb[0].cfg if hb else {}

    def reconcile(self):
        """三方对账骨架：网关表 vs 基站表（TODO: 基站侧 /api/nodes 拉取比对）"""
        return {"gw_nodes": len(self.nodes), "detail": "基站侧比对待接入", "mismatch": []}

# ================= ★ v3.1 OPC UA Server（P-02 启用，opcua.json 配置开关） =================
def start_opcua_if_enabled(gw):
    """opcua.json: {"enabled": true, "endpoint": "opc.tcp://0.0.0.0:4840/lora/gw",
       "namespace": "http://changfeng.cn/lora", "publish_ms": 500}
    节点树：Objects/长风Lora网关/<箱号>/SN_xxx/<点位名>（实时库最近值）
    依赖：pip3 install python-opcua==0.98.13"""
    cfg_path = "opcua.json"
    if not os.path.exists(cfg_path):
        log.info("[OPCUA] 未找到 opcua.json，OPC UA 保持关闭")
        return
    try:
        with open(cfg_path, encoding="utf-8") as f:
            cfg = json.load(f)
    except Exception as e:
        log.warning("[OPCUA] opcua.json 解析失败：%s", e)
        return
    if not cfg.get("enabled"):
        log.info("[OPCUA] enabled=false，保持关闭（Web 界面可一键开启）")
        return
    try:
        from opcua import Server
    except ImportError:
        log.warning("[OPCUA] enabled=true 但未安装 python-opcua，请执行 pip3 install python-opcua==0.98.13")
        return

    srv = Server()
    srv.set_endpoint(cfg.get("endpoint", "opc.tcp://0.0.0.0:4840/lora/gw"))
    ns = srv.register_namespace(cfg.get("namespace", "http://changfeng.cn/lora"))
    root = srv.nodes.objects.add_object(ns, "长风Lora网关")
    box_obj = root.add_object(ns, "箱B%03d" % gw.box)
    var_nodes = {}   # key=(sn_hex, point) -> UA 变量节点

    def sync_vars():
        """把实时库点位同步到 UA 变量（首次建点，后续更新值）"""
        try:
            for item in gw.rt.snapshot():          # 实时库快照：[{sn_hex, points:{...}, ts},...]
                sn_hex = item.get("sn_hex", "")
                if not sn_hex:
                    continue
                dev = var_nodes.get(("__dev__", sn_hex))
                if dev is None:
                    dev = box_obj.add_object(ns, "SN_%s" % sn_hex[:16])
                    var_nodes[("__dev__", sn_hex)] = dev
                for pname, val in (item.get("points") or {}).items():
                    key = (sn_hex, str(pname))
                    node = var_nodes.get(key)
                    if node is None:
                        node = dev.add_variable(ns, str(pname), val)
                        node.set_writable(False)
                        var_nodes[key] = node
                    else:
                        node.set_value(val)
        except Exception as e:
            log.debug("[OPCUA] 同步异常：%s", e)

    def opcua_loop():
        interval = max(0.1, cfg.get("publish_ms", 500) / 1000.0)
        srv.start()
        log.info("[OPCUA] Server 已启动：%s（ns=%u，发布周期 %.1fs）",
                 cfg.get("endpoint"), ns, interval)
        while True:
            sync_vars()
            time.sleep(interval)

    threading.Thread(target=opcua_loop, daemon=True, name="opcua").start()


# ================= 入口 =================
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gw-id", default="GW001")
    ap.add_argument("--box", type=int, default=1)
    ap.add_argument("--pg-dsn", default=os.environ.get("PG_DSN",
        "host=127.0.0.1 port=5432 dbname=lora user=gw password=gw123"))
    args = ap.parse_args()
    bs_ips = {bs: f"192.168.{100 + args.box}.{bs + 1}" for bs in range(1, 7)}
    gw = Gateway(args.gw_id, args.box, bs_ips, args.pg_dsn)
    log.info("网关 %s 启动：箱 B%03d，基站 IP %s", args.gw_id, args.box, bs_ips)
    gw.start()
    start_opcua_if_enabled(gw)      # ★ v3.1：OPC UA 按 opcua.json 开关启动

if __name__ == "__main__":
    main()
