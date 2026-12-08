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
    else
        PG_CONFIG=pg_config
    fi
fi
PG_BIN="$("$PG_CONFIG" --bindir)"
PG_PKGLIBDIR="$("$PG_CONFIG" --pkglibdir)"
PG_REGRESS="$PG_PKGLIBDIR/pgxs/src/test/regress/pg_regress"
TEST_ROOT="/tmp/pgsc_test"

cleanup() {
    if [ -f "$TEST_ROOT/data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$TEST_ROOT/data" stop -m fast >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

rm -rf "$TEST_ROOT"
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
"$PG_REGRESS" \
    --bindir="$PG_BIN" \
    --host="$TEST_ROOT/sock" \
    --user=postgres \
    --use-existing \
    --dbname=postgres \
    --inputdir="$SCRIPT_DIR" \
    --outputdir="$TEST_ROOT/regress" \
    pg_stat_columns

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
echo "Persistence test PASSED"
