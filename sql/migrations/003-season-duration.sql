-- MySQL 8.0.16+, InnoDB. Caller explicitly selects schema; review/backup first.
-- Run only after resolving all reported incompatible seasons through a reviewed
-- business plan. Never silently change dates, history, or delete existing data.
-- Diagnostic preflight only: the atomic validating ALTER is the actual guard.
-- DDL implicitly commits. Stop writers; do not use --force. No USE or grants.
-- Repeated migration fails instead of silently accepting an unexpected schema.

SELECT season_id, start_time, end_time
FROM seasons
WHERE start_time <= 0 OR end_time <= start_time
   OR CAST(end_time AS DECIMAL(20,0)) - CAST(start_time AS DECIMAL(20,0)) > 31449600;

ALTER TABLE seasons
    ADD CONSTRAINT chk_seasons_duration CHECK (
        CAST(end_time AS DECIMAL(20,0)) - CAST(start_time AS DECIMAL(20,0)) BETWEEN 1 AND 31449600
    ),
    ALGORITHM=COPY,
    LOCK=EXCLUSIVE;
