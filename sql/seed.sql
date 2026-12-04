-- Optional development data; run separately after schema.sql in an explicitly selected schema.
-- Plain INSERT deliberately reports duplicate keys instead of changing existing rows.
-- Run without the mysql client's --force option, so an error stops the batch.
START TRANSACTION;

INSERT INTO seasons (season_id, start_time, end_time, status)
VALUES (1, 1795564800, 1803340800, 0);

INSERT INTO player_season_stats
    (uid, season_id, score, wins, total_games, score_reached_at, highest_score)
VALUES (100000001, 1, 93, 60, 100, 1795620000, 100);

COMMIT;
