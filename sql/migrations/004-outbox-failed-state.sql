-- MySQL 8.0.16+, InnoDB. Explicitly select schema, review/backup, stop writers.
-- Only this NEW migration: never re-run 001/002/003 on the development database.
-- Atomic validating DDL, implicit commit; no data repair, grants, or --force.
-- Old Pending/Completed rows retain all values; new nullable diagnostics are NULL.
-- A repeat or unexpected schema fails rather than silently skipping.
ALTER TABLE leaderboard_outbox
    ADD COLUMN last_error_code VARCHAR(64) NULL DEFAULT NULL,
    ADD COLUMN failed_at BIGINT NULL DEFAULT NULL,
    DROP CHECK chk_outbox_status,
    DROP CHECK chk_outbox_completed,
    ADD CONSTRAINT chk_outbox_status_v2 CHECK (status IN (0, 1, 2)),
    ADD CONSTRAINT chk_outbox_error_code CHECK (last_error_code IS NULL OR CHAR_LENGTH(last_error_code) BETWEEN 1 AND 64),
    ADD CONSTRAINT chk_outbox_lifecycle CHECK (
        (status = 0 AND completed_at IS NULL AND failed_at IS NULL)
        OR (status = 1 AND completed_at IS NOT NULL AND completed_at >= created_at AND failed_at IS NULL)
        OR (status = 2 AND completed_at IS NULL AND failed_at IS NOT NULL AND failed_at >= created_at
            AND retry_count > 0 AND last_error_code IS NOT NULL AND CHAR_LENGTH(last_error_code) > 0)
    ),
    ALGORITHM=COPY,
    LOCK=EXCLUSIVE;
