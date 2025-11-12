-- Stage 8 migration for a database loaded by stages 2-7 (no reload needed): add the changelog and
-- make sure the 'epoch' row exists. Idempotent. Run: scripts/migrate_stage8.sh
CREATE TABLE IF NOT EXISTS graph_changelog (
  seq         BIGINT UNSIGNED   NOT NULL,
  pos         SMALLINT UNSIGNED NOT NULL,
  edge_id     INT UNSIGNED      NOT NULL,
  src_node    INT UNSIGNED      NOT NULL,
  dst_node    INT UNSIGNED      NOT NULL,
  old_cost_ms INT UNSIGNED      NOT NULL,
  new_cost_ms INT UNSIGNED      NOT NULL,
  created_at  TIMESTAMP(3)      NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
  PRIMARY KEY (seq, pos)
) ENGINE=InnoDB;
INSERT IGNORE INTO graph_meta (k, v) VALUES ('epoch', 0);
