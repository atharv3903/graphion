-- Graphion schema v2 (stage 2).
-- Statements are separated by ';' at end of line (the loader splits on that).

DROP TABLE IF EXISTS edges;
DROP TABLE IF EXISTS nodes;
DROP TABLE IF EXISTS edges_v1;
DROP TABLE IF EXISTS graph_meta;
DROP TABLE IF EXISTS graph_changelog;

-- Stage 8 (#6): durable changelog. seq IS the graph epoch: writers serialise on the graph_meta
-- 'epoch' row (SELECT ... FOR UPDATE), so seq order = commit order, with no gaps. Not AUTO_INCREMENT:
-- auto-increment ids are allocated at insert time, but transactions commit in another order, so a
-- tailer reading "seq > last" could skip a late-committing lower id forever.
-- One transaction = one seq; a batch of edges shares it (pos = position in the batch).
-- Cost columns: 4294967295 = closed.
CREATE TABLE graph_changelog (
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

-- Dense node ids 0..N-1 in Hilbert order: consecutive ids are spatial neighbours.
CREATE TABLE nodes (
  node_id INT UNSIGNED NOT NULL PRIMARY KEY,
  osm_id  BIGINT       NOT NULL,
  lat_e7  INT          NOT NULL,        -- degrees x 1e7, fixed point
  lon_e7  INT          NOT NULL,
  UNIQUE KEY uk_osm (osm_id)
) ENGINE=InnoDB;

-- Forward adjacency. InnoDB stores rows in primary-key order (clustered index), so all edges of
-- one node are physically contiguous, and so are all edges of 128 consecutive nodes (one block):
-- "adjacency of node u" and "adjacency of block b" are each a single range scan.
CREATE TABLE edges (
  src_node        INT UNSIGNED      NOT NULL,
  edge_seq        SMALLINT UNSIGNED NOT NULL,  -- ordinal within src_node
  dst_node        INT UNSIGNED      NOT NULL,
  edge_id         INT UNSIGNED      NOT NULL,  -- stable id used by the update API
  length_m        INT UNSIGNED      NOT NULL,
  base_speed_kmph TINYINT UNSIGNED  NOT NULL,  -- free-flow speed from OSM
  cur_speed_kmph  TINYINT UNSIGNED  NOT NULL,  -- current speed (updates change this; invariant cur <= base)
  closed          TINYINT(1)        NOT NULL DEFAULT 0,
  PRIMARY KEY (src_node, edge_seq),
  UNIQUE KEY uk_edge (edge_id)
) ENGINE=InnoDB;

-- The Go v1 layout, kept only to measure the difference: auto-increment primary key in insertion
-- order, raw OSM ids, and a SECONDARY index on src_node. A lookup by src_node walks the secondary
-- index and then does one primary-key lookup per matching row, in rows scattered across pages.
CREATE TABLE edges_v1 (
  edge_id    BIGINT     NOT NULL AUTO_INCREMENT PRIMARY KEY,
  src_node   BIGINT     NOT NULL,
  dst_node   BIGINT     NOT NULL,
  distance_m INT        NOT NULL,
  speed_kmph INT        NOT NULL,
  closed     TINYINT(1) NOT NULL DEFAULT 0,
  INDEX ix_src (src_node),
  INDEX ix_dst (dst_node)
) ENGINE=InnoDB;

-- Key/value metadata about the loaded graph (counts, block size, bbox, checksum; epoch from stage 8).
CREATE TABLE graph_meta (
  k VARCHAR(32) NOT NULL PRIMARY KEY,
  v BIGINT      NOT NULL
) ENGINE=InnoDB;
