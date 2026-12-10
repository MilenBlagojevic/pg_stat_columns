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
BENCH_DIR="${BENCH_DIR:-/tmp}"
BENCH_ROOT="$(mktemp -d "$BENCH_DIR/pgsc_bench.XXXXXX")"
MODE="${1:-both}" # baseline | ext | both
DURATION="${DURATION:-60}"
WARMUP="${WARMUP:-5}"
CLIENTS="${CLIENTS:-8}"
SCALE="${SCALE:-5}"
WORKLOADS="${WORKLOADS:-all}" # all | comma-separated subset (select,tpcb,wide,join2,join5)

cleanup() {
    if [ -f "$BENCH_ROOT/data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" stop -m fast >/dev/null 2>&1 || true
    fi
    rm -rf "$BENCH_ROOT"
}
trap cleanup EXIT

prepare_cluster() {
    local schema="$1"  # pgbench | wide
    local preload="$2"

    if [ -f "$BENCH_ROOT/data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" stop -m fast >/dev/null 2>&1 || true
    fi
    rm -rf "$BENCH_ROOT/data" "$BENCH_ROOT/sock" "$BENCH_ROOT/ext"
    mkdir -p "$BENCH_ROOT/data" "$BENCH_ROOT/sock" "$BENCH_ROOT/ext/extension"
    cp "$SCRIPT_DIR/pg_stat_columns.control" \
       "$SCRIPT_DIR/pg_stat_columns--0.9.sql" \
       "$BENCH_ROOT/ext/extension/"

    "$PG_BIN/initdb" -D "$BENCH_ROOT/data" --no-instructions --auth=trust -U postgres >/dev/null 2>&1

    cat <<EOF >> "$BENCH_ROOT/data/postgresql.conf"
listen_addresses = ''
unix_socket_directories = '$BENCH_ROOT/sock'
shared_buffers = 512MB
synchronous_commit = off
full_page_writes = off
autovacuum = off
checkpoint_timeout = 30min
max_wal_size = 6GB
dynamic_library_path = '$SCRIPT_DIR:\$libdir'
extension_control_path = '$BENCH_ROOT/ext:\$system'
EOF
    if [ -n "$preload" ]; then
        echo "shared_preload_libraries = '$preload'" >> "$BENCH_ROOT/data/postgresql.conf"
    fi

    "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" -l "$BENCH_ROOT/pg.log" start >/dev/null

    if [ "$schema" = "pgbench" ]; then
        "$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -i -s "$SCALE" -q postgres >/dev/null 2>&1
        "$PG_BIN/psql" -h "$BENCH_ROOT/sock" -U postgres -d postgres -c "VACUUM ANALYZE;" -c "CHECKPOINT;" >/dev/null
        "$PG_BIN/psql" -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
SELECT count(*) FROM pgbench_accounts;
SELECT count(*) FROM pgbench_branches;
SELECT count(*) FROM pgbench_tellers;
SQL
    else
        "$PG_BIN/psql" -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
DO $$
DECLARE
    i int;
BEGIN
    FOR i IN 1..5 LOOP
        EXECUTE format($f$
            CREATE TABLE wide_tbl%s (
                id int PRIMARY KEY,
                c01 int, c02 int, c03 int, c04 int, c05 int,
                c06 int, c07 int, c08 int, c09 int, c10 int,
                c11 int, c12 int, c13 int, c14 int, c15 int,
                c16 int, c17 int, c18 int, c19 int, c20 int,
                c21 int, c22 int, c23 int, c24 int, c25 int,
                c26 int, c27 int, c28 int, c29 int
            );
            INSERT INTO wide_tbl%s
            SELECT g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g
            FROM generate_series(1, 10000) AS g;
        $f$, i, i);
    END LOOP;
END;
$$;
VACUUM ANALYZE;
SQL
    fi

    if [ -n "$preload" ]; then
        "$PG_BIN/psql" -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
CREATE EXTENSION pg_stat_columns;
SELECT pg_stat_columns_reset();
SQL
    fi
}

write_scripts() {
    cat <<'SQL' > "$BENCH_ROOT/wide_select.sql"
\set id random(1, 10000)
SELECT * FROM wide_tbl1 WHERE id = :id;
SQL

    cat <<'SQL' > "$BENCH_ROOT/wide_join2.sql"
\set id random(1, 10000)
SELECT * FROM wide_tbl1 a
JOIN wide_tbl2 b ON a.id = b.id
WHERE a.id = :id;
SQL

    cat <<'SQL' > "$BENCH_ROOT/wide_join5.sql"
\set id random(1, 10000)
SELECT * FROM wide_tbl1 t1
JOIN wide_tbl2 t2 ON t1.id = t2.id
JOIN wide_tbl3 t3 ON t1.id = t3.id
JOIN wide_tbl4 t4 ON t1.id = t4.id
JOIN wide_tbl5 t5 ON t1.id = t5.id
WHERE t1.id = :id;
SQL
}

run_one() {
    local name="$1"
    local schema="$2"
    local preload="$3"
    shift 3
    local pgbench_args=("$@")

    prepare_cluster "$schema" "$preload"

    # Dedicated warmup on the exact workload
    "$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -n ${pgbench_args[@]+"${pgbench_args[@]}"} \
        -M prepared -c "$CLIENTS" -j "$CLIENTS" -T "$WARMUP" postgres >/dev/null 2>&1

    local tps
    tps=$("$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -n ${pgbench_args[@]+"${pgbench_args[@]}"} \
        -M prepared -c "$CLIENTS" -j "$CLIENTS" -T "$DURATION" postgres 2>/dev/null \
        | awk '/^tps =/ {print $3}')

    if [ -n "$preload" ]; then
        local info
        info=$("$PG_BIN/psql" -At -F '/' -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
SELECT pg_stat_force_next_flush();
SELECT entry_count, skipped FROM pg_stat_columns_info();
SQL
        )
        info=$(echo "$info" | tail -n 1)
        printf "  %-36s | ext      | %12s tps | entries/skipped=%s\n" "$name" "$tps" "$info"
    else
        printf "  %-36s | vanilla  | %12s tps\n" "$name" "$tps"
    fi
}

run_pair() {
    local name="$1"
    local schema="$2"
    shift 2

    if [ "$MODE" = "baseline" ] || [ "$MODE" = "both" ]; then
        run_one "$name" "$schema" "" "$@"
    fi
    if [ "$MODE" = "ext" ] || [ "$MODE" = "both" ]; then
        run_one "$name" "$schema" "pg_stat_columns" "$@"
    fi
}

want_workload() {
    local key="$1"
    [ "$WORKLOADS" = "all" ] || [[ ",$WORKLOADS," == *",$key,"* ]]
}

write_scripts
echo "=== Benchmark Suite ($PG_VER, clients=$CLIENTS, scale=$SCALE, warmup=${WARMUP}s, duration=${DURATION}s, fresh cluster per run) ==="

want_workload select && run_pair "select-only     (2 cols, 1 table)"    "pgbench" -S
want_workload tpcb   && run_pair "tpcb-like       (4 tables RW)"        "pgbench"
want_workload wide   && run_pair "wide 30-col     (30 cols, 1 table)"   "wide"    -f "$BENCH_ROOT/wide_select.sql"
want_workload join2  && run_pair "2x30-col JOIN   (60 cols, 2 tables)"  "wide"    -f "$BENCH_ROOT/wide_join2.sql"
want_workload join5  && run_pair "5x30-col JOIN   (150 cols, 5 tables)" "wide"    -f "$BENCH_ROOT/wide_join5.sql"
exit 0
