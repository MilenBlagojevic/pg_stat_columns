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
BENCH_ROOT="/tmp/pgsc_bench"
MODE="${1:-both}" # baseline | ext | both
DURATION="${DURATION:-5}"
CLIENTS="${CLIENTS:-4}"

cleanup() {
    if [ -f "$BENCH_ROOT/data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" stop -m fast >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

init_cluster() {
    rm -rf "$BENCH_ROOT"
    mkdir -p "$BENCH_ROOT/data" "$BENCH_ROOT/sock" "$BENCH_ROOT/ext/extension"
    cp "$SCRIPT_DIR/pg_stat_columns.control" \
       "$SCRIPT_DIR/pg_stat_columns--0.9.sql" \
       "$BENCH_ROOT/ext/extension/"

    "$PG_BIN/initdb" -D "$BENCH_ROOT/data" --no-instructions --auth=trust -U postgres >/dev/null 2>&1

    cat <<EOF >> "$BENCH_ROOT/data/postgresql.conf"
listen_addresses = ''
unix_socket_directories = '$BENCH_ROOT/sock'
shared_buffers = 256MB
synchronous_commit = off
autovacuum = off
checkpoint_timeout = 30min
max_wal_size = 2GB
dynamic_library_path = '$SCRIPT_DIR:\$libdir'
extension_control_path = '$BENCH_ROOT/ext:\$system'
EOF

    "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" -l "$BENCH_ROOT/pg.log" start >/dev/null

    # Initialize pgbench scale 5 (500k accounts) + a 30-column wide table
    "$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -i -s 5 -q postgres >/dev/null 2>&1
    "$PG_BIN/psql" -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
CREATE TABLE wide_tbl (
    id int PRIMARY KEY,
    c01 int, c02 int, c03 int, c04 int, c05 int,
    c06 int, c07 int, c08 int, c09 int, c10 int,
    c11 int, c12 int, c13 int, c14 int, c15 int,
    c16 int, c17 int, c18 int, c19 int, c20 int,
    c21 int, c22 int, c23 int, c24 int, c25 int,
    c26 int, c27 int, c28 int, c29 int
);
INSERT INTO wide_tbl
SELECT g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g
FROM generate_series(1, 10000) AS g;
VACUUM ANALYZE;
SQL

    cat <<'SQL' > "$BENCH_ROOT/wide_select.sql"
\set id random(1, 10000)
SELECT * FROM wide_tbl WHERE id = :id;
SQL
}

run_suite() {
    local label="$1"
    local preload="$2"

    "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" stop -m fast >/dev/null 2>&1 || true
    # Update shared_preload_libraries line
    grep -v '^shared_preload_libraries' "$BENCH_ROOT/data/postgresql.conf" > "$BENCH_ROOT/data/postgresql.conf.tmp"
    mv "$BENCH_ROOT/data/postgresql.conf.tmp" "$BENCH_ROOT/data/postgresql.conf"
    if [ -n "$preload" ]; then
        echo "shared_preload_libraries = '$preload'" >> "$BENCH_ROOT/data/postgresql.conf"
    fi

    "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" -l "$BENCH_ROOT/pg.log" start >/dev/null

    echo "=== $label ==="

    # Warmup
    "$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -S -M prepared -c "$CLIENTS" -j "$CLIENTS" -T 1 postgres >/dev/null 2>&1

    local tps_sel tps_wide tps_tpcb
    tps_sel=$("$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -S -M prepared -c "$CLIENTS" -j "$CLIENTS" -T "$DURATION" postgres 2>/dev/null | awk '/^tps =/ {print $3}')
    tps_wide=$("$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -f "$BENCH_ROOT/wide_select.sql" -M prepared -c "$CLIENTS" -j "$CLIENTS" -T "$DURATION" postgres 2>/dev/null | awk '/^tps =/ {print $3}')
    tps_tpcb=$("$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -M prepared -c "$CLIENTS" -j "$CLIENTS" -T "$DURATION" postgres 2>/dev/null | awk '/^tps =/ {print $3}')

    printf "  select-only (pgbench -S -M prepared):  %10s tps\n" "$tps_sel"
    printf "  wide 30-col (SELECT *   -M prepared):  %10s tps\n" "$tps_wide"
    printf "  tpcb-like   (pgbench    -M prepared):  %10s tps\n" "$tps_tpcb"
}

init_cluster

if [ "$MODE" = "baseline" ] || [ "$MODE" = "both" ]; then
    run_suite "Baseline (no pg_stat_columns)" ""
fi
if [ "$MODE" = "ext" ] || [ "$MODE" = "both" ]; then
    run_suite "With pg_stat_columns" "pg_stat_columns"
fi
