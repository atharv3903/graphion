-- Stage 5: the same graph with node ids in OSM-id order instead of Hilbert order, for the
-- block-cache ordering comparison (E2b). Kept separate so the real graph in `graphion` is untouched.
CREATE DATABASE IF NOT EXISTS graphion_osm;
GRANT ALL PRIVILEGES ON graphion_osm.* TO 'graphion'@'%';
