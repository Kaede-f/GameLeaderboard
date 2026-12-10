-- Frozen pre-GL-006 schema fixture, used ONLY in newly created test databases.
-- Not an initialization or migration script for deployment.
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
    CONSTRAINT chk_seasons_status CHECK (status IN (0, 1, 2))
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
    is_win BOOLEAN NOT NULL,
    start_time BIGINT NOT NULL,
    end_time BIGINT NOT NULL,
    score_before INT NOT NULL,
    score_after INT NOT NULL,
    PRIMARY KEY (match_id, uid),
    KEY idx_match_settlements_player_season (uid, season_id),
    CONSTRAINT fk_match_settlements_player_season
        FOREIGN KEY (uid, season_id) REFERENCES player_season_stats (uid, season_id),
    CONSTRAINT chk_match_settlements_id CHECK (match_id > 0),
    CONSTRAINT chk_match_settlements_is_win CHECK (is_win IN (0, 1)),
    CONSTRAINT chk_match_settlements_start CHECK (start_time > 0),
    CONSTRAINT chk_match_settlements_end CHECK (end_time > start_time),
    CONSTRAINT chk_match_settlements_before CHECK (score_before BETWEEN 0 AND 735),
    CONSTRAINT chk_match_settlements_after CHECK (score_after BETWEEN 0 AND 735)
) ENGINE=InnoDB;
