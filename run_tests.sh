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

echo "=== Testing pg_stat_columns.save = off across restart ==="
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
ALTER SYSTEM SET pg_stat_columns.save = off;
SELECT pg_reload_conf();
SELECT pg_sleep(0.2);
SQL
"$PG_BIN/pg_ctl" -D "$TEST_ROOT/data" -l "$TEST_ROOT/pg.log" restart >/dev/null
SAVE_OFF_CNT=$("$PG_BIN/psql" -At -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 -c "SELECT entry_count FROM pg_stat_columns_info();")
if [ "$SAVE_OFF_CNT" != "0" ]; then
    echo "FAIL: expected entry_count = 0 with save = off, got $SAVE_OFF_CNT"
    exit 1
fi
echo "save = off test PASSED"

echo "=== Testing 1-step safe uninstall (core pgstat.stat untouched) ==="
"$PG_BIN/psql" -P pager=off -h "$TEST_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
ALTER SYSTEM SET pg_stat_columns.save = on;
SELECT pg_reload_conf();
SELECT pg_sleep(0.2);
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
