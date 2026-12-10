-- GL-006-T01: MySQL 8.0.16+, InnoDB, legacy EMPTY match_settlements only.
-- The caller MUST select the intended schema and stop writers before running.
-- No USE, database creation, data deletion, backfill, or privilege changes.
-- Do NOT run the client with --force (continue-on-error).
-- DDL implicitly commits; a surrounding transaction cannot undo a success.
--
-- Preflight is diagnostic only. The single atomic COPY ALTER below is the guard:
-- existing rows would receive an implicit zero for the new NOT NULL INT,
-- violating the enforced positive CHECK. The ALTER must fail without changing
-- the original table or data. Never supply a DEFAULT or fabricate sequences.
-- A nonempty legacy table requires a separately reviewed migration plan.
-- Already upgraded / unexpected schemas fail rather than silently being skipped.

SELECT CASE WHEN EXISTS (SELECT 1 FROM match_settlements LIMIT 1)
    THEN 'STOP: legacy history is nonempty, migration will fail, do not invent sequences'
    ELSE 'EMPTY legacy history: attempting GL-006-T01 migration'
END AS migration_preflight;

ALTER TABLE match_settlements
    ADD COLUMN match_sequence INT NOT NULL AFTER season_id,
    ADD CONSTRAINT chk_match_settlements_sequence CHECK (match_sequence > 0),
    ADD UNIQUE KEY uq_match_settlements_player_sequence (uid, season_id, match_sequence),
    DROP INDEX idx_match_settlements_player_season,
    ALGORITHM=COPY,
    LOCK=EXCLUSIVE;
