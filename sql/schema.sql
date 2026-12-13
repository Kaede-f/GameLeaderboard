-- MySQL 8.0.16+ (enforced CHECK constraints), InnoDB.
-- The caller must select the schema. This script does not create/select a database.
-- Existing tables are left untouched; this is initialization, not a schema migration.

CREATE TABLE IF NOT EXISTS seasons (
    season_id INT NOT NULL,
    start_time BIGINT NOT NULL,
    end_time BIGINT NOT NULL,
    status TINYINT NOT NULL DEFAULT 0,
    PRIMARY KEY (season_id),
    CONSTRAINT chk_seasons_id CHECK (season_id > 0),
    CONSTRAINT chk_seasons_start CHECK (start_time > 0),
    CONSTRAINT chk_seasons_end CHECK (end_time > start_time),
    CONSTRAINT chk_seasons_status CHECK (status IN (0, 1, 2)),
    CONSTRAINT chk_seasons_duration CHECK (
        CAST(end_time AS DECIMAL(20,0)) - CAST(start_time AS DECIMAL(20,0)) BETWEEN 1 AND 31449600
    )
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS player_season_stats (
    uid INT NOT NULL,
    season_id INT NOT NULL,
    score INT NOT NULL DEFAULT 0,
    wins INT NOT NULL DEFAULT 0,
    total_games INT NOT NULL DEFAULT 0,
    score_reached_at BIGINT NULL DEFAULT NULL,
    highest_score INT NOT NULL DEFAULT 0,
    PRIMARY KEY (uid, season_id),
    KEY idx_player_season_stats_season (season_id),
    CONSTRAINT fk_player_season_stats_season
        FOREIGN KEY (season_id) REFERENCES seasons (season_id),
    CONSTRAINT chk_player_season_stats_uid CHECK (uid BETWEEN 100000000 AND 199999999),
    CONSTRAINT chk_player_season_stats_score CHECK (score BETWEEN 0 AND 735),
    CONSTRAINT chk_player_season_stats_games
        CHECK (wins >= 0 AND total_games >= 0 AND wins <= total_games),
    CONSTRAINT chk_player_season_stats_reached_at CHECK (
        (total_games = 0 AND score_reached_at IS NULL)
        OR (total_games > 0 AND score_reached_at IS NOT NULL AND score_reached_at > 0)
    ),
    CONSTRAINT chk_player_season_stats_highest_score
        CHECK (highest_score >= score AND highest_score <= 735)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS match_settlements (
    match_id BIGINT NOT NULL,
    uid INT NOT NULL,
    season_id INT NOT NULL,
    match_sequence INT NOT NULL,
    is_win BOOLEAN NOT NULL,
    start_time BIGINT NOT NULL,
    end_time BIGINT NOT NULL,
    score_before INT NOT NULL,
    score_after INT NOT NULL,
    PRIMARY KEY (match_id, uid),
    UNIQUE KEY uq_match_settlements_player_sequence (uid, season_id, match_sequence),
    CONSTRAINT fk_match_settlements_player_season
        FOREIGN KEY (uid, season_id) REFERENCES player_season_stats (uid, season_id),
    CONSTRAINT chk_match_settlements_id CHECK (match_id > 0),
    CONSTRAINT chk_match_settlements_sequence CHECK (match_sequence > 0),
    CONSTRAINT chk_match_settlements_is_win CHECK (is_win IN (0, 1)),
    CONSTRAINT chk_match_settlements_start CHECK (start_time > 0),
    CONSTRAINT chk_match_settlements_end CHECK (end_time > start_time),
    CONSTRAINT chk_match_settlements_before CHECK (score_before BETWEEN 0 AND 735),
    CONSTRAINT chk_match_settlements_after CHECK (score_after BETWEEN 0 AND 735)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS leaderboard_outbox (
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
    last_error_code VARCHAR(64) NULL DEFAULT NULL,
    failed_at BIGINT NULL DEFAULT NULL,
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
    CONSTRAINT chk_outbox_status_v2 CHECK (status IN (0, 1, 2)),
    CONSTRAINT chk_outbox_retry CHECK (retry_count >= 0),
    CONSTRAINT chk_outbox_created CHECK (created_at > 0),
    CONSTRAINT chk_outbox_next_retry CHECK (next_retry_at >= created_at),
    CONSTRAINT chk_outbox_error_code CHECK (last_error_code IS NULL OR CHAR_LENGTH(last_error_code) BETWEEN 1 AND 64),
    CONSTRAINT chk_outbox_lifecycle CHECK (
        (status = 0 AND completed_at IS NULL AND failed_at IS NULL)
        OR (status = 1 AND completed_at IS NOT NULL AND completed_at >= created_at AND failed_at IS NULL)
        OR (status = 2 AND completed_at IS NULL AND failed_at IS NOT NULL AND failed_at >= created_at
            AND retry_count > 0 AND last_error_code IS NOT NULL AND CHAR_LENGTH(last_error_code) > 0)
    )
) ENGINE=InnoDB;
