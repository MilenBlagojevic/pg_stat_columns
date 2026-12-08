-- Regression tests for pg_stat_columns 0.9 (PostgreSQL 19+)

CREATE EXTENSION pg_stat_columns;

-- Clean slate and verify pg_stat_columns_info()
SELECT pg_stat_columns_reset();
SELECT entry_count, max_entries, skipped, stats_reset IS NOT NULL AS has_reset_ts, stats_kind
FROM pg_stat_columns_info();

-- Querying pg_stat_columns itself must NOT create stats entries for the view
SELECT count(*) FROM pg_stat_columns;
SELECT pg_stat_force_next_flush();
SELECT relname FROM pg_stat_columns WHERE relname LIKE 'pg_stat_columns%';
SELECT entry_count FROM pg_stat_columns_info();

-- 1. Basic INSERT, SELECT (Seq Scan, Index Scan, Index-Only Scan), UPDATE
CREATE TABLE col_test (
    id int PRIMARY KEY,
    a text,
    b int,
    unused_col text
);

INSERT INTO col_test (id, a, b)
SELECT g, 'val ' || g, g
FROM generate_series(1, 1000) AS g;
ANALYZE col_test;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, insert_count, update_count,
       select_rows, insert_rows, update_rows,
       last_insert IS NOT NULL AS has_ins_ts
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- Seq Scan aggregate
SELECT count(a) FROM col_test;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname = 'a';

-- Point Index Scan
SELECT a FROM col_test WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname IN ('id', 'a')
ORDER BY attnum;

-- Index-Only Scan (VACUUM updates visibility map)
VACUUM col_test;
SELECT id FROM col_test WHERE id <= 25 ORDER BY id LIMIT 3;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname = 'id';

-- Bulk UPDATE and point UPDATE via PK Index Scan
SELECT pg_stat_columns_reset();
UPDATE col_test SET a = 'bulk';
UPDATE col_test SET a = 'point' WHERE id = 1;
UPDATE col_test SET b = 999 WHERE id = -1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, update_count, update_rows,
       last_update IS NOT NULL AS has_upd_ts
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- EXPLAIN (without ANALYZE) must NOT increment counters
EXPLAIN (COSTS OFF) UPDATE col_test SET a = 'noop' WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname = 'a';

-- INSERT ... ON CONFLICT DO UPDATE (2 inserts + 3 conflict updates)
SELECT pg_stat_columns_reset();
INSERT INTO col_test (id, a, b)
VALUES (1, 'c1', 10), (2, 'c2', 20), (3, 'c3', 30), (1001, 'n1', 40), (1002, 'n2', 50)
ON CONFLICT (id) DO UPDATE SET a = EXCLUDED.a;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- 2. User views: stats recorded on underlying table, NOT on the view
SELECT pg_stat_columns_reset();
CREATE VIEW col_test_view AS SELECT id, a FROM col_test;
SELECT id, a FROM col_test_view WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname FROM pg_stat_columns WHERE relname = 'col_test_view';
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;
DROP VIEW col_test_view;

-- 3. Parallel Seq Scan: workers must NOT inflate select_count (review #1)
SELECT pg_stat_columns_reset();
CREATE TABLE par_test (id int, v int);
INSERT INTO par_test SELECT g, g FROM generate_series(1, 50000) AS g;
ANALYZE par_test;
SELECT pg_stat_columns_reset();
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
SELECT sum(v) FROM par_test;
RESET max_parallel_workers_per_gather;
RESET min_parallel_table_scan_size;
RESET parallel_tuple_cost;
RESET parallel_setup_cost;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'par_test'
ORDER BY attnum;
DROP TABLE par_test;

-- 4. track = 'top' vs 'all' for CALL, DO blocks, and AFTER triggers (review #2)
SELECT pg_stat_columns_reset();
CREATE TABLE nest_tbl (id int PRIMARY KEY, v int);
CREATE TABLE nest_audit (id int);
INSERT INTO nest_tbl VALUES (1, 10);

CREATE PROCEDURE p_read_nest() LANGUAGE plpgsql AS $$
DECLARE
    x int;
BEGIN
    SELECT v INTO x FROM nest_tbl WHERE id = 1;
END;
$$;

CREATE FUNCTION trg_nest_audit() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    INSERT INTO nest_audit (id) VALUES (NEW.id);
    RETURN NEW;
END;
$$;

CREATE TRIGGER t_nest_audit
AFTER UPDATE ON nest_tbl
FOR EACH ROW EXECUTE FUNCTION trg_nest_audit();

SELECT pg_stat_columns_reset();
SET pg_stat_columns.track = 'top';
CALL p_read_nest();
DO $$
DECLARE
    x int;
BEGIN
    SELECT v INTO x FROM nest_tbl WHERE id = 1;
END;
$$;
UPDATE nest_tbl SET v = 20 WHERE id = 1;
SELECT pg_stat_force_next_flush();
-- Under track = 'top': CALL/DO reads and AFTER trigger audit insert are NOT counted
SELECT relname, attname, select_count, insert_count, update_count
FROM pg_stat_columns
WHERE relname IN ('nest_tbl', 'nest_audit')
ORDER BY relname, attnum;

-- Under track = 'all': CALL, DO, and AFTER trigger ARE counted
SET pg_stat_columns.track = 'all';
CALL p_read_nest();
DO $$
DECLARE
    x int;
BEGIN
    SELECT v INTO x FROM nest_tbl WHERE id = 1;
END;
$$;
UPDATE nest_tbl SET v = 30 WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, insert_count, update_count
FROM pg_stat_columns
WHERE relname IN ('nest_tbl', 'nest_audit')
ORDER BY relname, attnum;
RESET pg_stat_columns.track;

DROP TRIGGER t_nest_audit ON nest_tbl;
DROP FUNCTION trg_nest_audit();
DROP PROCEDURE p_read_nest();
DROP TABLE nest_audit;
DROP TABLE nest_tbl;

-- 5. Self-join must count statement ONCE and not double-count select_rows (review #3)
SELECT pg_stat_columns_reset();
CREATE TABLE emp (id int PRIMARY KEY, mgr int);
INSERT INTO emp SELECT g, (g % 10) + 1 FROM generate_series(1, 100) AS g;
ANALYZE emp;
SELECT pg_stat_columns_reset();
SELECT count(*) FROM emp a JOIN emp b ON a.mgr = b.mgr;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'emp'
ORDER BY attnum;

-- 6. LEFT JOIN against empty table must NOT credit rows to empty table (review #4)
CREATE TABLE empty_t (id int PRIMARY KEY, x int);
ANALYZE empty_t;
SELECT pg_stat_columns_reset();
SELECT count(*) FROM emp LEFT JOIN empty_t ON emp.id = empty_t.id WHERE empty_t.x IS NULL;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname IN ('emp', 'empty_t')
ORDER BY relname, attnum;
DROP TABLE empty_t;
DROP TABLE emp;

-- 7. Partitioned table: SELECT sum(v), UPDATE, and routed INSERT (review #4)
SELECT pg_stat_columns_reset();
CREATE TABLE part_test (id int, val int) PARTITION BY RANGE (id);
CREATE TABLE part_test_1 PARTITION OF part_test FOR VALUES FROM (1) TO (501);
CREATE TABLE part_test_2 PARTITION OF part_test FOR VALUES FROM (501) TO (1001);

INSERT INTO part_test (id, val) SELECT g, g FROM generate_series(1, 1000) AS g;
SELECT sum(val) FROM part_test;
UPDATE part_test SET val = val + 1 WHERE id <= 750;
SELECT pg_stat_force_next_flush();
-- sum(val) scanned 1000 rows across both partitions (not 1!)
SELECT relname, attname, select_count, select_rows, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'part_test'
ORDER BY attnum;
DROP TABLE part_test;

-- 8. Nested empty-bitmap query (SELECT count(*)) must NOT leak into outer select_rows (review #7)
SELECT pg_stat_columns_reset();
CREATE TABLE leak_tbl (id int PRIMARY KEY, v int);
INSERT INTO leak_tbl SELECT g, g FROM generate_series(1, 500) AS g;
ANALYZE leak_tbl;

CREATE FUNCTION count_leak_tbl() RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE
    cnt bigint;
BEGIN
    SELECT count(*) INTO cnt FROM leak_tbl;
    RETURN cnt;
END;
$$;

SELECT pg_stat_columns_reset();
SELECT id, count_leak_tbl() FROM leak_tbl WHERE id = 1;
SELECT pg_stat_force_next_flush();
-- Outer query read 1 row via PK; inner count(*) scanned 500 rows and must be subtracted
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'leak_tbl'
ORDER BY attnum;

DROP FUNCTION count_leak_tbl();
DROP TABLE leak_tbl;

-- 9. Unconsumed data-modifying CTE finished in ExecutorFinish (review #8)
SELECT pg_stat_columns_reset();
CREATE TABLE cte_tbl (id int PRIMARY KEY, v int);
INSERT INTO cte_tbl SELECT g, g FROM generate_series(1, 20) AS g;
SELECT pg_stat_columns_reset();
WITH u AS (
    UPDATE cte_tbl SET v = v + 1 WHERE id <= 10 RETURNING id
)
SELECT 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'cte_tbl' AND attname = 'v';
DROP TABLE cte_tbl;

-- 10. bigserial / IDENTITY / DEFAULT / GENERATED STORED vs VIRTUAL + track_defaults
SELECT pg_stat_columns_reset();
CREATE TABLE serial_test (
    id bigserial PRIMARY KEY,
    ident_col int GENERATED ALWAYS AS IDENTITY,
    name text,
    created_at timestamptz DEFAULT now(),
    name_upper text GENERATED ALWAYS AS (upper(name)) STORED,
    name_lower text GENERATED ALWAYS AS (lower(name)) VIRTUAL,
    opt_null text
);

INSERT INTO serial_test (name) VALUES ('milen');
INSERT INTO serial_test DEFAULT VALUES;
INSERT INTO serial_test (id, name) VALUES (100, 'explicit');
SET pg_stat_columns.track_defaults = off;
INSERT INTO serial_test (name) VALUES ('no_defaults');
RESET pg_stat_columns.track_defaults;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'serial_test'
ORDER BY attnum;
DROP TABLE serial_test;

-- 11. Transactional DROP COLUMN (ROLLBACK vs COMMIT) & DROP TABLE
SELECT pg_stat_columns_reset();
UPDATE col_test SET a = 'drop_check' WHERE id = 1;
BEGIN;
ALTER TABLE col_test DROP COLUMN a;
ROLLBACK;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname = 'a';

ALTER TABLE col_test DROP COLUMN a;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- Confirm pg_stat_columns NEVER tracked itself or any view
SELECT DISTINCT relname FROM pg_stat_columns ORDER BY relname;

DROP TABLE col_test;
SELECT pg_stat_columns_reset();
SELECT entry_count, skipped FROM pg_stat_columns_info();
DROP EXTENSION pg_stat_columns;
