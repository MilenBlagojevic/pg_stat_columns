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
PG_VER="$("$PG_CONFIG" --version)"
BENCH_ROOT="$(mktemp -d /tmp/pgsc_bench.XXXXXX)"
DURATION="${DURATION:-5}"
CLIENTS="${CLIENTS:-4}"
ROUNDS="${ROUNDS:-3}"

cleanup() {
    if [ -f "$BENCH_ROOT/data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" stop -m fast >/dev/null 2>&1 || true
    fi
    rm -rf "$BENCH_ROOT"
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

    "$PG_BIN/psql" -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
CREATE TABLE wide_tbl1 (
    id int PRIMARY KEY,
    c01 int, c02 int, c03 int, c04 int, c05 int,
    c06 int, c07 int, c08 int, c09 int, c10 int,
    c11 int, c12 int, c13 int, c14 int, c15 int,
    c16 int, c17 int, c18 int, c19 int, c20 int,
    c21 int, c22 int, c23 int, c24 int, c25 int,
    c26 int, c27 int, c28 int, c29 int
);
CREATE TABLE wide_tbl2 (
    id int PRIMARY KEY,
    c01 int, c02 int, c03 int, c04 int, c05 int,
    c06 int, c07 int, c08 int, c09 int, c10 int,
    c11 int, c12 int, c13 int, c14 int, c15 int,
    c16 int, c17 int, c18 int, c19 int, c20 int,
    c21 int, c22 int, c23 int, c24 int, c25 int,
    c26 int, c27 int, c28 int, c29 int
);
INSERT INTO wide_tbl1
SELECT g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g
FROM generate_series(1, 10000) AS g;
INSERT INTO wide_tbl2
SELECT g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g
FROM generate_series(1, 10000) AS g;
VACUUM ANALYZE;
SQL

    cat <<'SQL' > "$BENCH_ROOT/wide_join.sql"
\set id random(1, 10000)
SELECT * FROM wide_tbl1 a JOIN wide_tbl2 b ON a.id = b.id WHERE a.id = :id;
SQL
}

restart_with() {
    local preload="$1"
    "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" stop -m fast >/dev/null 2>&1 || true
    grep -v '^shared_preload_libraries' "$BENCH_ROOT/data/postgresql.conf" > "$BENCH_ROOT/data/postgresql.conf.tmp"
    mv "$BENCH_ROOT/data/postgresql.conf.tmp" "$BENCH_ROOT/data/postgresql.conf"
    if [ -n "$preload" ]; then
        echo "shared_preload_libraries = '$preload'" >> "$BENCH_ROOT/data/postgresql.conf"
    fi
    "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" -l "$BENCH_ROOT/pg.log" start >/dev/null

    # Warm up shared buffers with the exact join query
    "$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -f "$BENCH_ROOT/wide_join.sql" \
        -M prepared -c "$CLIENTS" -j "$CLIENTS" -T 2 postgres >/dev/null 2>&1
}

run_join_rounds() {
    local label="$1"
    local preload="$2"
    restart_with "$preload"
    echo "=== $label (2x30-col JOIN, 60 cols/query, ${DURATION}s x ${ROUNDS} rounds) ==="
    for r in $(seq 1 "$ROUNDS"); do
        local tps
        tps=$("$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -f "$BENCH_ROOT/wide_join.sql" \
            -M prepared -c "$CLIENTS" -j "$CLIENTS" -T "$DURATION" postgres 2>/dev/null \
            | awk '/^tps =/ {print $3}')
        printf "  round %d: %12s tps\n" "$r" "$tps"
    done

    if [ -n "$preload" ]; then
        "$PG_BIN/psql" -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
CREATE EXTENSION IF NOT EXISTS pg_stat_columns;
SELECT pg_stat_force_next_flush();
SELECT relname, count(*) AS tracked_cols, min(select_count) AS min_sel, max(select_count) AS max_sel,
       min(select_rows) AS min_rows, max(select_rows) AS max_rows
FROM pg_stat_columns
GROUP BY relname
ORDER BY relname;
SQL
    fi
}

init_cluster
run_join_rounds "Vanilla $PG_VER" ""
run_join_rounds "With pg_stat_columns 0.9 ($PG_VER)" "pg_stat_columns"
