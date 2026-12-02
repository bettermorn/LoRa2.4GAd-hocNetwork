-- schema.sql — Lora 网关 PostgreSQL 表结构 v3.0
-- 采集时间戳 collected_at 由网关在收帧时刻自动写入（TZ = Asia/Shanghai）
-- 按天分区；建议配 pg_cron 每日预建明日分区 + 清理 90 天前分区

CREATE DATABASE lora;
\c lora

CREATE ROLE gw      LOGIN PASSWORD 'gw123';
CREATE ROLE scada_ro LOGIN PASSWORD 'scada123';
GRANT USAGE ON SCHEMA public TO scada_ro;

CREATE TABLE node_data (
    id           BIGSERIAL,
    sn           BYTEA        NOT NULL,        -- 16B 二进制 SN（主键组成部分）
    box_no       SMALLINT     NOT NULL,        -- 无线箱号 1~50
    bs_no        SMALLINT     NOT NULL,        -- 基站号 1~6
    slot_no      SMALLINT,                     -- 节点位号 1~8
    collected_at TIMESTAMPTZ  NOT NULL,        -- ★ 采集时间（网关收帧时刻）
    rule_id      TEXT         NOT NULL DEFAULT 'auto',
    points       JSONB        NOT NULL,        -- 解析后的点位键值对
    raw_frame    BYTEA,                        -- 原始帧（排障用，可关）
    device_time  TIMESTAMPTZ,                  -- 设备侧时间戳（若帧内携带）
    created_at   TIMESTAMPTZ  NOT NULL DEFAULT now()
) PARTITION BY RANGE (collected_at);

-- 分区管理（示例：2026-11）
DO $$ DECLARE d DATE;
BEGIN
  FOR d IN SELECT generate_series(DATE '2026-11-01', DATE '2026-12-31', INTERVAL '1 day')::date LOOP
    EXECUTE format(
      'CREATE TABLE IF NOT EXISTS node_data_%s PARTITION OF node_data FOR VALUES FROM (%L) TO (%L)',
      to_char(d, 'YYYYMMDD'), d, d + 1);
  END LOOP;
END $$;

CREATE INDEX idx_node_data_sn_time ON node_data (sn, collected_at DESC);
CREATE INDEX idx_node_data_time    ON node_data (collected_at DESC);
GRANT SELECT ON node_data TO scada_ro;

-- ================= 配置表 =================
CREATE TABLE node_config (
    sn            BYTEA PRIMARY KEY,             -- 16B SN
    box_no        SMALLINT NOT NULL,
    bs_no         SMALLINT NOT NULL,
    slot_no       SMALLINT NOT NULL,             -- 位号 1~8
    e28_addh      SMALLINT NOT NULL DEFAULT 255, -- 出厂 FFFF
    e28_addl      SMALLINT NOT NULL DEFAULT 255,
    chan          SMALLINT NOT NULL,             -- E28 信道 0~200
    air_code      SMALLINT NOT NULL DEFAULT 3,   -- 10k
    rs485_start   SMALLINT NOT NULL DEFAULT 1,   -- ★ 485 起始站号（Modbus 主机）
    rs485_baud    SMALLINT NOT NULL DEFAULT 9600,
    poll_period_s NUMERIC(6,2) NOT NULL DEFAULT 1.0,
    mount_device  TEXT,                          -- 挂载设备编号
    state         TEXT NOT NULL DEFAULT 'PENDING', -- PENDING/CONFIGURED/DISABLED
    cfg_version   INT NOT NULL DEFAULT 1,
    updated_at    TIMESTAMPTZ DEFAULT now()
);

-- ================= 变更日志 =================
CREATE TABLE config_changes (
    id          BIGSERIAL PRIMARY KEY,
    ts          TIMESTAMPTZ NOT NULL DEFAULT now(),
    sn          BYTEA,
    change_type TEXT NOT NULL,                   -- ADD/DEL/MOD/PUSH/RECONCILE
    before_val  JSONB,
    after_val   JSONB,
    reason      TEXT,
    operator    TEXT
);

-- ================= 解析规则 =================
CREATE TABLE parse_rules (
    rule_id   TEXT PRIMARY KEY,
    match_sn_prefix TEXT,
    match_cmd TEXT,
    definition JSONB NOT NULL,                  -- 与 rules.json 条目同构
    enabled   BOOL NOT NULL DEFAULT true,
    updated_at TIMESTAMPTZ DEFAULT now()
);
