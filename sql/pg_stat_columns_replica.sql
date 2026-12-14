-- Read-only regression tests for pg_stat_columns 0.9 on a streaming replica
-- (hot standby, PostgreSQL 18+).
--
-- Mirrors every read-only test case in sql/pg_stat_columns.sql; fixture
-- tables, views, functions, procedures, and roles are created on the primary
-- and replicated via streaming WAL before this test runs.

-- Confirm we are actually running on a hot standby (streaming replica)
SELECT pg_is_in_recovery();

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
-- 1. Regular SELECT (Seq Scan, Index Scan, Index-Only Scan, count(*), EXPLAIN)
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
SELECT relname, attname, select_count, select_rows,
       last_select IS NOT NULL AS has_sel_ts
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname = 'a';

-- Point Index Scan
SELECT a FROM col_test WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname IN ('id', 'a')
ORDER BY attnum;

-- Index-Only Scan (visibility map populated by VACUUM on primary)
SELECT id FROM col_test WHERE id <= 25 ORDER BY id LIMIT 3;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname = 'id';

-- EXPLAIN (without ANALYZE) must NOT increment counters
EXPLAIN (COSTS OFF) SELECT a FROM col_test WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test' AND attname IN ('id', 'a')
ORDER BY attnum;

-- =========================================================================
-- 2. SELECT joining 2 tables (INNER JOIN, LEFT JOIN empty table, self-join)
-- =========================================================================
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

-- Self-join must count statement ONCE and not double-count select_rows
SELECT pg_stat_columns_reset();
SELECT count(*) FROM emp a JOIN emp b ON a.mgr = b.mgr;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'emp'
ORDER BY attnum;

-- LEFT JOIN against empty table must NOT credit rows to empty table
SELECT pg_stat_columns_reset();
SELECT count(*) FROM emp LEFT JOIN empty_t ON emp.id = empty_t.id WHERE empty_t.x IS NULL;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname IN ('emp', 'empty_t')
ORDER BY relname, attnum;

-- =========================================================================
-- 3. User views: stats recorded on underlying table, NOT on the view
-- =========================================================================
SELECT pg_stat_columns_reset();
SELECT id, a FROM col_test_view WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname FROM pg_stat_columns WHERE relname = 'col_test_view';
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;

-- =========================================================================
-- 4. Parallel Seq Scan: workers must NOT inflate select_count
-- =========================================================================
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

-- =========================================================================
-- 5. track = 'top' vs 'all' for read-only CALL and DO blocks
-- =========================================================================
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
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'nest_tbl'
ORDER BY attnum;

SET pg_stat_columns.track = 'all';
CALL p_read_nest();
DO $$
DECLARE
    x int;
BEGIN
    SELECT v INTO x FROM nest_tbl WHERE id = 1;
END;
$$;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'nest_tbl'
ORDER BY attnum;
RESET pg_stat_columns.track;

-- =========================================================================
-- 6. Partitioned table: SELECT sum(val) attributed to parent table
-- =========================================================================
SELECT pg_stat_columns_reset();
SELECT sum(val) FROM part_test;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname LIKE 'part_test%'
ORDER BY relname, attnum;

-- =========================================================================
-- 7. Nested empty-bitmap query (SELECT count(*)) subtracted from outer
-- =========================================================================
SELECT pg_stat_columns_reset();
SELECT id, count_leak_tbl() FROM leak_tbl WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns
WHERE relname = 'leak_tbl'
ORDER BY attnum;

-- =========================================================================
-- 8. COPY TO (explicit columns, all columns skipping generated, query)
-- =========================================================================
-- COPY TO with explicit column list (5 rows)
SELECT pg_stat_columns_reset();
COPY copy_test (id, name) TO STDOUT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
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

-- =========================================================================
-- 9. EXECUTE, cursor FETCH (incl. FETCH 0), and EXPLAIN ANALYZE
-- =========================================================================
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

-- EXPLAIN ANALYZE under track = 'top'
SELECT pg_stat_columns_reset();
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
SELECT b FROM util_tbl WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'util_tbl' ORDER BY attnum;

-- =========================================================================
-- 10. Nested parallel query under track = 'top' & 3-level nested propagation
-- =========================================================================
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

-- 3-level nesting: A (t_outer) -> B (t_mid) -> C (t_outer) must not leak C into A
SELECT pg_stat_columns_reset();
SELECT sum(v + fn_mid_b()) FROM t_outer;
SELECT pg_stat_force_next_flush();
-- Outer scans 5 rows; each row invokes C (5 * 5 = 25 nested scans) which must be subtracted
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 't_outer' ORDER BY attnum;

-- =========================================================================
-- 11. Partition pruning, whole-row, >8 indexes, filtered reset, GUCs, ACLs
-- =========================================================================
-- Partition pruning (only unpruned partition scanned)
SELECT pg_stat_columns_reset();
SELECT v FROM prune_part WHERE id = 10;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'prune_part' ORDER BY attnum;

-- Whole-row reference (SELECT w FROM wr_tbl w)
SELECT pg_stat_columns_reset();
SELECT w FROM wr_tbl w ORDER BY id;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'wr_tbl' ORDER BY attnum;

-- Table with > 8 indexes (exercises idx_overflow fallback + list_free fix)
SELECT pg_stat_columns_reset();
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT c9 FROM many_idx WHERE c9 = 42;
RESET enable_seqscan;
RESET enable_bitmapscan;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count, select_rows
FROM pg_stat_columns WHERE relname = 'many_idx' ORDER BY attnum;

-- Filtered pg_stat_columns_reset(relid => ...) scopes to current DB
SELECT pg_stat_columns_reset();
SELECT id, v FROM rst_a;
SELECT id, v FROM rst_b;
SELECT pg_stat_force_next_flush();
SELECT pg_stat_columns_reset(relid => 'rst_a'::regclass);
SELECT relname, attname, select_count FROM pg_stat_columns ORDER BY relname, attnum;
SELECT pg_stat_columns_reset(relid => 'rst_b'::regclass, attnum => 1::int2);
SELECT relname, attname, select_count FROM pg_stat_columns ORDER BY relname, attnum;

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
SET ROLE pgsc_unpriv;
SELECT count(*) FROM pg_stat_columns_all;
SELECT count(*) FROM pg_stat_columns(true);
RESET ROLE;
SET ROLE pgsc_priv;
SELECT count(*) >= 1 AS can_read_all FROM pg_stat_columns_all;
RESET ROLE;

-- Confirm pg_stat_columns NEVER tracked itself or any view
SELECT DISTINCT relname FROM pg_stat_columns ORDER BY relname;

-- =========================================================================
-- 12. GUC coverage on replica: track_catalogs and track_timestamps
-- =========================================================================
-- 12a. pg_stat_columns.track_catalogs (off vs on, per-DB & shared catalogs)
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

-- 12b. pg_stat_columns.track_timestamps (off vs on for SELECT & COPY TO,
--      plus preserving existing timestamps when toggled back off)
SELECT pg_stat_columns_reset();
SET pg_stat_columns.track_timestamps = off;
SELECT id, v FROM rst_a;
COPY rst_a (id, v) TO STDOUT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count,
       last_select IS NOT NULL AS has_sel_ts
FROM pg_stat_columns
WHERE relname = 'rst_a'
ORDER BY attnum;

SET pg_stat_columns.track_timestamps = on;
SELECT id FROM rst_a;
COPY rst_a (v) TO STDOUT;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count,
       last_select IS NOT NULL AS has_sel_ts
FROM pg_stat_columns
WHERE relname = 'rst_a'
ORDER BY attnum;

-- Turning track_timestamps = off preserves already-recorded timestamps
SET pg_stat_columns.track_timestamps = off;
SELECT id, v FROM rst_a;
RESET pg_stat_columns.track_timestamps;
SELECT pg_stat_force_next_flush();
SELECT relname, attname, select_count,
       last_select IS NOT NULL AS has_sel_ts
FROM pg_stat_columns
WHERE relname = 'rst_a'
ORDER BY attnum;

-- Clean up replica stats and verify empty state
SELECT pg_stat_columns_reset();
SELECT entry_count, skipped FROM pg_stat_columns_info();
