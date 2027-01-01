-- Minimal schema covering the columns src/server-db.pgc actually reads and
-- writes. This is NOT the full fss-web Django schema; it is only what the
-- server binary needs to start, accept messages, and exercise the code paths
-- we want to test.
--
-- When fss-web changes, this file may drift. See e2e/README.md for how to
-- refresh it from a real migrated database.

CREATE EXTENSION IF NOT EXISTS postgis;

-- retired_at exists as of fss-web migration 0013: retirement replaces deletion,
-- so an asset keeps its identity and audit history while ceasing to be flyable.
-- Nullable and indexed, exactly as 0013 declares it. A non-NULL value makes the
-- asset an unknown identity to FSS (todo/80); clearing it returns the asset to
-- service under the same id.
CREATE TABLE assets_asset (
    id          BIGSERIAL PRIMARY KEY,
    name        VARCHAR(64) NOT NULL UNIQUE,
    retired_at  TIMESTAMP WITH TIME ZONE
);

CREATE INDEX assets_asset_retired_at_idx ON assets_asset (retired_at);

-- position is nullable and gps_fix_valid exists as of fss-web migration 0016:
-- a report whose coordinates are not GPS-backed is still stored (the autopilot's
-- dead-reckoned estimate is worth showing, labelled), and a report carrying no
-- coordinates at all stores NULL geometry rather than being discarded.
CREATE TABLE assets_assetposition (
    id             BIGSERIAL PRIMARY KEY,
    asset_id       BIGINT NOT NULL REFERENCES assets_asset(id),
    position       GEOMETRY(POINT, 4326),
    altitude       INTEGER NOT NULL,
    gps_fix_valid  BOOLEAN NOT NULL DEFAULT TRUE,
    timestamp      TIMESTAMP WITH TIME ZONE NOT NULL DEFAULT NOW()
);

-- Integer widths in the telemetry tables below must match fss-web's models
-- (IntegerField is INTEGER). Wider columns here hide out-of-range writes that
-- fail in production and trip the DB fail-safe.
CREATE TABLE assets_assetrtt (
    id          BIGSERIAL PRIMARY KEY,
    asset_id    BIGINT NOT NULL REFERENCES assets_asset(id),
    rtt         INTEGER NOT NULL,
    timestamp   TIMESTAMP WITH TIME ZONE NOT NULL DEFAULT NOW()
);

CREATE TABLE assets_assetstatus (
    id           BIGSERIAL PRIMARY KEY,
    asset_id     BIGINT NOT NULL REFERENCES assets_asset(id),
    bat_percent  INTEGER NOT NULL,
    bat_used_mah INTEGER NOT NULL,
    bat_volt     DOUBLE PRECISION NOT NULL,
    timestamp    TIMESTAMP WITH TIME ZONE NOT NULL DEFAULT NOW()
);

CREATE TABLE assets_assetsearchprogress (
    id                   BIGSERIAL PRIMARY KEY,
    asset_id             BIGINT NOT NULL REFERENCES assets_asset(id),
    search               INTEGER NOT NULL,
    search_progress      INTEGER NOT NULL,
    search_progress_of   INTEGER NOT NULL,
    timestamp            TIMESTAMP WITH TIME ZONE NOT NULL DEFAULT NOW()
);

CREATE TABLE assets_assetcommand (
    id          BIGSERIAL PRIMARY KEY,
    asset_id    BIGINT NOT NULL REFERENCES assets_asset(id),
    command     VARCHAR(8) NOT NULL,
    position    GEOGRAPHY(POINT, 4326),
    altitude    INTEGER,
    timestamp   TIMESTAMP WITH TIME ZONE NOT NULL DEFAULT NOW(),
    -- Command-acknowledgement columns (mirror fss-web migration 0008; the
    -- server writes these, see todo/17 item 1). dispatch_id is the stamped
    -- per-connection message id; the ack_* fields are filled when the asset
    -- acks. All nullable: a command with no ack yet leaves them NULL.
    dispatch_id       BIGINT,
    ack_state         SMALLINT,
    ack_timestamp     BIGINT,
    ack_superseded_by SMALLINT,
    -- fss-web migration 0009.
    CONSTRAINT ack_superseded_by_requires_superseded_state
        CHECK (ack_superseded_by IS NULL OR ack_superseded_by = 0 OR ack_state = 2)
);

CREATE TABLE config_smmconfig (
    id       BIGSERIAL PRIMARY KEY,
    address  VARCHAR(255) NOT NULL,
    port     INTEGER NOT NULL,
    https    BOOLEAN NOT NULL DEFAULT FALSE
);

CREATE TABLE config_assetconfig (
    id            BIGSERIAL PRIMARY KEY,
    asset_id      BIGINT NOT NULL REFERENCES assets_asset(id) UNIQUE,
    smm_id        BIGINT REFERENCES config_smmconfig(id),
    smm_login     VARCHAR(50),
    smm_password  VARCHAR(255)
);

CREATE TABLE config_serverconfig (
    id           BIGSERIAL PRIMARY KEY,
    address      VARCHAR(255) NOT NULL,
    client_port  INTEGER NOT NULL,
    active       BOOLEAN NOT NULL DEFAULT TRUE,
    name         VARCHAR(25)  NOT NULL DEFAULT '',
    config_port  INTEGER      NOT NULL DEFAULT 8090,
    https        BOOLEAN      NOT NULL DEFAULT FALSE
);

-- fss-web migration 0017. Audit history is not telemetry.
CREATE TABLE assets_assetidentityevent (
    id BIGSERIAL PRIMARY KEY,
    event_id UUID NOT NULL UNIQUE,
    asset_id BIGINT NOT NULL REFERENCES assets_asset(id),
    timestamp TIMESTAMPTZ NOT NULL,
    received_at TIMESTAMPTZ NOT NULL DEFAULT statement_timestamp(),
    outcome VARCHAR(24) NOT NULL CHECK (outcome IN ('newcomer_rejected', 'incumbent_evicted')),
    incumbent JSONB NOT NULL DEFAULT '{}',
    newcomer JSONB NOT NULL DEFAULT '{}',
    acknowledged_at TIMESTAMPTZ,
    acknowledged_by_id INTEGER,
    acknowledged_username VARCHAR(150) NOT NULL DEFAULT ''
);
