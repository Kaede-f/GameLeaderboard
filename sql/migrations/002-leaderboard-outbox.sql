-- GL-007-T04: MySQL 8.0.16+ with enforced CHECK constraints, InnoDB.
-- Caller must explicitly select the schema after reviewing/backing it up.
-- No USE, database creation, data changes to existing tables or privilege changes.
-- CREATE TABLE is atomic DDL but implicitly commits. Do not use --force.
-- Existing/unexpected outbox tables fail rather than being silently accepted.
-- No historical events are fabricated or backfilled by this migration.

CREATE TABLE leaderboard_outbox (
    id BIGINT NOT NULL AUTO_INCREMENT,
    season_id INT NOT NULL,
    uid INT NOT NULL,
    encoded_score BIGINT NOT NULL,
    match_sequence INT NOT NULL,
    status TINYINT NOT NULL DEFAULT 0,
    retry_count INT NOT NULL DEFAULT 0,
    next_retry_at BIGINT NOT NULL,
    created_at BIGINT NOT NULL,
    completed_at BIGINT NULL DEFAULT NULL,
    PRIMARY KEY (id),
    UNIQUE KEY uq_outbox_player_sequence (uid, season_id, match_sequence),
    KEY idx_outbox_pending (status, next_retry_at, id),
    CONSTRAINT chk_outbox_season CHECK (season_id > 0),
    CONSTRAINT chk_outbox_uid CHECK (uid BETWEEN 100000000 AND 199999999),
    CONSTRAINT chk_outbox_score CHECK (
        encoded_score BETWEEN 0 AND 35184372088831
        AND (encoded_score >> 35) <= 735
        AND ((encoded_score >> 25) & 1023) <= 1000
        AND (encoded_score & 33554431) <= 31536000
    ),
    CONSTRAINT chk_outbox_sequence CHECK (match_sequence > 0),
    CONSTRAINT chk_outbox_status CHECK (status IN (0, 1)),
    CONSTRAINT chk_outbox_retry CHECK (retry_count >= 0),
    CONSTRAINT chk_outbox_created CHECK (created_at > 0),
    CONSTRAINT chk_outbox_next_retry CHECK (next_retry_at >= created_at),
    CONSTRAINT chk_outbox_completed CHECK (
        (status = 0 AND completed_at IS NULL)
        OR (status = 1 AND completed_at IS NOT NULL AND completed_at >= created_at)
    )
) ENGINE=InnoDB;
