-- Separate database for integration tests, so tests never overwrite the real graph in `graphion`.
CREATE DATABASE IF NOT EXISTS graphion_test;
GRANT ALL PRIVILEGES ON graphion_test.* TO 'graphion'@'%';
