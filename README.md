# pg_stat_columns (0.9)

A PostgreSQL 18+ C extension that tracks per-column `SELECT`, `INSERT`, and `UPDATE` statement counts, row counts (`select_rows`, `insert_rows`, `update_rows`), and last-seen timestamps for user tables using PostgreSQL's **Custom Cumulative Statistics API** (`pgstat_register_kind`), inspired by `pganalyze/pg_stat_plans` and `pg_stat_statements`.

## How It Works

* **Native `pgstats` integration:** Registers a variable-numbered custom stats kind (`PGSTAT_KIND_COLUMNS`) with PostgreSQL 18+'s built-in `dshash`-backed cumulative statistics subsystem (`pgstat_register_kind`), including backend-local pending accumulation (`flush_pending_cb`). Clean-restart persistence always uses a dedicated `$PGDATA/pg_stat/pg_stat_columns.stat` file so PostgreSQL's core `pgstat.stat` is never touched.
* **Collision-free 64-bit key:** Packs `(Oid relid, AttrNumber attnum)` directly into PostgreSQL 18+'s `uint64 PgStat_HashKey.objid` alongside `MyDatabaseId`.
* **Accurate executor instrumentation:**
  * `ExecutorRun_hook` reads `rte->relkind` and already-open `estate->es_relations[]`, snapshots live per-table + index + unpruned leaf-partition (`PlannedStmt->appendRelations` filtered by `EState->es_unpruned_relids`) counters via `pgstat_fetch_pending_entry()`, merges multiple aliases of the same table (self-joins) into one slot, and records statement counts, row counts, and statement-start timestamps in one pass.
  * `ExecutorFinish_hook` and `ProcessUtility_hook` maintain `nesting_level` so statements inside `CALL`, `DO` blocks, and `AFTER` triggers are properly treated as nested under `track = 'top'`, while preserving top-level tracking for `EXECUTE`, cursor `FETCH`/`MOVE`, `CREATE TABLE AS`, `REFRESH MATERIALIZED VIEW`, `EXPLAIN ANALYZE`, and `COPY (SELECT ...) TO`, tracking relation-targeted `COPY FROM`/`COPY TO`, and capturing rows produced by unconsumed data-modifying CTEs (`ExecPostprocessPlan`).
  * Parallel workers inherit the leader's tracking decision via a shared per-backend flag and record their own row deltas without inflating statement counts or timestamps.
* **User tables only:** Tracks ordinary tables (`'r'`) and partitioned tables (`'p'`); excludes views (including `pg_stat_columns` itself), sequences, indexes, TOAST, and system catalogs (unless `pg_stat_columns.track_catalogs = on`). Queries through user views credit the underlying user table's columns directly.
* **Transactional cleanup:** Hooks `object_access_hook` (`OAT_DROP`) and calls `pgstat_drop_transactional()` so `ALTER TABLE ... DROP COLUMN` and `DROP TABLE` clean up stats on commit (and preserve them on rollback).

## Build & Install

Supports **PostgreSQL 18+**:

```bash
# Point PG_CONFIG to your PostgreSQL 18+ installation
make PG_CONFIG=/usr/pgsql-19/bin/pg_config
make PG_CONFIG=/usr/pgsql-19/bin/pg_config install
```

Add to `postgresql.conf` and restart PostgreSQL:

```ini
shared_preload_libraries = 'pg_stat_columns'
```

Then enable the SQL views and functions in each database:

```sql
CREATE EXTENSION pg_stat_columns;
```

## Uninstalling

Because `pg_stat_columns` always stores its persistence file separately at `$PGDATA/pg_stat/pg_stat_columns.stat`, PostgreSQL's core `pgstat.stat` never contains `pg_stat_columns` entries. Uninstalling is a single restart and never resets built-in cluster statistics (`pg_stat_user_tables`, etc.):

1. Drop the SQL objects in each database where the extension was created:
   ```sql
   DROP EXTENSION pg_stat_columns;
   ```
2. Remove `pg_stat_columns` from `shared_preload_libraries` and restart PostgreSQL.
3. *(Optional)* Remove `$PGDATA/pg_stat/pg_stat_columns.stat` if you don't plan to re-enable the extension.

## Running Tests & Benchmarks

* **Regression, streaming replica, persistence & uninstall tests** (`pg_regress` against `expected/pg_stat_columns.out` on primary and `expected/pg_stat_columns_replica.out` on a hot-standby streaming replica, plus clean-restart persistence on both primary and replica, capacity/`DROP` recovery, and 1-step safe-uninstall checks in a temporary PG 18+ cluster, no global install required):
  ```bash
  ./run_tests.sh
  # Or target a specific PostgreSQL version (e.g. PG 18):
  PG_CONFIG=/usr/pgsql-18/bin/pg_config ./run_tests.sh
  ```
* **Benchmarks:**
  ```bash
  CLIENTS=8 DURATION=600 ./bench.sh      # tpcb-like, wide 30-col, 5x10-col JOIN
  CLIENTS=8 ./bench_join.sh              # multi-round 2x30-col JOIN (60 cols/query)
  ```

## Benchmarks (8 Clients, 10 Minutes per Workload)

Measured sequentially on **Google Compute Engine `n2-standard-8` (8 vCPUs Intel Xeon @ 2.80 GHz, 32 GB RAM, `x86_64`, Rocky Linux 9.9)** with `pgbench -M prepared -c 8 -j 8 -T 600`, using a **fresh cluster and 15-second per-workload warmup** for every run (`scale=20`, `shared_buffers=1GB`, `synchronous_commit=off`, `full_page_writes=off`, `autovacuum=on`, `max_wal_size=4GB`, `checkpoint_timeout=5min`; all tracked column counts verified exact with `skipped = 0` and `0` errors):

### PostgreSQL 19.0 (PGDG, `x86_64`)

| Workload | Columns / query | Vanilla PG 19.0 | With `pg_stat_columns` 0.9 | Latency (Vanilla → Ext) | Delta |
| --- | ---: | ---: | ---: | ---: | ---: |
| `tpcb-like` (1 SELECT + 3 UPDATE + 1 INSERT) | 11 (4 tables) | 31,594 tps | 31,792 tps | 0.253 → 0.251 ms | **+0.63%** *(noise)* |
| `wide 30-col` (`SELECT *` PK lookup) | 30 (1 table) | 231,792 tps | 218,706 tps | 0.034 → 0.036 ms | **-5.65%** |
| `5×10-col JOIN` (`SELECT *` PK join) | 50 (5 tables) | 97,449 tps | 92,377 tps | 0.082 → 0.086 ms | **-5.20%** |

### PostgreSQL 18.7 (PGDG, `x86_64`)

| Workload | Columns / query | Vanilla PG 18.7 | With `pg_stat_columns` 0.9 | Latency (Vanilla → Ext) | Delta |
| --- | ---: | ---: | ---: | ---: | ---: |
| `tpcb-like` (1 SELECT + 3 UPDATE + 1 INSERT) | 11 (4 tables) | 31,920 tps | 31,515 tps | 0.250 → 0.254 ms | **-1.27%** |
| `wide 30-col` (`SELECT *` PK lookup) | 30 (1 table) | 236,282 tps | 221,383 tps | 0.034 → 0.036 ms | **-6.31%** |
| `5×10-col JOIN` (`SELECT *` PK join) | 50 (5 tables) | 98,532 tps | 93,140 tps | 0.081 → 0.086 ms | **-5.47%** |

*Overhead scales with `(queries/sec × columns touched per query)`, not rows modified per statement, because updates accumulate in backend-local pending memory and flush asynchronously to PostgreSQL's `pgstats` shared hash. Over sustained 10-minute runs, read/write OLTP (`tpcb-like` with `autovacuum = on`) shows negligible overhead (~0% to -1.27%, within normal checkpoint/autovacuum variance). Even under extreme in-memory prepared `SELECT *` microbenchmarks driving **~4.6–6.6 million column updates/sec** across 8 cores, overhead stays consistently around **~5.2–6.3%** (+2–5 µs/query) with `< 0.3%` minute-to-minute variance and zero lock-contention stalls.*

### Memory & Contention Footprint

* **Shared memory (`dshash` / DSA):** ~150–190 bytes per tracked column (`PgStatShared_HashEntry` + `PgStatShared_Common` + 72-byte `PgStat_ColumnStats`), plus one small shared state struct (`< 1 KB` for default `max_connections`) for `skipped`, `stats_reset`, per-backend parallel worker flags, and (on PG 18) `entry_count`.
  * Default `pg_stat_columns.max = 10000`: **~2 MB** max shared memory.
  * `pg_stat_columns.max = 100000`: **~20 MB** max shared memory.
  * `pg_stat_columns.max` is a **soft, cluster-wide** limit (concurrent backends can slightly race past it, and entries across all databases count toward it). Once reached, existing entries keep updating while untracked keys are cached locally as skipped (avoiding repeated shared `dshash` locks) and counted in `pg_stat_columns_info().skipped`.
* **Per-backend local memory:** ~120 bytes per distinct column touched by that backend (`PgStat_EntryRef` + 72-byte `PgStat_ColumnPending`; pending allocations are freed automatically after each flush), plus a 4 KB local skipped-key cache.
* **On-disk stats file (`pg_stat/pg_stat_columns.stat`):** ~88 bytes per tracked column (~0.9 MB per 10,000 columns), persisted on clean shutdown and unlinked on startup (discarded on crash recovery, matching core `pgstat.stat` semantics).
* **Lock contention:**
  * **Query execution:** Zero shared-memory locks in steady state (updates hit backend-local `pgStatEntryRefHash`).
  * **Stats flush:** Per-entry `LWLock` acquired only during periodic `pgstat_report_stat()` flushes (~500 ms interval at transaction end), using `nowait = true` on the first pass so contended entries never stall backends.
  * **Reading `pg_stat_columns`:** Briefly takes shared `dshash` partition locks while copying stats structs into backend-local memory, then releases all locks before joining `pg_class` / `pg_attribute`.

## Views & Functions

* **`pg_stat_columns`** — Current-database view joining column stats with `pg_class`, `pg_namespace`, and `pg_attribute`:
  * `relid`, `schemaname`, `relname`, `attnum`, `attname`
  * `select_count`, `insert_count`, `update_count` (executed statement counts)
  * `select_rows`, `insert_rows`, `update_rows` (rows read/inserted/updated while targeting the column)
  * `last_select`, `last_insert`, `last_update`
* **`pg_stat_columns_all`** — Cluster-wide view across all databases (requires `pg_read_all_stats`).
* **`pg_stat_columns_reset(dbid oid DEFAULT NULL, relid oid DEFAULT NULL, attnum int2 DEFAULT NULL)`** — Drops all entries across the cluster when called with all `NULL`s (also resetting `skipped` and updating `stats_reset` in `pg_stat_columns_info()`), or drops entries matching the supplied filters. When `relid` or `attnum` is supplied without `dbid`, `dbid` defaults to the current database (`MyDatabaseId`) to prevent accidental cross-database drops.
* **`pg_stat_columns_info()`** — Returns `(entry_count, max_entries, skipped, stats_reset, stats_kind)`. *(Persists `skipped` and `stats_reset` alongside column stats across clean restarts in `pg_stat/pg_stat_columns.stat`.)*

*(Note: Queries targeting a partitioned table record column stats on the parent table, since PostgreSQL attaches `RTEPermissionInfo` to the parent rather than individual child partitions. Filtering `AND NOT c.relispartition` avoids listing child partitions with `0` counts.)*

## Configuration (GUCs)

| Parameter | Context | Default | Description |
| --- | --- | --- | --- |
| `pg_stat_columns.track` | `superuser` | `'top'` | `'none'`, `'top'` (top-level statements only), or `'all'` (includes statements inside functions, procedures, `DO` blocks, and triggers). |
| `pg_stat_columns.max` | `sighup` | `10000` | Soft cluster-wide limit on tracked column entries in shared memory (`100`–`1000000`). |
| `pg_stat_columns.track_catalogs` | `superuser` | `off` | Include system catalog tables (`relid < FirstNormalObjectId`). |
| `pg_stat_columns.track_timestamps` | `superuser` | `on` | Track `last_select`, `last_insert`, and `last_update` timestamps (uses `GetCurrentStatementStartTimestamp()`). |
| `pg_stat_columns.track_defaults` | `superuser` | `on` | On `INSERT` and `COPY FROM`, also credit columns populated via `DEFAULT` (including `serial`/`bigserial`), `IDENTITY`, or `GENERATED ... STORED` (excludes `VIRTUAL` generated columns). |

## Notes & Limitations

* **Custom Stats Kind ID:** Uses `PGSTAT_KIND_EXPERIMENTAL` (`24`) by default. Before deploying alongside other experimental custom-stats extensions or publishing a `1.0` release, reserve a dedicated ID in `[25, 32]` on the [PostgreSQL CustomCumulativeStats wiki](https://wiki.postgresql.org/wiki/CustomCumulativeStats) and update `PGSTAT_KIND_COLUMNS` in `pg_stat_columns.h`.
* **`select_rows` semantics:** Counts tuples scanned/fetched from the table and its indexes (`seq_tup_read + idx_tup_fetch`, plus a fallback to index `tuples_returned` when heap fetches are `0` to cover Index-Only Scans). For example, a Sequential Scan over a 1,000-row table with `WHERE b > 990` records `select_rows = 1000` (all 1,000 visible tuples evaluated), whereas an Index Scan matching 10 rows records `select_rows = 10`. Because Index-Only Scan detection uses a `0`-heap-fetch heuristic, an Index-Only Scan that performs partial heap fetches (pages not all-visible) counts only the heap-fetched rows, and an Index Scan whose matched index entries are all dead/invisible may credit scanned index entries.
* **View, generated-column, `COPY`, and partitioned-DML semantics:**
  * Querying a subset of columns from a user view credits all underlying columns referenced in the view's definition (reflecting PostgreSQL's `RTEPermissionInfo->selectedCols`).
  * `GENERATED ... STORED` columns are credited on `INSERT` and `COPY FROM` (when `track_defaults = on`), but not on `UPDATE` when referenced source columns change.
  * `COPY ... FROM ... WHERE <cond>` tracks inserted columns (and defaults), not extra columns only read in the `WHERE` filter.
  * For partitioned tables without child `appendRelations`, plain `INSERT` tuple routing falls back to `es_processed`; partitioned `INSERT ... ON CONFLICT DO UPDATE`, writable CTEs inserting into partitioned targets, and cross-partition `UPDATE` row movement record `insert_count`/`update_count` on the parent but may report `0` for `insert_rows`/`update_rows`.
* **Not tracked:** Materialized views (`'m'`, though `REFRESH MATERIALIZED VIEW` tracks reads on the underlying user tables), foreign tables (`'f'`), and logical replication apply workers (which do not run through `ExecutorRun`).
* **Pending flush delay:** Like built-in `pg_stat_user_tables`, counters accumulate locally per backend and flush at transaction end; call `SELECT pg_stat_force_next_flush();` if you want immediate visibility in interactive testing.

## License

Licensed under the [PostgreSQL License](LICENSE).
