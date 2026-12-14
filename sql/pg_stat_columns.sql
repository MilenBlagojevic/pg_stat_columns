-- Regression tests for pg_stat_columns 0.9 (PostgreSQL 18+)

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

-- =========================================================================
-- 1. Regular INSERT and number of rows (single-row + multi-row batch)
-- =========================================================================
CREATE TABLE col_test (
    id int PRIMARY KEY,
    a text,
    b int,
    unused_col text
);

INSERT INTO col_test (id, a, b) VALUES (1, 'first', 10);
INSERT INTO col_test (id, a, b)
SELECT g, 'val ' || g, g
FROM generate_series(2, 1000) AS g;
ANALYZE col_test;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, insert_count, update_count,
       select_rows, insert_rows, update_rows,
       last_insert IS NOT NULL AS has_ins_ts
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- =========================================================================
-- 2. INSERT INTO with generated columns (STORED vs VIRTUAL), bigserial,
--    IDENTITY, DEFAULT, and track_defaults toggle
-- =========================================================================
SELECT pg_stat_columns_reset();
CREATE TABLE gen_test (
    id bigserial PRIMARY KEY,
    ident_col int GENERATED ALWAYS AS IDENTITY,
    name text,
    created_at timestamptz DEFAULT now(),
    name_upper text GENERATED ALWAYS AS (upper(name)) STORED,
    name_lower text GENERATED ALWAYS AS (lower(name)) VIRTUAL,
    opt_null text
);

-- Single-row + multi-row INSERT with track_defaults = on (default)
INSERT INTO gen_test (name) VALUES ('milen');
INSERT INTO gen_test (name) SELECT 'user_' || g FROM generate_series(1, 4) AS g;
INSERT INTO gen_test DEFAULT VALUES;
-- Explicit id must NOT be double-counted
INSERT INTO gen_test (id, name) VALUES (100, 'explicit');
-- With track_defaults = off, only explicitly named column (name) increments
SET pg_stat_columns.track_defaults = off;
INSERT INTO gen_test (name) VALUES ('no_defaults');
RESET pg_stat_columns.track_defaults;
SELECT pg_stat_force_next_flush();
-- Expected:
--   id, ident_col, created_at, name_upper: 4 stmts, 7 rows (1 + 4 + 1 + 1)
--   name: 4 stmts, 7 rows (1 + 4 + 1 + 1; DEFAULT VALUES did not name name)
--   name_lower (VIRTUAL) and opt_null (no default): not present
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'gen_test'
ORDER BY attnum;
DROP TABLE gen_test;

-- =========================================================================
-- 3. Regular SELECT (Seq Scan, Index Scan, Index-Only Scan, count(*))
-- =========================================================================
SELECT pg_stat_columns_reset();

-- count(*) references no columns -> nothing recorded
SELECT count(*) FROM col_test;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- Seq Scan aggregate on column a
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

-- =========================================================================
-- 4. SELECT joining 2 tables (INNER JOIN, LEFT JOIN empty table, self-join)
-- =========================================================================
SELECT pg_stat_columns_reset();
CREATE TABLE j_orders (
    order_id int PRIMARY KEY,
    cust_id int NOT NULL,
    amount int NOT NULL,
    notes text
);
CREATE TABLE j_customers (
    cust_id int PRIMARY KEY,
    cust_name text NOT NULL,
    unused_tag text
);
INSERT INTO j_customers (cust_id, cust_name)
SELECT g, 'cust_' || g FROM generate_series(1, 500) AS g;
INSERT INTO j_orders (order_id, cust_id, amount)
SELECT g, ((g - 1) % 500) + 1, g * 10 FROM generate_series(1, 1000) AS g;
ANALYZE j_customers;
ANALYZE j_orders;
SELECT pg_stat_columns_reset();

-- 2-table INNER JOIN: reads j_orders(cust_id, amount) and j_customers(cust_id, cust_name)
SELECT sum(o.amount), count(c.cust_name)
FROM j_orders o
JOIN j_customers c ON o.cust_id = c.cust_id;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname IN ('j_orders', 'j_customers')
ORDER BY relname, attnum;

-- 2-table point INNER JOIN via PKs (1 row on each table)
SELECT pg_stat_columns_reset();
SELECT o.order_id, o.amount, c.cust_name
FROM j_orders o
JOIN j_customers c ON o.cust_id = c.cust_id
WHERE o.order_id = 5;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname IN ('j_orders', 'j_customers')
ORDER BY relname, attnum;

DROP TABLE j_orders;
DROP TABLE j_customers;

-- Self-join must count statement ONCE and not double-count select_rows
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

-- LEFT JOIN against empty table must NOT credit rows to empty table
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

-- =========================================================================
-- 5. Regular UPDATE (bulk, single-row PK, expression read+write, 0-row, EXPLAIN)
-- =========================================================================
SELECT pg_stat_columns_reset();
UPDATE col_test SET a = 'bulk';
UPDATE col_test SET a = 'point' WHERE id = 1;
UPDATE col_test SET b = b + 5 WHERE id <= 10;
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

-- =========================================================================
-- 6. INSERT ... ON CONFLICT (DO UPDATE and DO NOTHING)
-- =========================================================================
SELECT pg_stat_columns_reset();
-- 2 new inserts + 3 conflict updates
INSERT INTO col_test (id, a, b)
VALUES (1, 'c1', 10), (2, 'c2', 20), (3, 'c3', 30), (1001, 'n1', 40), (1002, 'n2', 50)
ON CONFLICT (id) DO UPDATE SET a = EXCLUDED.a;
-- 1 new insert + 2 skipped conflicts (DO NOTHING)
INSERT INTO col_test (id, a, b)
VALUES (1, 'skip1', 1), (2, 'skip2', 2), (1003, 'n3', 60)
ON CONFLICT (id) DO NOTHING;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- =========================================================================
-- 7. MERGE (INSERT + UPDATE + DELETE in one statement)
-- =========================================================================
SELECT pg_stat_columns_reset();
CREATE TABLE m_target (
    id int PRIMARY KEY,
    val text,
    qty int,
    unused_col text
);
CREATE TABLE m_source (
    id int PRIMARY KEY,
    val text,
    qty int,
    action_flag text
);
INSERT INTO m_target (id, val, qty) VALUES
    (1, 'old1', 10),
    (2, 'old2', 20),
    (3, 'old3', 30);
INSERT INTO m_source (id, val, qty, action_flag) VALUES
    (1, 'upd1', 100, 'u'),
    (2, 'upd2', 200, 'u'),
    (3, 'del3', 0,   'd'),
    (4, 'new4', 400, 'i'),
    (5, 'new5', 500, 'i'),
    (6, 'new6', 600, 'i');
ANALYZE m_target;
ANALYZE m_source;
SELECT pg_stat_columns_reset();

-- Expect: 2 matched updates, 1 matched delete, 3 non-matched inserts
MERGE INTO m_target t
USING m_source s ON t.id = s.id
WHEN MATCHED AND s.action_flag = 'd' THEN
    DELETE
WHEN MATCHED THEN
    UPDATE SET val = s.val, qty = t.qty + s.qty
WHEN NOT MATCHED THEN
    INSERT (id, val, qty) VALUES (s.id, s.val, s.qty);

SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname IN ('m_target', 'm_source')
ORDER BY relname, attnum;

DROP TABLE m_source;
DROP TABLE m_target;

-- =========================================================================
-- 8. User views: stats recorded on underlying table, NOT on the view
-- =========================================================================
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

-- =========================================================================
-- 9. Parallel Seq Scan: workers must NOT inflate select_count
-- =========================================================================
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

-- =========================================================================
-- 10. track = 'top' vs 'all' for CALL, DO blocks, and AFTER triggers
-- =========================================================================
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
SELECT relname, attname, select_count, insert_count, update_count
FROM pg_stat_columns
WHERE relname IN ('nest_tbl', 'nest_audit')
ORDER BY relname, attnum;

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

-- =========================================================================
-- 11. Partitioned table: SELECT sum(val), UPDATE, and routed INSERT
-- =========================================================================
SELECT pg_stat_columns_reset();
CREATE TABLE part_test (id int, val int) PARTITION BY RANGE (id);
CREATE TABLE part_test_1 PARTITION OF part_test FOR VALUES FROM (1) TO (501);
CREATE TABLE part_test_2 PARTITION OF part_test FOR VALUES FROM (501) TO (1001);

INSERT INTO part_test (id, val) SELECT g, g FROM generate_series(1, 1000) AS g;
SELECT sum(val) FROM part_test;
UPDATE part_test SET val = val + 1 WHERE id <= 750;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'part_test'
ORDER BY attnum;
DROP TABLE part_test;

-- =========================================================================
-- 12. Nested empty-bitmap query (SELECT count(*)) subtracted from outer
-- =========================================================================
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
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'leak_tbl'
ORDER BY attnum;

DROP FUNCTION count_leak_tbl();
DROP TABLE leak_tbl;

-- =========================================================================
-- 13. Unconsumed data-modifying CTE finished in ExecutorFinish (DML + SELECT)
-- =========================================================================
SELECT pg_stat_columns_reset();
CREATE TABLE cte_tbl (id int PRIMARY KEY, v int);
CREATE TABLE cte_dst (v int);
INSERT INTO cte_tbl SELECT g, g FROM generate_series(1, 20) AS g;
SELECT pg_stat_columns_reset();
WITH u AS (
    UPDATE cte_tbl SET v = v + 1 WHERE id <= 10 RETURNING id
)
SELECT 1;
WITH ins AS (
    INSERT INTO cte_dst SELECT v FROM cte_tbl WHERE id <= 5 RETURNING v
)
SELECT 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, insert_count, insert_rows,
       update_count, update_rows
FROM pg_stat_columns
WHERE relname IN ('cte_tbl', 'cte_dst')
ORDER BY relname, attnum;
DROP TABLE cte_dst, cte_tbl;

-- =========================================================================
-- 14. COPY FROM and COPY TO (explicit columns, all columns, defaults, query)
-- =========================================================================
SELECT pg_stat_columns_reset();
CREATE TABLE copy_test (
    id bigserial PRIMARY KEY,
    name text,
    tag text,
    name_upper text GENERATED ALWAYS AS (upper(name)) STORED,
    name_lower text GENERATED ALWAYS AS (lower(name)) VIRTUAL,
    unused_col text
);

-- COPY FROM with explicit column list (3 rows): credits name + bigserial id + name_upper
COPY copy_test (name) FROM STDIN;
alice
bob
carol
\.
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'copy_test'
ORDER BY attnum;

-- COPY FROM without column list (2 rows): credits all non-generated cols + STORED generated
COPY copy_test FROM STDIN;
10	dave	t1	u1
11	eve	t2	u2
\.
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'copy_test'
ORDER BY attnum;

-- COPY TO with explicit column list (5 rows)
COPY copy_test (id, name) TO STDOUT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'copy_test'
ORDER BY attnum;

-- COPY TO without column list (5 rows): skips generated columns
SELECT pg_stat_columns_reset();
COPY copy_test TO STDOUT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'copy_test'
ORDER BY attnum;

-- COPY (SELECT ...) TO STDOUT: tracked via ExecutorRun_hook under track = 'top'
SELECT pg_stat_columns_reset();
COPY (SELECT id, tag FROM copy_test WHERE id <= 10 ORDER BY id) TO STDOUT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'copy_test'
ORDER BY attnum;

DROP TABLE copy_test;

-- =========================================================================
-- 15. Transactional DROP COLUMN (ROLLBACK vs COMMIT) & DROP TABLE
-- =========================================================================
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

-- Verify transactional DROP TABLE (ROLLBACK preserves, COMMIT cleans up without reset)
BEGIN;
DROP TABLE col_test;
ROLLBACK;
SELECT pg_stat_force_next_flush();
SELECT entry_count FROM pg_stat_columns_info();

DROP TABLE col_test;
SELECT pg_stat_force_next_flush();
SELECT relname, attname FROM pg_stat_columns;
SELECT entry_count, skipped FROM pg_stat_columns_info();

-- =========================================================================
-- 16. EXECUTE, cursor FETCH (incl. FETCH 0), CREATE TABLE AS, EXPLAIN ANALYZE
-- =========================================================================
SELECT pg_stat_columns_reset();
CREATE TABLE util_tbl (id int PRIMARY KEY, a text, b int);
INSERT INTO util_tbl SELECT g, 'u' || g, g * 10 FROM generate_series(1, 5) AS g;
ANALYZE util_tbl;

-- Prepared EXECUTE under track = 'top'
SELECT pg_stat_columns_reset();
PREPARE p_util(int) AS SELECT a FROM util_tbl WHERE id = $1;
EXECUTE p_util(2);
DEALLOCATE p_util;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'util_tbl' ORDER BY attnum;

-- Cursor FETCH 0 (NoMovementScanDirection) + multi-batch FETCH (select_count = 1)
SELECT pg_stat_columns_reset();
BEGIN;
DECLARE util_cur CURSOR FOR SELECT b FROM util_tbl ORDER BY id;
FETCH 0 FROM util_cur;
FETCH 2 FROM util_cur;
FETCH 3 FROM util_cur;
CLOSE util_cur;
COMMIT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'util_tbl' ORDER BY attnum;

-- CREATE TABLE AS under track = 'top'
SELECT pg_stat_columns_reset();
CREATE TABLE util_ctas AS SELECT a FROM util_tbl;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'util_tbl' ORDER BY attnum;
DROP TABLE util_ctas;

-- EXPLAIN ANALYZE under track = 'top'
SELECT pg_stat_columns_reset();
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
SELECT b FROM util_tbl WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'util_tbl' ORDER BY attnum;

DROP TABLE util_tbl;

-- =========================================================================
-- 17. Nested parallel query under track = 'top' & 3-level nested propagation
-- =========================================================================
SELECT pg_stat_columns_reset();
CREATE TABLE par_nest_tbl (id int, v int);
INSERT INTO par_nest_tbl SELECT g, g FROM generate_series(1, 5000) AS g;
ANALYZE par_nest_tbl;
SELECT pg_stat_columns_reset();

SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET max_parallel_workers_per_gather = 2;
DO $$
DECLARE
    s bigint;
BEGIN
    SELECT sum(v) INTO s FROM par_nest_tbl;
END;
$$;
RESET min_parallel_table_scan_size;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET max_parallel_workers_per_gather;
SELECT pg_stat_force_next_flush();
-- Must be 0 rows (parallel workers must not emit select_count = 0 entries)
SELECT count(*) AS nested_parallel_entries
FROM pg_stat_columns WHERE relname = 'par_nest_tbl';
DROP TABLE par_nest_tbl;

-- 3-level nesting: A (t_outer) -> B (t_mid) -> C (t_outer) must not leak C into A
SELECT pg_stat_columns_reset();
CREATE TABLE t_outer (id int, v int);
CREATE TABLE t_mid (id int);
INSERT INTO t_outer SELECT g, g FROM generate_series(1, 5) AS g;
INSERT INTO t_mid VALUES (1);
CREATE FUNCTION fn_inner_c() RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE
    c bigint;
BEGIN
    SELECT count(*) INTO c FROM t_outer;
    RETURN c;
END;
$$;
CREATE FUNCTION fn_mid_b() RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE
    r bigint;
BEGIN
    SELECT fn_inner_c() INTO r FROM t_mid;
    RETURN r;
END;
$$;
SELECT pg_stat_columns_reset();
SELECT sum(v + fn_mid_b()) FROM t_outer;
SELECT pg_stat_force_next_flush();
-- Outer scans 5 rows; each row invokes C (5 * 5 = 25 nested scans) which must be subtracted
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 't_outer' ORDER BY attnum;
DROP FUNCTION fn_mid_b();
DROP FUNCTION fn_inner_c();
DROP TABLE t_mid, t_outer;

-- =========================================================================
-- 18. Partition pruning, whole-row, >8 indexes, filtered reset, ACLs, GUCs
-- =========================================================================
-- Partition pruning (only unpruned partition scanned)
SELECT pg_stat_columns_reset();
CREATE TABLE prune_part (id int, v text) PARTITION BY RANGE (id);
CREATE TABLE prune_part_1 PARTITION OF prune_part FOR VALUES FROM (1) TO (100);
CREATE TABLE prune_part_2 PARTITION OF prune_part FOR VALUES FROM (100) TO (200);
CREATE TABLE prune_part_3 PARTITION OF prune_part FOR VALUES FROM (200) TO (300);
INSERT INTO prune_part VALUES (10, 'p1'), (110, 'p2'), (210, 'p3');
ANALYZE prune_part;
SELECT pg_stat_columns_reset();
SELECT v FROM prune_part WHERE id = 10;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'prune_part' ORDER BY attnum;
DROP TABLE prune_part;

-- Whole-row reference (SELECT w FROM wr_tbl w)
SELECT pg_stat_columns_reset();
CREATE TABLE wr_tbl (id int, x int, y text);
INSERT INTO wr_tbl VALUES (1, 10, 'a'), (2, 20, 'b');
SELECT pg_stat_columns_reset();
SELECT w FROM wr_tbl w ORDER BY id;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'wr_tbl' ORDER BY attnum;
DROP TABLE wr_tbl;

-- Table with > 8 indexes (exercises idx_overflow fallback + list_free fix)
SELECT pg_stat_columns_reset();
CREATE TABLE many_idx (
    id int PRIMARY KEY,
    c1 int, c2 int, c3 int, c4 int, c5 int, c6 int, c7 int, c8 int, c9 int
);
CREATE INDEX many_idx_1 ON many_idx (c1);
CREATE INDEX many_idx_2 ON many_idx (c2);
CREATE INDEX many_idx_3 ON many_idx (c3);
CREATE INDEX many_idx_4 ON many_idx (c4);
CREATE INDEX many_idx_5 ON many_idx (c5);
CREATE INDEX many_idx_6 ON many_idx (c6);
CREATE INDEX many_idx_7 ON many_idx (c7);
CREATE INDEX many_idx_8 ON many_idx (c8);
CREATE INDEX many_idx_9 ON many_idx (c9);
INSERT INTO many_idx SELECT g, g, g, g, g, g, g, g, g, g FROM generate_series(1, 500) AS g;
ANALYZE many_idx;
SELECT pg_stat_columns_reset();
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT c9 FROM many_idx WHERE c9 = 42;
RESET enable_seqscan;
RESET enable_bitmapscan;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'many_idx' ORDER BY attnum;
DROP TABLE many_idx;

-- Filtered pg_stat_columns_reset(relid => ...) scopes to current DB
SELECT pg_stat_columns_reset();
CREATE TABLE rst_a (id int, v int);
CREATE TABLE rst_b (id int, v int);
INSERT INTO rst_a VALUES (1, 1);
INSERT INTO rst_b VALUES (1, 1);
SELECT pg_stat_force_next_flush();
SELECT pg_stat_columns_reset(relid => 'rst_a'::regclass);
SELECT relname, attname, insert_count FROM pg_stat_columns ORDER BY relname, attnum;
SELECT pg_stat_columns_reset(relid => 'rst_b'::regclass, attnum => 1::int2);
SELECT relname, attname, insert_count FROM pg_stat_columns ORDER BY relname, attnum;

-- track = 'none' and track_timestamps = off
SELECT pg_stat_columns_reset();
SET pg_stat_columns.track = 'none';
SELECT id FROM rst_a;
RESET pg_stat_columns.track;
SET pg_stat_columns.track_timestamps = off;
SELECT v FROM rst_a;
RESET pg_stat_columns.track_timestamps;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, last_select IS NOT NULL AS has_ts
FROM pg_stat_columns WHERE relname = 'rst_a' ORDER BY attnum;

-- pg_stat_columns_all and pg_stat_columns(true) authorization (requires pg_read_all_stats)
CREATE ROLE pgsc_unpriv;
SET ROLE pgsc_unpriv;
SELECT count(*) FROM pg_stat_columns_all;
SELECT count(*) FROM pg_stat_columns(true);
RESET ROLE;
GRANT pg_read_all_stats TO pgsc_unpriv;
SET ROLE pgsc_unpriv;
SELECT count(*) >= 1 AS can_read_all FROM pg_stat_columns_all;
RESET ROLE;
DROP ROLE pgsc_unpriv;

DROP TABLE rst_a, rst_b;

-- =========================================================================
-- 19. GUC coverage: track_catalogs, track_timestamps, and track_defaults
-- =========================================================================

-- 19a. pg_stat_columns.track_catalogs (off vs on, per-DB & shared catalogs)
SELECT pg_stat_columns_reset();
SET pg_stat_columns.track_catalogs = off;
SELECT relname FROM pg_catalog.pg_class WHERE oid = 'pg_catalog.pg_class'::regclass;
SELECT datname FROM pg_catalog.pg_database WHERE datname = 'postgres';
SELECT pg_stat_force_next_flush();
SELECT schemaname, relname, attname, select_count
FROM pg_stat_columns
WHERE schemaname = 'pg_catalog'
ORDER BY relname, attnum;

SET pg_stat_columns.track_catalogs = on;
SELECT relname FROM pg_catalog.pg_class WHERE oid = 'pg_catalog.pg_class'::regclass;
SELECT datname FROM pg_catalog.pg_database WHERE datname = 'postgres';
RESET pg_stat_columns.track_catalogs;
SELECT pg_stat_force_next_flush();
SELECT schemaname, relname, attname, select_count, select_rows > 0 AS has_rows
FROM pg_stat_columns
WHERE schemaname = 'pg_catalog'
ORDER BY relname, attnum;

-- 19b. pg_stat_columns.track_timestamps (off vs on for SELECT/INSERT/UPDATE/COPY,
--      plus preserving existing timestamps when toggled back off)
SELECT pg_stat_columns_reset();
CREATE TABLE guc_ts_tbl (id int PRIMARY KEY, v text);

SET pg_stat_columns.track_timestamps = off;
INSERT INTO guc_ts_tbl VALUES (1, 'a');
SELECT v FROM guc_ts_tbl WHERE id = 1;
UPDATE guc_ts_tbl SET v = 'b' WHERE id = 1;
COPY guc_ts_tbl (id, v) FROM STDIN;
2	c
\.
COPY guc_ts_tbl (id, v) TO STDOUT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, insert_count, update_count,
       last_select IS NOT NULL AS has_sel_ts,
       last_insert IS NOT NULL AS has_ins_ts,
       last_update IS NOT NULL AS has_upd_ts
FROM pg_stat_columns
WHERE relname = 'guc_ts_tbl'
ORDER BY attnum;

SET pg_stat_columns.track_timestamps = on;
INSERT INTO guc_ts_tbl VALUES (3, 'd');
SELECT v FROM guc_ts_tbl WHERE id = 3;
UPDATE guc_ts_tbl SET v = 'e' WHERE id = 3;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, insert_count, update_count,
       last_select IS NOT NULL AS has_sel_ts,
       last_insert IS NOT NULL AS has_ins_ts,
       last_update IS NOT NULL AS has_upd_ts
FROM pg_stat_columns
WHERE relname = 'guc_ts_tbl'
ORDER BY attnum;

-- COPY FROM / COPY TO timestamps with track_timestamps = on
SELECT pg_stat_columns_reset();
COPY guc_ts_tbl (id, v) FROM STDIN;
4	f
\.
COPY guc_ts_tbl (id, v) TO STDOUT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, insert_count,
       last_select IS NOT NULL AS has_sel_ts,
       last_insert IS NOT NULL AS has_ins_ts
FROM pg_stat_columns
WHERE relname = 'guc_ts_tbl'
ORDER BY attnum;

-- Turning track_timestamps = off preserves already-recorded timestamps
SET pg_stat_columns.track_timestamps = off;
SELECT v FROM guc_ts_tbl WHERE id = 4;
RESET pg_stat_columns.track_timestamps;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count,
       last_select IS NOT NULL AS has_sel_ts
FROM pg_stat_columns
WHERE relname = 'guc_ts_tbl'
ORDER BY attnum;

DROP TABLE guc_ts_tbl;

-- 19c. pg_stat_columns.track_defaults (off vs on for DEFAULT VALUES,
--      ON CONFLICT DO UPDATE, explicit COPY FROM, and unqualified COPY FROM)
CREATE TABLE guc_def_tbl (
    id bigserial PRIMARY KEY,
    ident_col int GENERATED ALWAYS AS IDENTITY,
    name text,
    tag text DEFAULT 'def_tag',
    name_upper text GENERATED ALWAYS AS (upper(name)) STORED,
    name_lower text GENERATED ALWAYS AS (lower(name)) VIRTUAL,
    opt_null text
);

-- track_defaults = off
SELECT pg_stat_columns_reset();
SET pg_stat_columns.track_defaults = off;
INSERT INTO guc_def_tbl DEFAULT VALUES;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'guc_def_tbl'
ORDER BY attnum;

INSERT INTO guc_def_tbl (name) VALUES ('alice');
INSERT INTO guc_def_tbl (id, name) VALUES (1, 'alice_upd'), (50, 'bob')
ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name;
COPY guc_def_tbl (name) FROM STDIN;
carol
dave
\.
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'guc_def_tbl'
ORDER BY attnum;

-- Unqualified COPY FROM with track_defaults = off skips GENERATED STORED too
SELECT pg_stat_columns_reset();
COPY guc_def_tbl FROM STDIN;
100	100	eve	t1	opt1
\.
RESET pg_stat_columns.track_defaults;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'guc_def_tbl'
ORDER BY attnum;

-- track_defaults = on (same operations credit defaults, identity, and STORED)
SELECT pg_stat_columns_reset();
SET pg_stat_columns.track_defaults = on;
INSERT INTO guc_def_tbl DEFAULT VALUES;
INSERT INTO guc_def_tbl (id, name) VALUES (50, 'bob_upd'), (60, 'frank')
ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name;
COPY guc_def_tbl (name) FROM STDIN;
grace
heidi
\.
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows, update_count, update_rows
FROM pg_stat_columns
WHERE relname = 'guc_def_tbl'
ORDER BY attnum;

-- Unqualified COPY FROM with track_defaults = on credits GENERATED STORED (not VIRTUAL)
SELECT pg_stat_columns_reset();
COPY guc_def_tbl FROM STDIN;
200	200	ivan	t2	opt2
\.
RESET pg_stat_columns.track_defaults;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, insert_count, insert_rows
FROM pg_stat_columns
WHERE relname = 'guc_def_tbl'
ORDER BY attnum;

DROP TABLE guc_def_tbl;

SELECT pg_stat_force_next_flush();
SELECT entry_count, skipped FROM pg_stat_columns_info();
DROP EXTENSION pg_stat_columns;
