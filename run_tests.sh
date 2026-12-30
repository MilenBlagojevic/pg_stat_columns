#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ -z "${PG_CONFIG:-}" ]; then
    if [ -x /usr/pgsql-19/bin/pg_config ]; then
        PG_CONFIG=/usr/pgsql-19/bin/pg_config
    elif [ -x /usr/lib/postgresql/19/bin/pg_config ]; then
        PG_CONFIG=/usr/lib/postgresql/19/bin/pg_config
    elif [ -x /opt/homebrew/opt/postgresql@19/bin/pg_config ]; then
        PG_CONFIG=/opt/homebrew/opt/postgresql@19/bin/pg_config
    elif [ -x /usr/pgsql-18/bin/pg_config ]; then
        PG_CONFIG=/usr/pgsql-18/bin/pg_config
    elif [ -x /usr/lib/postgresql/18/bin/pg_config ]; then
        PG_CONFIG=/usr/lib/postgresql/18/bin/pg_config
    elif [ -x /opt/homebrew/opt/postgresql@18/bin/pg_config ]; then
        PG_CONFIG=/opt/homebrew/opt/postgresql@18/bin/pg_config
    else
        PG_CONFIG=pg_config
    fi
fi
PG_BIN="$("$PG_CONFIG" --bindir)"
PG_PKGLIBDIR="$("$PG_CONFIG" --pkglibdir)"
PG_REGRESS="$PG_PKGLIBDIR/pgxs/src/test/regress/pg_regress"
TEST_ROOT="$(mktemp -d /tmp/pgsc_test.XXXXXX)"
KEEP_TMP="${KEEP_TMP:-0}"

cleanup() {
    if [ -f "$TEST_ROOT/replica_data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$TEST_ROOT/replica_data" stop -m fast >/dev/null 2>&1 || true
    fi
    if [ -f "$TEST_ROOT/data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$TEST_ROOT/data" stop -m fast >/dev/null 2>&1 || true
    fi
    if [ "$KEEP_TMP" != "1" ]; then
        rm -rf "$TEST_ROOT"
    else
        echo "Preserved temp dir: $TEST_ROOT"
    fi
}
trap cleanup EXIT

mkdir -p "$TEST_ROOT/data" "$TEST_ROOT/sock" "$TEST_ROOT/ext/extension" "$TEST_ROOT/regress"
cp "$SCRIPT_DIR/pg_stat_columns.control" \
   "$SCRIPT_DIR/pg_stat_columns--0.9.sql" \
   "$TEST_ROOT/ext/extension/"

"$PG_BIN/initdb" -D "$TEST_ROOT/data" --no-instructions --auth=trust -U postgres > "$TEST_ROOT/initdb.log" 2>&1

cat <<EOF >> "$TEST_ROOT/data/postgresql.conf"
listen_addresses = ''
unix_socket_directories = '$TEST_ROOT/sock'
dynamic_library_path = '$SCRIPT_DIR:\$libdir'
extension_control_path = '$TEST_ROOT/ext:\$system'
shared_preload_libraries = 'pg_stat_columns'
wal_level = replica
max_wal_senders = 4
hot_standby = on
EOF

"$PG_BIN/pg_ctl" -D "$TEST_ROOT/data" -l "$TEST_ROOT/pg.log" start

echo "=== Running pg_regress ==="
if ! "$PG_REGRESS" \
    --bindir="$PG_BIN" \
    --host="$TEST_ROOT/sock" \
    --user=postgres \
    --use-existing \
    --dbname=postgres \
    --inputdir="$SCRIPT_DIR" \
    --outputdir="$TEST_ROOT/regress" \
    pg_stat_columns; then
    if [ -f "$TEST_ROOT/regress/regression.diffs" ]; then
        cat "$TEST_ROOT/regress/regression.diffs"
    fi
    exit 1
fi

echo "=== Testing persistence across server restart ==="
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
CREATE EXTENSION pg_stat_columns;
CREATE TABLE persist_test (id int, val text);
INSERT INTO persist_test (id, val) SELECT g, 'a' FROM generate_series(1, 25) AS g;
SELECT id, val FROM persist_test WHERE id <= 15;
UPDATE persist_test SET val = 'b' WHERE id <= 10;
SELECT pg_stat_force_next_flush();
SQL

"$PG_BIN/pg_ctl" -D "$TEST_ROOT/data" -l "$TEST_ROOT/pg.log" restart

PERSIST_OUT=$("$PG_BIN/psql" -At -F '|' -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
SELECT relname, attname, select_count, insert_count, update_count, select_rows, insert_rows, update_rows
FROM pg_stat_columns
WHERE relname = 'persist_test'
ORDER BY attnum;
SQL
)
EXPECTED_PERSIST=$'persist_test|id|2|1|0|50|25|0\npersist_test|val|1|1|1|25|25|10'
if [ "$PERSIST_OUT" != "$EXPECTED_PERSIST" ]; then
    echo "FAIL: persistence output mismatch!"
    echo "Expected:"
    echo "$EXPECTED_PERSIST"
    echo "Actual:"
    echo "$PERSIST_OUT"
    exit 1
fi

ENTRY_COUNT=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 -c "SELECT entry_count FROM pg_stat_columns_info();")
if [ "$ENTRY_COUNT" != "2" ]; then
    echo "FAIL: post-restart entry_count expected 2, got $ENTRY_COUNT"
    exit 1
fi
echo "Persistence test PASSED"

echo "=== Testing cross-backend DROP COLUMN & DROP TABLE races (no orphan resurrection on delayed flush) ==="
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
CREATE TABLE drop_race_tbl (a int, b int, c int);
INSERT INTO drop_race_tbl VALUES (1, 2, 3);
SELECT pg_stat_columns_reset();
SQL

# Part 1: DROP COLUMN race — Backend A queries (a, b) with delayed flush while
# Backend B drops column b. On flush, 'a' must survive and dropped 'b' must not resurrect.
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL' &
SELECT pg_stat_force_next_flush();
SELECT 1;
SELECT a, b FROM drop_race_tbl;
SELECT pg_sleep(1.5);
SELECT pg_stat_force_next_flush();
SELECT 1;
SQL
RACE_PID=$!

sleep 0.3
PRE_DROP_COL_ROWS=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 \
    -c "SELECT count(*) FROM pg_stat_columns(false);")
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 \
    -c "ALTER TABLE drop_race_tbl DROP COLUMN b;" >/dev/null
wait "$RACE_PID"

RACE_COL_OUT=$("$PG_BIN/psql" -At -F '|' -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
SELECT
    (SELECT count(*) FROM pg_stat_columns(false)),
    (SELECT coalesce(string_agg(attnum::text || ':' || select_count::text, ',' ORDER BY attnum), '')
     FROM pg_stat_columns(false)),
    (SELECT entry_count FROM pg_stat_columns_info());
SQL
)
if [ "$PRE_DROP_COL_ROWS" != "0" ] || [ "$RACE_COL_OUT" != "1|1:1|1" ]; then
    echo "FAIL: cross-backend DROP COLUMN race failed (pre_drop=$PRE_DROP_COL_ROWS, post=$RACE_COL_OUT, expected pre_drop=0 and post=1|1:1|1)"
    exit 1
fi

# Part 2: DROP TABLE race starting from entry_count = 0 — Backend A queries (a, c)
# with delayed flush while Backend B drops drop_race_tbl. Zero orphans must remain.
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 \
    -c "SELECT pg_stat_columns_reset();" >/dev/null

"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL' &
SELECT pg_stat_force_next_flush();
SELECT 1;
SELECT a, c FROM drop_race_tbl;
SELECT pg_sleep(1.5);
SELECT pg_stat_force_next_flush();
SELECT 1;
SQL
RACE_PID=$!

sleep 0.3
PRE_DROP_TBL_ROWS=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 \
    -c "SELECT count(*) FROM pg_stat_columns(false);")
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 \
    -c "DROP TABLE drop_race_tbl;" >/dev/null
wait "$RACE_PID"

RACE_TBL_OUT=$("$PG_BIN/psql" -At -F '|' -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
SELECT
    (SELECT count(*) FROM pg_stat_columns(false)),
    (SELECT entry_count FROM pg_stat_columns_info());
SQL
)
if [ "$PRE_DROP_TBL_ROWS" != "0" ] || [ "$RACE_TBL_OUT" != "0|0" ]; then
    echo "FAIL: cross-backend DROP TABLE race failed (pre_drop=$PRE_DROP_TBL_ROWS, post=$RACE_TBL_OUT, expected pre_drop=0 and post=0|0)"
    exit 1
fi
echo "Cross-backend DROP COLUMN & DROP TABLE race tests PASSED"

echo "=== Testing pg_stat_columns.max, skipped counter, and commit-time DROP recovery ==="
CAP_OUT=$("$PG_BIN/psql" -At -F '|' -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
ALTER SYSTEM SET pg_stat_columns.max = 100;
SELECT pg_reload_conf();
SELECT pg_sleep(0.2);
SELECT pg_stat_columns_reset();

DO $$
DECLARE
    cols_a text;
    cols_b text;
BEGIN
    SELECT string_agg('c' || g || ' int', ', ') INTO cols_a FROM generate_series(1, 60) AS g;
    SELECT string_agg('c' || g || ' int', ', ') INTO cols_b FROM generate_series(1, 50) AS g;
    EXECUTE 'CREATE TABLE cap_a (' || cols_a || ')';
    EXECUTE 'CREATE TABLE cap_b (' || cols_b || ')';
END;
$$;

SELECT * FROM cap_a;
SELECT * FROM cap_b;
-- Repeat cap_b to exercise backend-local skip cache
SELECT * FROM cap_b;
SELECT pg_stat_force_next_flush();
SELECT 'at_cap', entry_count, skipped >= 20 FROM pg_stat_columns_info();

-- Dropping cap_a frees 60 slots on COMMIT and invalidates skip cache
DROP TABLE cap_a;
CREATE TABLE cap_c (k int);
SELECT k FROM cap_c;
SELECT pg_stat_force_next_flush();
SELECT 'after_drop', entry_count, (SELECT count(*) FROM pg_stat_columns WHERE relname = 'cap_c')
FROM pg_stat_columns_info();
SQL
)
EXPECTED_CAP=$'at_cap|100|t\nafter_drop|41|1'
ACTUAL_CAP=$(echo "$CAP_OUT" | grep -E '^(at_cap|after_drop)\|')
if [ "$ACTUAL_CAP" != "$EXPECTED_CAP" ]; then
    echo "FAIL: capacity/drop recovery mismatch!"
    echo "Expected:"
    echo "$EXPECTED_CAP"
    echo "Actual:"
    echo "$ACTUAL_CAP"
    exit 1
fi
echo "Capacity & DROP recovery test PASSED"

# Restore default pg_stat_columns.max before cloning streaming replica
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
ALTER SYSTEM RESET pg_stat_columns.max;
SELECT pg_reload_conf();
SQL
MAX_RESTORED=0
for _ in $(seq 1 50); do
    CUR_MAX=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 -c "SELECT max_entries FROM pg_stat_columns_info();")
    if [ "$CUR_MAX" = "10000" ]; then
        MAX_RESTORED=1
        break
    fi
    sleep 0.1
done
if [ "$MAX_RESTORED" != "1" ]; then
    echo "FAIL: pg_stat_columns.max did not reset to 10000 (got $CUR_MAX)"
    exit 1
fi

echo "=== Testing read-only regression suite on streaming replica ==="
mkdir -p "$TEST_ROOT/replica_sock" "$TEST_ROOT/regress_replica"
if ! "$PG_BIN/pg_basebackup" \
    -h "$TEST_ROOT/sock" \
    -U postgres \
    -D "$TEST_ROOT/replica_data" \
    -Fp -Xs -R --checkpoint=fast \
    > "$TEST_ROOT/basebackup.log" 2>&1; then
    echo "FAIL: pg_basebackup failed!"
    cat "$TEST_ROOT/basebackup.log"
    exit 1
fi

cat <<EOF >> "$TEST_ROOT/replica_data/postgresql.conf"
unix_socket_directories = '$TEST_ROOT/replica_sock'
hot_standby = on
EOF
rm -f "$TEST_ROOT/replica_data/pg_stat/pg_stat_columns.stat"

"$PG_BIN/pg_ctl" -D "$TEST_ROOT/replica_data" -l "$TEST_ROOT/replica.log" start

IN_RECOVERY=$("$PG_BIN/psql" -At -h "$TEST_ROOT/replica_sock" -U postgres -d postgres -v ON_ERROR_STOP=1 -c "SELECT pg_is_in_recovery();")
if [ "$IN_RECOVERY" != "t" ]; then
    echo "FAIL: replica is not in recovery (got '$IN_RECOVERY')"
    cat "$TEST_ROOT/replica.log"
    exit 1
fi

STREAMING=0
for _ in $(seq 1 100); do
    REPL_STATE=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 \
        -c "SELECT count(*) FROM pg_stat_replication WHERE state = 'streaming';")
    if [ "$REPL_STATE" -ge 1 ]; then
        STREAMING=1
        break
    fi
    sleep 0.1
done
if [ "$STREAMING" != "1" ]; then
    echo "FAIL: streaming replication did not enter 'streaming' state!"
    cat "$TEST_ROOT/replica.log"
    exit 1
fi

# Create dedicated database and all read-only test fixtures on primary
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
CREATE DATABASE pgsc_replica;
CREATE ROLE pgsc_unpriv;
CREATE ROLE pgsc_priv;
GRANT pg_read_all_stats TO pgsc_priv;
SQL

"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d pgsc_replica -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
CREATE EXTENSION pg_stat_columns;

-- Section 1 / 3: Regular SELECT (Seq Scan, Index Scan, Index-Only Scan, count(*), EXPLAIN) & User views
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
VACUUM ANALYZE col_test;
CREATE VIEW col_test_view AS SELECT id, a FROM col_test;

-- Section 2 / 4: Joins (INNER JOIN, point INNER JOIN, self-join, LEFT JOIN empty table)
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

CREATE TABLE emp (id int PRIMARY KEY, mgr int);
INSERT INTO emp SELECT g, (g % 10) + 1 FROM generate_series(1, 100) AS g;
ANALYZE emp;

CREATE TABLE empty_t (id int PRIMARY KEY, x int);
ANALYZE empty_t;

-- Section 4 / 9: Parallel Seq Scan
CREATE TABLE par_test (id int, v int);
INSERT INTO par_test SELECT g, g FROM generate_series(1, 50000) AS g;
ANALYZE par_test;

-- Section 5 / 10: track = 'top' vs 'all' for read-only CALL and DO blocks
CREATE TABLE nest_tbl (id int PRIMARY KEY, v int);
INSERT INTO nest_tbl VALUES (1, 10);
CREATE PROCEDURE p_read_nest() LANGUAGE plpgsql AS $$
DECLARE
    x int;
BEGIN
    SELECT v INTO x FROM nest_tbl WHERE id = 1;
END;
$$;

-- Section 6 / 11: Partitioned table SELECT
CREATE TABLE part_test (id int, val int) PARTITION BY RANGE (id);
CREATE TABLE part_test_1 PARTITION OF part_test FOR VALUES FROM (1) TO (501);
CREATE TABLE part_test_2 PARTITION OF part_test FOR VALUES FROM (501) TO (1001);
INSERT INTO part_test (id, val) SELECT g, g FROM generate_series(1, 1000) AS g;
ANALYZE part_test;

-- Section 7 / 12: Nested empty-bitmap query subtracted from outer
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

-- Section 8 / 14: COPY TO (explicit columns, all columns skipping generated, query)
CREATE TABLE copy_test (
    id bigserial PRIMARY KEY,
    name text,
    tag text,
    name_upper text GENERATED ALWAYS AS (upper(name)) STORED,
    name_lower text GENERATED ALWAYS AS (lower(name)) VIRTUAL,
    unused_col text
);
INSERT INTO copy_test (name) VALUES ('alice'), ('bob'), ('carol');
INSERT INTO copy_test (id, name, tag, unused_col) VALUES
    (10, 'dave', 't1', 'u1'),
    (11, 'eve', 't2', 'u2');

-- Section 9 / 16: EXECUTE, cursor FETCH (incl. FETCH 0), EXPLAIN ANALYZE
CREATE TABLE util_tbl (id int PRIMARY KEY, a text, b int);
INSERT INTO util_tbl SELECT g, 'u' || g, g * 10 FROM generate_series(1, 5) AS g;
ANALYZE util_tbl;

-- Section 10 / 17: Nested parallel query & 3-level nested propagation
CREATE TABLE par_nest_tbl (id int, v int);
INSERT INTO par_nest_tbl SELECT g, g FROM generate_series(1, 5000) AS g;
ANALYZE par_nest_tbl;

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

-- Section 11 / 18: Partition pruning, whole-row, >8 indexes, filtered reset, GUCs, ACLs
CREATE TABLE prune_part (id int, v text) PARTITION BY RANGE (id);
CREATE TABLE prune_part_1 PARTITION OF prune_part FOR VALUES FROM (1) TO (100);
CREATE TABLE prune_part_2 PARTITION OF prune_part FOR VALUES FROM (100) TO (200);
CREATE TABLE prune_part_3 PARTITION OF prune_part FOR VALUES FROM (200) TO (300);
INSERT INTO prune_part VALUES (10, 'p1'), (110, 'p2'), (210, 'p3');
ANALYZE prune_part;

CREATE TABLE wr_tbl (id int, x int, y text);
INSERT INTO wr_tbl VALUES (1, 10, 'a'), (2, 20, 'b');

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

CREATE TABLE rst_a (id int, v int);
CREATE TABLE rst_b (id int, v int);
INSERT INTO rst_a VALUES (1, 1);
INSERT INTO rst_b VALUES (1, 1);

SELECT pg_stat_force_next_flush();
SQL

# Wait for replica to replay all fixture WAL
PRIMARY_LSN=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 -c "SELECT pg_current_wal_lsn();")
SYNCED=0
for _ in $(seq 1 100); do
    CAUGHT_UP=$("$PG_BIN/psql" -At -h "$TEST_ROOT/replica_sock" -U postgres -d postgres -v ON_ERROR_STOP=1 \
        -c "SELECT pg_last_wal_replay_lsn() >= '$PRIMARY_LSN'::pg_lsn;" 2>/dev/null || echo "f")
    if [ "$CAUGHT_UP" = "t" ]; then
        SYNCED=1
        break
    fi
    sleep 0.1
done
if [ "$SYNCED" != "1" ]; then
    echo "FAIL: streaming replica did not replay WAL up to $PRIMARY_LSN!"
    cat "$TEST_ROOT/replica.log"
    exit 1
fi

# Primary stats from fixture INSERTs must NOT appear on replica
REPL_PRE_COUNT=$("$PG_BIN/psql" -At -h "$TEST_ROOT/replica_sock" -U postgres -d pgsc_replica -v ON_ERROR_STOP=1 -c "SELECT entry_count FROM pg_stat_columns_info();")
if [ "$REPL_PRE_COUNT" != "0" ]; then
    echo "FAIL: expected 0 entries on replica before read-only tests, got $REPL_PRE_COUNT"
    exit 1
fi

if ! "$PG_REGRESS" \
    --bindir="$PG_BIN" \
    --host="$TEST_ROOT/replica_sock" \
    --user=postgres \
    --use-existing \
    --dbname=pgsc_replica \
    --inputdir="$SCRIPT_DIR" \
    --outputdir="$TEST_ROOT/regress_replica" \
    pg_stat_columns_replica; then
    if [ -f "$TEST_ROOT/regress_replica/regression.diffs" ]; then
        cat "$TEST_ROOT/regress_replica/regression.diffs"
    fi
    exit 1
fi

# Verify primary/replica stats isolation & clean-restart persistence on streaming replica
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/replica_sock" -U postgres -d pgsc_replica -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
SELECT a FROM col_test WHERE id = 1;
SELECT pg_stat_force_next_flush();
SQL

PRIMARY_SEL=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d pgsc_replica -v ON_ERROR_STOP=1 \
    -c "SELECT coalesce(sum(select_count), 0) FROM pg_stat_columns WHERE relname = 'col_test';")
if [ "$PRIMARY_SEL" != "0" ]; then
    echo "FAIL: primary col_test select_count expected 0 (isolated from replica), got $PRIMARY_SEL"
    exit 1
fi

"$PG_BIN/pg_ctl" -D "$TEST_ROOT/replica_data" -l "$TEST_ROOT/replica.log" restart >/dev/null

REPL_PERSIST_OUT=$("$PG_BIN/psql" -At -F '|' -h "$TEST_ROOT/replica_sock" -U postgres -d pgsc_replica -v ON_ERROR_STOP=1 <<'SQL'
SELECT pg_is_in_recovery(), relname, attname, select_count, insert_count, update_count, select_rows
FROM pg_stat_columns
WHERE relname = 'col_test'
ORDER BY attnum;
SQL
)
EXPECTED_REPL_PERSIST=$'t|col_test|id|1|0|0|1\nt|col_test|a|1|0|0|1'
if [ "$REPL_PERSIST_OUT" != "$EXPECTED_REPL_PERSIST" ]; then
    echo "FAIL: streaming replica persistence output mismatch!"
    echo "Expected:"
    echo "$EXPECTED_REPL_PERSIST"
    echo "Actual:"
    echo "$REPL_PERSIST_OUT"
    exit 1
fi

REPL_ENTRY_COUNT=$("$PG_BIN/psql" -At -h "$TEST_ROOT/replica_sock" -U postgres -d pgsc_replica -v ON_ERROR_STOP=1 -c "SELECT entry_count FROM pg_stat_columns_info();")
if [ "$REPL_ENTRY_COUNT" != "2" ]; then
    echo "FAIL: post-restart replica entry_count expected 2, got $REPL_ENTRY_COUNT"
    exit 1
fi

"$PG_BIN/pg_ctl" -D "$TEST_ROOT/replica_data" stop -m fast >/dev/null
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
DROP DATABASE pgsc_replica;
DROP ROLE pgsc_unpriv;
DROP ROLE pgsc_priv;
SQL
echo "Streaming replica read-only regression & persistence test PASSED"

echo "=== Testing 1-step safe uninstall (core pgstat.stat untouched) ==="
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
CREATE TABLE uninst_test (id int, val text);
INSERT INTO uninst_test SELECT g, 'x' FROM generate_series(1, 50) AS g;
SELECT pg_stat_force_next_flush();
SQL
"$PG_BIN/pg_ctl" -D "$TEST_ROOT/data" stop -m fast >/dev/null
# Remove pg_stat_columns from shared_preload_libraries WITHOUT resetting stats
grep -v '^shared_preload_libraries' "$TEST_ROOT/data/postgresql.conf" > "$TEST_ROOT/data/postgresql.conf.tmp"
mv "$TEST_ROOT/data/postgresql.conf.tmp" "$TEST_ROOT/data/postgresql.conf"
: > "$TEST_ROOT/pg.log"
"$PG_BIN/pg_ctl" -D "$TEST_ROOT/data" -l "$TEST_ROOT/pg.log" start >/dev/null
BUILT_IN_INS=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 -c "SELECT n_tup_ins FROM pg_stat_user_tables WHERE relname = 'uninst_test';")
if [ "$BUILT_IN_INS" != "50" ]; then
    echo "FAIL: built-in pg_stat_user_tables.n_tup_ins was lost after uninstall! expected 50, got $BUILT_IN_INS"
    cat "$TEST_ROOT/pg.log"
    exit 1
fi
if grep -q "could not find information of kind" "$TEST_ROOT/pg.log"; then
    echo "FAIL: pgstat.stat warning found in server log after uninstall!"
    cat "$TEST_ROOT/pg.log"
    exit 1
fi
echo "Safe 1-step uninstall test PASSED"
