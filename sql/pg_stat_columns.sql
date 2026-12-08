-- Regression tests for pg_stat_columns 0.9 (PostgreSQL 19+)

CREATE EXTENSION pg_stat_columns;

-- Clean slate
SELECT pg_stat_columns_reset();

-- Querying pg_stat_columns itself must NOT create stats entries for the view!
SELECT count(*) FROM pg_stat_columns;
SELECT pg_stat_force_next_flush();
SELECT relname FROM pg_stat_columns WHERE relname LIKE 'pg_stat_columns%';

-- Verify info function (still 0 entries!)
SELECT entry_count, max_entries, stats_kind FROM pg_stat_columns_info();

-- Create test table
CREATE TABLE col_test (
    id int PRIMARY KEY,
    a text,
    b int,
    unused_col text
);

-- 1. Bulk INSERT of 1000 rows into subset of columns
INSERT INTO col_test (id, a, b)
SELECT g, 'val ' || g, g
FROM generate_series(1, 1000) AS g;

SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, insert_count, update_count,
       select_rows, insert_rows, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 2. SELECT 1000 rows (seq scan)
SELECT count(a) FROM col_test;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 3. SELECT via Index Scan (10 rows)
SELECT id, b FROM col_test WHERE id <= 10;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 4. SELECT via Index-Only Scan (VACUUM sets visibility map so IOS is chosen)
VACUUM col_test;
SELECT id FROM col_test WHERE id <= 25;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname = 'id';

-- 5. User view: stats recorded on underlying table col_test, NOT on the view!
CREATE VIEW col_test_view AS SELECT id, a FROM col_test;
SELECT * FROM col_test_view WHERE id <= 5;
SELECT pg_stat_force_next_flush();
SELECT relname FROM pg_stat_columns WHERE relname = 'col_test_view';
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname IN ('id', 'a')
ORDER BY attnum;
DROP VIEW col_test_view;

-- 6. Bulk UPDATE of all 1000 rows on column a
UPDATE col_test SET a = 'milen upd 2';
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, update_count, select_rows, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 6b. Point UPDATE via Index Scan on PK (id = 1): must increment id.select_rows (+1) and a.update_rows (+1)
ANALYZE col_test;
SELECT pg_stat_columns_reset();
UPDATE col_test SET a = 'milen upd 12312' WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 6c. Point SELECT via Index Scan on PK (id = 1): must increment select_rows (+1)
SELECT a FROM col_test WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 7. UPDATE matching 0 rows increments update_count (+1) but update_rows (+0)
UPDATE col_test SET b = 999 WHERE id = -1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 8. INSERT ... ON CONFLICT DO UPDATE (2 new inserts + 3 conflict updates)
INSERT INTO col_test (id, a, b)
VALUES (1, 'c1', 10), (2, 'c2', 20), (3, 'c3', 30), (1001, 'n1', 40), (1002, 'n2', 50)
ON CONFLICT (id) DO UPDATE SET a = EXCLUDED.a;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 9. Partitioned table SELECT, INSERT, UPDATE
CREATE TABLE part_test (id int, val text) PARTITION BY RANGE (id);
CREATE TABLE part_test_1 PARTITION OF part_test FOR VALUES FROM (1) TO (51);
CREATE TABLE part_test_2 PARTITION OF part_test FOR VALUES FROM (51) TO (101);

INSERT INTO part_test (id, val) SELECT g, 'p' || g FROM generate_series(1, 100) AS g;
SELECT id, val FROM part_test WHERE id <= 40;
UPDATE part_test SET val = 'updated' WHERE id <= 75;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'part_test'
ORDER BY attnum;

DROP TABLE part_test;

-- 10. bigserial / IDENTITY / DEFAULT / GENERATED STORED vs VIRTUAL + track_defaults GUC
CREATE TABLE serial_test (
    id bigserial PRIMARY KEY,
    ident_col int GENERATED ALWAYS AS IDENTITY,
    name text,
    created_at timestamptz DEFAULT now(),
    name_upper text GENERATED ALWAYS AS (upper(name)) STORED,
    name_lower text GENERATED ALWAYS AS (lower(name)) VIRTUAL,
    opt_null text
);

-- Default track_defaults = on: id, ident_col, name, created_at, name_upper tracked;
-- name_lower (VIRTUAL) and opt_null (no default) NOT tracked
INSERT INTO serial_test (name) VALUES ('milen');
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'serial_test'
ORDER BY attnum;

-- INSERT ... DEFAULT VALUES increments all defaulted/identity/stored cols
INSERT INTO serial_test DEFAULT VALUES;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'serial_test'
ORDER BY attnum;

-- Explicit id must NOT be double-counted
INSERT INTO serial_test (id, name) VALUES (100, 'explicit');
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'serial_test'
ORDER BY attnum;

-- With track_defaults = off, only explicitly named column (name) increments
SET pg_stat_columns.track_defaults = off;
INSERT INTO serial_test (name) VALUES ('no_defaults');
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'serial_test'
ORDER BY attnum;
RESET pg_stat_columns.track_defaults;

DROP TABLE serial_test;

-- 11. Confirm pg_stat_columns NEVER tracked itself or any view
SELECT DISTINCT relname FROM pg_stat_columns ORDER BY relname;

DROP TABLE col_test;
SELECT pg_stat_columns_reset();
SELECT entry_count FROM pg_stat_columns_info();
DROP EXTENSION pg_stat_columns;
