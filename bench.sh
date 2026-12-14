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
WARMUP="${WARMUP:-10}"
CLIENTS="${CLIENTS:-8}"
SCALE="${SCALE:-20}"
SHARED_BUFFERS="${SHARED_BUFFERS:-1GB}"
AUTOVACUUM="${AUTOVACUUM:-on}"
CHECKPOINT_TIMEOUT="${CHECKPOINT_TIMEOUT:-5min}"
MAX_WAL_SIZE="${MAX_WAL_SIZE:-4GB}"
PROGRESS="${PROGRESS:-0}" # e.g. 60 for per-minute pgbench progress lines
LOG_DIR="${LOG_DIR:-}"    # optional directory to save raw pgbench & pg logs
WORKLOADS="${WORKLOADS:-all}" # all | comma-separated subset (tpcb,wide,join5)

if [ -n "$LOG_DIR" ]; then
    mkdir -p "$LOG_DIR"
    printf "pg_ver\tworkload\tmode\ttps\tlat_ms\tentries_skipped\tpg_errs\n" > "$LOG_DIR/summary.tsv"
fi

cleanup() {
    if [ -f "$BENCH_ROOT/data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" stop -m immediate >/dev/null 2>&1 || true
    fi
    rm -rf "$BENCH_ROOT"
}
trap cleanup EXIT

prepare_cluster() {
    local schema="$1"  # pgbench | wide | join5
    local preload="$2"

    if [ -f "$BENCH_ROOT/data/postmaster.pid" ]; then
        "$PG_BIN/pg_ctl" -D "$BENCH_ROOT/data" stop -m immediate >/dev/null 2>&1 || true
    fi
    rm -rf "$BENCH_ROOT/data" "$BENCH_ROOT/sock" "$BENCH_ROOT/ext" "$BENCH_ROOT/pg.log"
    mkdir -p "$BENCH_ROOT/data" "$BENCH_ROOT/sock" "$BENCH_ROOT/ext/extension"
    cp "$SCRIPT_DIR/pg_stat_columns.control" \
       "$SCRIPT_DIR/pg_stat_columns--0.9.sql" \
       "$BENCH_ROOT/ext/extension/"

    "$PG_BIN/initdb" -D "$BENCH_ROOT/data" --no-instructions --auth=trust -U postgres >/dev/null 2>&1

    cat <<EOF >> "$BENCH_ROOT/data/postgresql.conf"
listen_addresses = ''
unix_socket_directories = '$BENCH_ROOT/sock'
logging_collector = off
shared_buffers = $SHARED_BUFFERS
synchronous_commit = off
full_page_writes = off
autovacuum = $AUTOVACUUM
autovacuum_naptime = 15s
autovacuum_vacuum_cost_limit = 1000
checkpoint_timeout = $CHECKPOINT_TIMEOUT
checkpoint_completion_target = 0.9
max_wal_size = $MAX_WAL_SIZE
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
    elif [ "$schema" = "wide" ]; then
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
INSERT INTO wide_tbl1
SELECT g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g,g, g,g,g,g
FROM generate_series(1, 10000) AS g;
VACUUM ANALYZE;
CHECKPOINT;
SQL
    elif [ "$schema" = "join5" ]; then
        "$PG_BIN/psql" -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 >/dev/null <<'SQL'
DO $$
DECLARE
    i int;
BEGIN
    FOR i IN 1..5 LOOP
        EXECUTE format($f$
            CREATE TABLE join_tbl%s (
                id int PRIMARY KEY,
                c01 int, c02 int, c03 int, c04 int, c05 int,
                c06 int, c07 int, c08 int, c09 int
            );
            INSERT INTO join_tbl%s
            SELECT g, g,g,g,g,g, g,g,g,g
            FROM generate_series(1, 10000) AS g;
        $f$, i, i);
    END LOOP;
END;
$$;
VACUUM ANALYZE;
CHECKPOINT;
SQL
    else
        echo "Unknown schema: $schema" >&2
        exit 1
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

    cat <<'SQL' > "$BENCH_ROOT/join5_10col.sql"
\set id random(1, 10000)
SELECT * FROM join_tbl1 t1
JOIN join_tbl2 t2 ON t1.id = t2.id
JOIN join_tbl3 t3 ON t1.id = t3.id
JOIN join_tbl4 t4 ON t1.id = t4.id
JOIN join_tbl5 t5 ON t1.id = t5.id
WHERE t1.id = :id;
SQL
}

run_one() {
    local key="$1"
    local name="$2"
    local schema="$3"
    local preload="$4"
    shift 4
    local pgbench_args=("$@")
    local mode="vanilla"
    [ -n "$preload" ] && mode="ext"

    local run_log="$BENCH_ROOT/${key}_${mode}.log"
    if [ -n "$LOG_DIR" ]; then
        run_log="$LOG_DIR/${key}_${mode}.log"
    fi

    prepare_cluster "$schema" "$preload"

    # Dedicated warmup on the exact workload
    "$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -n ${pgbench_args[@]+"${pgbench_args[@]}"} \
        -M prepared -c "$CLIENTS" -j "$CLIENTS" -T "$WARMUP" postgres >/dev/null 2>&1

    local progress_args=()
    if [ "$PROGRESS" -gt 0 ] && [ "$DURATION" -ge "$PROGRESS" ]; then
        progress_args=(-P "$PROGRESS")
    fi

    "$PG_BIN/pgbench" -h "$BENCH_ROOT/sock" -U postgres -n \
        ${pgbench_args[@]+"${pgbench_args[@]}"} \
        ${progress_args[@]+"${progress_args[@]}"} \
        -M prepared -c "$CLIENTS" -j "$CLIENTS" -T "$DURATION" postgres \
        2>&1 | tee "$run_log" | awk '/^progress:/ { print "    " $0; fflush(); }'

    local tps lat err_cnt info
    tps=$(awk '/^tps =/ {print $3}' "$run_log")
    lat=$(awk '/^latency average =/ {print $4}' "$run_log")
    err_cnt=$(grep -cE 'ERROR:|FATAL:|PANIC:' "$BENCH_ROOT/pg.log" || true)
    if [ -n "$LOG_DIR" ]; then
        cp "$BENCH_ROOT/pg.log" "$LOG_DIR/${key}_${mode}.pg.log"
    fi

    if [ -n "$preload" ]; then
        info=$("$PG_BIN/psql" -At -F '/' -h "$BENCH_ROOT/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
SELECT pg_stat_force_next_flush();
SELECT entry_count, skipped FROM pg_stat_columns_info();
SQL
        )
        info=$(echo "$info" | tail -n 1)
        printf "  %-36s | ext      | %12s tps | lat=%7s ms | entries/skipped=%-6s | pg_errs=%s\n" \
            "$name" "$tps" "$lat" "$info" "$err_cnt"
    else
        info="-"
        printf "  %-36s | vanilla  | %12s tps | lat=%7s ms | pg_errs=%s\n" \
            "$name" "$tps" "$lat" "$err_cnt"
    fi

    if [ -n "$LOG_DIR" ]; then
        printf "%s\t%s\t%s\t%s\t%s\t%s\t%s\n" \
            "$PG_VER" "$key" "$mode" "$tps" "$lat" "$info" "$err_cnt" >> "$LOG_DIR/summary.tsv"
    fi
}

run_pair() {
    local key="$1"
    local name="$2"
    local schema="$3"
    shift 3

    if [ "$MODE" = "baseline" ] || [ "$MODE" = "both" ]; then
        run_one "$key" "$name" "$schema" "" "$@"
    fi
    if [ "$MODE" = "ext" ] || [ "$MODE" = "both" ]; then
        run_one "$key" "$name" "$schema" "pg_stat_columns" "$@"
    fi
}

want_workload() {
    local key="$1"
    [ "$WORKLOADS" = "all" ] || [[ ",$WORKLOADS," == *",$key,"* ]]
}

write_scripts
echo "=== Benchmark Suite ($PG_VER, clients=$CLIENTS, scale=$SCALE, autovacuum=$AUTOVACUUM, warmup=${WARMUP}s, duration=${DURATION}s, fresh cluster per run) ==="

want_workload tpcb  && run_pair "tpcb"  "tpcb-like       (4 tables RW)"        "pgbench"
want_workload wide  && run_pair "wide"  "wide 30-col     (30 cols, 1 table)"   "wide"  -f "$BENCH_ROOT/wide_select.sql"
want_workload join5 && run_pair "join5" "5x10-col JOIN   (50 cols, 5 tables)"  "join5" -f "$BENCH_ROOT/join5_10col.sql"
exit 0
