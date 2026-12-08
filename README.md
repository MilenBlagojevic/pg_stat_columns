# pg_stat_columns (0.9)

A PostgreSQL 19+ C extension that tracks per-column `SELECT`, `INSERT`, and `UPDATE` statement counts, actual row counts (`select_rows`, `insert_rows`, `update_rows`), and last-seen timestamps for user tables using PostgreSQL's **Custom Cumulative Statistics API** (`pgstat_register_kind`), modeled on `pganalyze/pg_stat_plans`.

## How It Works

* **Zero custom shared-memory allocator:** Registers a variable-numbered custom stats kind (`PGSTAT_KIND_COLUMNS`) with PostgreSQL 19's built-in `dshash`-backed cumulative statistics subsystem (`pgstat_register_kind`), including backend-local pending accumulation (`flush_pending_cb`) and clean-restart persistence (`write_to_file = true`).
* **Collision-free 64-bit key:** Packs `(Oid relid, AttrNumber attnum)` directly into PostgreSQL 19's `uint64 PgStat_HashKey.objid` alongside `MyDatabaseId`.
* **Single-pass low-overhead hook:** Hooks `ExecutorRun_hook` (skipping `EXPLAIN`-only plans and failed statements), reads `rte->relkind` and already-open `estate->es_relations[]` directly (no extra locks or syscache lookups), captures per-table + index row deltas from PostgreSQL's own `pgstat` relation counters, and records statement counts, row counts, and timestamps in one pass.
* **User tables only:** Tracks ordinary tables (`'r'`) and partitioned tables (`'p'`); excludes views (including `pg_stat_columns` itself), sequences, indexes, TOAST, and system catalogs (unless `pg_stat_columns.track_catalogs = on`). Queries through user views credit the underlying user table's columns directly.
* **Transactional cleanup:** Hooks `object_access_hook` (`OAT_DROP`) and calls `pgstat_drop_transactional()` so `ALTER TABLE ... DROP COLUMN` and `DROP TABLE` clean up stats on commit (and preserve them on rollback).

## Build & Install

```bash
make PG_CONFIG=/opt/homebrew/opt/postgresql@19/bin/pg_config
make PG_CONFIG=/opt/homebrew/opt/postgresql@19/bin/pg_config install
```

Add to `postgresql.conf` and restart PostgreSQL:

```ini
shared_preload_libraries = 'pg_stat_columns'
```

Then enable the SQL views and functions in each database:

```sql
CREATE EXTENSION pg_stat_columns;
```

## Running Tests & Benchmarks

* **Integration tests** (temporary PG 19 cluster, no global install required):
  ```bash
  ./run_tests.sh
  ```
* **Benchmarks:**
  ```bash
  CLIENTS=8 ./bench.sh       # select-only, 30-col wide SELECT *, TPC-B read/write
  CLIENTS=8 ./bench_join.sh  # 2x30-col JOIN (60 cols/query)
  ```
* **Linux VM (macOS via Lima + Rocky Linux 9 + PGDG PG 19):**
  ```bash
  brew install lima
  limactl start --name=rocky9-pg19 lima/rocky9-pg19.yaml
  limactl shell rocky9-pg19

  # Inside the VM: sync your latest macOS edits, compile, and run tests
  rsync -a --delete --exclude '*.o' --exclude '*.dylib' --exclude '*.so' --exclude '.git' \
    /Users/milen/pg_stat_columns/ ~/pg_stat_columns/
  cd ~/pg_stat_columns && make clean all && ./run_tests.sh

  # Optionally install into the VM's system PostgreSQL 19
  sudo make PG_CONFIG=/usr/pgsql-19/bin/pg_config install
  sudo /usr/pgsql-19/bin/postgresql-19-setup initdb
  sudo systemctl enable --now postgresql-19
  ```

## Benchmarks (8 Clients)

Measured on **PostgreSQL 19.0** (Homebrew, Apple M3 Pro 12-core, macOS 27.2.1) with `pgbench -M prepared -c 8 -j 8 -T 5`, `shared_buffers = 256MB`, `synchronous_commit = off`, `autovacuum = off` (isolating CPU overhead of the extension):

| Workload | Columns / query | Vanilla PG 19.0 | With `pg_stat_columns` 0.9 | Delta |
| --- | ---: | ---: | ---: | ---: |
| `select-only` (`pgbench -S`) | 2 | 242,895 tps | 242,866 tps | **-0.01%** |
| `tpcb-like` (1 SELECT + 3 UPDATE + 1 INSERT) | 4 tables | 31,936 tps | 31,813 tps | **-0.38%** |
| `wide 30-col` (`SELECT *` PK lookup) | 30 | 224,979 tps | 223,514 tps | **-0.65%** |
| `2×30-col JOIN` (`SELECT *` PK join, 3-round avg) | 60 | 178,787 tps | 174,850 tps | **-2.20%** |

*Overhead scales with `(queries/sec × columns touched per query)`, not rows modified per statement, because updates accumulate in backend-local pending memory and flush asynchronously to PostgreSQL 19's `pgstats` shared hash.*

### Memory & Contention Footprint

* **Shared memory (`dshash` / DSA):** ~160–200 bytes per tracked column (`PgStatShared_HashEntry` + `PgStatShared_Common` + 80-byte `PgStat_ColumnStats`).
  * Default `pg_stat_columns.max = 10000`: **~2 MB** max shared memory.
  * `pg_stat_columns.max = 100000`: **~20 MB** max shared memory.
  * Once `pg_stat_columns.max` is reached, existing entries keep updating while new columns are skipped until entries are dropped or reset.
* **Per-backend local memory:** ~120 bytes per distinct column touched by that backend (`PgStat_EntryRef` + 72-byte `PgStat_ColumnPending`; pending allocations are freed automatically after each flush).
* **On-disk stats file (`pgstat.stat`):** ~96 bytes per tracked column (~1 MB per 10,000 columns), persisted only on clean shutdown when `write_to_file = true`.
* **Lock contention:**
  * **Query execution:** Zero shared-memory locks in steady state (updates hit backend-local `pgStatEntryRefHash`).
  * **Stats flush:** Per-entry `LWLock` acquired only during periodic `pgstat_report_stat()` flushes (~500 ms interval at transaction end), using `nowait = true` on the first pass so contended entries never stall backends.
  * **Reading `pg_stat_columns`:** Briefly takes shared `dshash` partition locks while copying stats structs into backend-local memory, then releases all locks before joining `pg_class` / `pg_attribute`.
* **Tuning knob:** Set `pg_stat_columns.track_timestamps = off` to skip `GetCurrentTimestamp()` if timestamps are not needed.

## Views & Functions

* **`pg_stat_columns`** — Current-database view joining column stats with `pg_class`, `pg_namespace`, and `pg_attribute`:
  * `relid`, `schemaname`, `relname`, `attnum`, `attname`
  * `select_count`, `insert_count`, `update_count` (executed statement counts)
  * `select_rows`, `insert_rows`, `update_rows` (rows read/inserted/updated while targeting the column)
  * `last_select`, `last_insert`, `last_update`, `stats_reset`
* **`pg_stat_columns_all`** — Cluster-wide view across all databases (requires `pg_read_all_stats`).
* **`pg_stat_columns_reset(dbid oid DEFAULT NULL, relid oid DEFAULT NULL, attnum int2 DEFAULT NULL)`** — Drops all entries or entries matching the supplied filters.
* **`pg_stat_columns_info()`** — Returns `(entry_count, max_entries, stats_kind)`.

### Example: Find Columns Never Updated

```sql
SELECT
    n.nspname AS schemaname,
    c.relname,
    a.attname,
    COALESCE(s.select_count, 0) AS select_count,
    COALESCE(s.select_rows, 0)  AS select_rows,
    COALESCE(s.insert_rows, 0)  AS insert_rows,
    COALESCE(s.update_count, 0) AS update_count,
    COALESCE(s.update_rows, 0)  AS update_rows,
    s.last_update
FROM pg_attribute a
JOIN pg_class c ON c.oid = a.attrelid
JOIN pg_namespace n ON n.oid = c.relnamespace
LEFT JOIN pg_stat_columns s
    ON s.relid = a.attrelid AND s.attnum = a.attnum
WHERE c.relkind IN ('r', 'p')
  AND NOT c.relispartition
  AND n.nspname NOT IN ('pg_catalog', 'information_schema')
  AND a.attnum > 0
  AND NOT a.attisdropped
ORDER BY update_rows, c.relname, a.attnum;
```

*(Note: Queries targeting a partitioned table record column stats on the parent table, since PostgreSQL attaches `RTEPermissionInfo` to the parent rather than individual child partitions. Filtering `AND NOT c.relispartition` avoids listing child partitions with `0` counts.)*

## Configuration (GUCs)

| Parameter | Default | Description |
| --- | --- | --- |
| `pg_stat_columns.track` | `'top'` | `'none'`, `'top'` (top-level statements only), or `'all'` (includes statements inside functions/triggers). |
| `pg_stat_columns.max` | `10000` | Maximum number of tracked column entries in shared memory (`100`–`1000000`). |
| `pg_stat_columns.track_catalogs` | `off` | Include system catalog tables (`relid < FirstNormalObjectId`). |
| `pg_stat_columns.track_timestamps` | `on` | Track `last_select`, `last_insert`, and `last_update` timestamps. |
| `pg_stat_columns.track_defaults` | `on` | On `INSERT`, also credit columns populated via `DEFAULT` (including `serial`/`bigserial`), `IDENTITY`, or `GENERATED ... STORED` (excludes `VIRTUAL` generated columns). |

## Notes & Limitations

* **Custom Stats Kind ID:** Uses `PGSTAT_KIND_EXPERIMENTAL` (`24`) by default. Before deploying alongside other custom-stats extensions or publishing a release, reserve a dedicated ID in `[24, 32]` on the [PostgreSQL CustomCumulativeStats wiki](https://wiki.postgresql.org/wiki/CustomCumulativeStats) and update `PGSTAT_KIND_COLUMNS` in `pg_stat_columns.h`.
* **Row count semantics:** `select_rows` counts table/index tuples read (`seq_tup_read + idx_tup_fetch`, with index-only scan and partitioned-table fallbacks); `insert_rows` and `update_rows` count actual heap tuples inserted/updated (including `ON CONFLICT DO UPDATE` and modifying CTEs). `COPY` (a utility command) is not tracked.
* **Pending flush delay:** Like built-in `pg_stat_user_tables`, counters accumulate locally per backend and flush at transaction end; call `SELECT pg_stat_force_next_flush();` if you want immediate visibility in interactive testing.

## License

Licensed under the [PostgreSQL License](LICENSE).
