/*-------------------------------------------------------------------------
 *
 * pg_stat_columns_stats.c
 *		Custom Cumulative Statistics (pgstats) backend for pg_stat_columns.
 *
 * Registers PGSTAT_KIND_COLUMNS with PostgreSQL 18+'s shared-memory
 * cumulative statistics system (with write_to_file = false so core's
 * pgstat.stat is never polluted and uninstalling the extension can never
 * reset built-in cluster statistics). Clean-restart persistence is handled
 * via a dedicated pg_stat/pg_stat_columns.stat file controlled by the
 * pg_stat_columns.save GUC.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <unistd.h>

#include "access/parallel.h"
#include "access/xact.h"
#include "lib/dshash.h"
#include "miscadmin.h"
#include "port/atomics.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/lwlock.h"
#include "storage/procnumber.h"
#include "storage/shmem.h"
#include "utils/dsa.h"
#include "utils/memutils.h"
#include "utils/timestamp.h"

#include "pg_stat_columns.h"

/* Standalone persistence file paths (relative to $PGDATA) */
#define PGSC_DUMP_FILE		PGSTAT_STAT_PERMANENT_DIRECTORY "/pg_stat_columns.stat"
#define PGSC_DUMP_TMPFILE	PGSTAT_STAT_PERMANENT_DIRECTORY "/pg_stat_columns.stat.tmp"
#define PGSC_FILE_MAGIC		0x50475343U /* "PGSC" */
#define PGSC_FILE_VERSION	1U

typedef struct PgscFileHeader
{
	uint32		magic;
	uint32		version;
	uint32		stats_size;
	uint32		reserved;
	uint64		nentries;
	uint64		skipped;
	int64		stats_reset_ts;
} PgscFileHeader;

typedef struct PgscFileRecord
{
	Oid			dboid;
	uint32		pad;
	uint64		objid;
	PgStat_ColumnStats stats;
} PgscFileRecord;

/* Filter struct passed via Datum to pgstat_drop_matching_entries() */
typedef struct PgscDropFilter
{
	bool		has_db;
	bool		has_rel;
	bool		has_att;
	Oid			dboid;
	Oid			relid;
	AttrNumber	attnum;
} PgscDropFilter;

/*
 * Shared-memory state (registered via RegisterShmemCallbacks() on PG 19+
 * or shmem_request_hook/shmem_startup_hook on PG 18) to track cluster-wide
 * skipped column operations, reset epoch/timestamp, startup load state,
 * per-leader parallel worker tracking flags, and (on PG 18) entry count.
 */
typedef struct PgscSharedState
{
	pg_atomic_uint64 skipped;
	pg_atomic_uint64 reset_epoch;
	pg_atomic_uint64 stats_reset_ts;
	pg_atomic_uint32 load_state;	/* 0 = unloaded, 1 = loading, 2 = loaded */
#if PG_VERSION_NUM < 190000
	pg_atomic_uint64 entry_count;
	pg_atomic_uint64 count_gen;
	pg_atomic_uint32 entry_count_dirty;
#endif
	int			num_procs;
	pg_atomic_uint32 worker_track[FLEXIBLE_ARRAY_MEMBER];
} PgscSharedState;

static PgscSharedState *pgsc_shared = NULL;

/*
 * Backend-local flag tracking whether transactional stats drops were queued
 * in the current transaction, so reset_epoch (and PG 18's entry_count_dirty)
 * are only updated at XACT_EVENT_COMMIT rather than pre-commit.
 */
static bool pgsc_xact_had_drops = false;

/*
 * Backend-local direct-mapped cache of keys known to be skipped while
 * pg_stat_columns.max is full. Invalidated whenever reset_epoch changes
 * or entry_count drops below pgsc_max.
 */
#define PGSC_SKIP_CACHE_SIZE	256
#define PGSC_SKIP_CACHE_MASK	(PGSC_SKIP_CACHE_SIZE - 1)

typedef struct PgscSkipSlot
{
	Oid			dboid;
	uint64		objid;
} PgscSkipSlot;

static PgscSkipSlot pgsc_skip_cache[PGSC_SKIP_CACHE_SIZE];
static uint64 pgsc_skip_cache_epoch = 0;
static bool pgsc_skip_cache_dirty = false;

static void pgsc_init_backend_cb(void);
static bool pgsc_flush_pending_cb(PgStat_EntryRef *sr, bool nowait);
static bool pgsc_match_drop_cb(PgStatShared_HashEntry *entry, Datum data);
static void pgsc_xact_callback(XactEvent event, void *arg);
static void pgsc_load_stats_if_needed(void);
static void pgsc_shutdown_save(int code, Datum arg);
static Size pgsc_shmem_size(void);
#if PG_VERSION_NUM >= 190000
static void pgsc_shmem_request(void *arg);
static void pgsc_shmem_init(void *arg);
#else
static shmem_request_hook_type prev_shmem_request_hook = NULL;
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;
static void pgsc_shmem_request(void);
static void pgsc_shmem_startup(void);
static uint64 pgsc_recount_entries(void);
#endif

static const PgStat_KindInfo pgsc_stats_kind_info = {
	.name = "pg_stat_columns",
	.fixed_amount = false,
	.accessed_across_databases = true,
	/*
	 * Keep write_to_file = false so pg_stat_columns never writes entries into
	 * PostgreSQL's core pgstat.stat file (avoiding built-in stats loss if the
	 * extension is removed from shared_preload_libraries). Persistence is
	 * handled via pg_stat/pg_stat_columns.stat instead.
	 */
	.write_to_file = false,
#if PG_VERSION_NUM >= 190000
	.track_entry_count = true,
#endif
	.shared_size = sizeof(PgStatShared_Column),
	.shared_data_off = offsetof(PgStatShared_Column, stats),
	.shared_data_len = sizeof(((PgStatShared_Column *) 0)->stats),
	.pending_size = sizeof(PgStat_ColumnPending),
	.init_backend_cb = pgsc_init_backend_cb,
	.flush_pending_cb = pgsc_flush_pending_cb,
};

static Size
pgsc_shmem_size(void)
{
	return add_size(offsetof(PgscSharedState, worker_track),
					mul_size(sizeof(pg_atomic_uint32), (Size) MaxBackends));
}

static void
pgsc_init_shared_state(void)
{
	pg_atomic_init_u64(&pgsc_shared->skipped, 0);
	pg_atomic_init_u64(&pgsc_shared->reset_epoch, 1);
	pg_atomic_init_u64(&pgsc_shared->stats_reset_ts, 0);
	pg_atomic_init_u32(&pgsc_shared->load_state, 0);
#if PG_VERSION_NUM < 190000
	pg_atomic_init_u64(&pgsc_shared->entry_count, 0);
	pg_atomic_init_u64(&pgsc_shared->count_gen, 1);
	pg_atomic_init_u32(&pgsc_shared->entry_count_dirty, 0);
#endif
	pgsc_shared->num_procs = MaxBackends;
	for (int i = 0; i < MaxBackends; i++)
		pg_atomic_init_u32(&pgsc_shared->worker_track[i], 0);
}

#if PG_VERSION_NUM >= 190000
static const ShmemCallbacks pgsc_shmem_callbacks = {
	.request_fn = pgsc_shmem_request,
	.init_fn = pgsc_shmem_init,
};

static void
pgsc_shmem_request(void *arg)
{
	ShmemRequestStruct(
					   .name = "pg_stat_columns_shared",
					   .size = pgsc_shmem_size(),
					   .ptr = (void **) &pgsc_shared
		);
}

static void
pgsc_shmem_init(void *arg)
{
	pgsc_init_shared_state();
}

static inline uint64
pgsc_read_entry_count_fast(void)
{
	return pgstat_get_entry_count(PGSTAT_KIND_COLUMNS);
}
#else
static void
pgsc_shmem_request(void)
{
	if (prev_shmem_request_hook)
		prev_shmem_request_hook();

	RequestAddinShmemSpace(MAXALIGN(pgsc_shmem_size()));
}

static void
pgsc_shmem_startup(void)
{
	bool		found;

	if (prev_shmem_startup_hook)
		prev_shmem_startup_hook();

	LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
	pgsc_shared = (PgscSharedState *) ShmemInitStruct("pg_stat_columns_shared",
													  pgsc_shmem_size(),
													  &found);
	if (!found)
		pgsc_init_shared_state();
	LWLockRelease(AddinShmemInitLock);
}

/*
 * Count live PGSTAT_KIND_COLUMNS entries in shared_hash and sync
 * pgsc_shared->entry_count if no concurrent creation/reset/commit raced
 * with the scan. Used on PG 18 (which lacks core's track_entry_count).
 */
static uint64
pgsc_recount_entries(void)
{
	dshash_seq_status hstat;
	PgStatShared_HashEntry *ps;
	uint64		gen_before = 0;
	uint64		count = 0;

	pgstat_assert_is_up();

	if (pgsc_shared != NULL)
		gen_before = pg_atomic_read_u64(&pgsc_shared->count_gen);

	dshash_seq_init(&hstat, pgStatLocal.shared_hash, false);
	while ((ps = dshash_seq_next(&hstat)) != NULL)
	{
		if (ps->key.kind == PGSTAT_KIND_COLUMNS && !ps->dropped)
			count++;
	}
	dshash_seq_term(&hstat);

	if (pgsc_shared != NULL &&
		pg_atomic_read_u64(&pgsc_shared->count_gen) == gen_before)
	{
		pg_atomic_write_u64(&pgsc_shared->entry_count, count);
		pg_atomic_write_u32(&pgsc_shared->entry_count_dirty, 0);
	}

	return count;
}

static inline uint64
pgsc_read_entry_count_fast(void)
{
	if (pgsc_shared == NULL)
		return 0;
	return pg_atomic_read_u64(&pgsc_shared->entry_count);
}
#endif

static inline void
pgsc_ensure_loaded(void)
{
	if (unlikely(pgsc_shared != NULL &&
				 pg_atomic_read_u32(&pgsc_shared->load_state) != 2))
		pgsc_load_stats_if_needed();
}

/*
 * Load persisted column statistics once after startup from
 * pg_stat/pg_stat_columns.stat and unlink the file (matching core pgstat
 * crash-recovery semantics so a subsequent crash never reloads stale stats).
 */
static void
pgsc_load_stats_if_needed(void)
{
	uint32		expected = 0;
	FILE	   *volatile file = NULL;
	volatile uint64 loaded = 0;

	if (pgsc_shared == NULL || pgStatLocal.shared_hash == NULL)
		return;

	if (pg_atomic_read_u32(&pgsc_shared->load_state) == 2)
		return;

	if (!pg_atomic_compare_exchange_u32(&pgsc_shared->load_state, &expected, 1))
	{
		/* Another process is currently loading; wait for it to finish */
		while (pg_atomic_read_u32(&pgsc_shared->load_state) == 1)
		{
			CHECK_FOR_INTERRUPTS();
			pg_usleep(1000L);
		}
		return;
	}

	PG_TRY();
	{
		if (!pgsc_save)
		{
			/* Persistence disabled: discard any old dump file */
			unlink(PGSC_DUMP_FILE);
		}
		else
		{
			file = AllocateFile(PGSC_DUMP_FILE, PG_BINARY_R);
			if (file == NULL)
			{
				if (errno != ENOENT)
					ereport(LOG,
							(errcode_for_file_access(),
							 errmsg("pg_stat_columns: could not open stats file \"%s\": %m",
									PGSC_DUMP_FILE)));
			}
			else
			{
				PgscFileHeader hdr;
				bool		ok = true;

				if (fread(&hdr, sizeof(hdr), 1, file) != 1)
				{
					ereport(LOG,
							(errmsg("pg_stat_columns: could not read header from \"%s\", ignoring file",
									PGSC_DUMP_FILE)));
					ok = false;
				}
				else if (hdr.magic != PGSC_FILE_MAGIC ||
						 hdr.version != PGSC_FILE_VERSION ||
						 hdr.stats_size != sizeof(PgStat_ColumnStats))
				{
					ereport(LOG,
							(errmsg("pg_stat_columns: incompatible stats file \"%s\", ignoring file",
									PGSC_DUMP_FILE)));
					ok = false;
				}

				if (ok)
				{
					pg_atomic_write_u64(&pgsc_shared->skipped, hdr.skipped);
					pg_atomic_write_u64(&pgsc_shared->stats_reset_ts,
										(uint64) hdr.stats_reset_ts);

					for (uint64 i = 0; i < hdr.nentries; i++)
					{
						PgscFileRecord rec;
						PgStat_EntryRef *sr;
						PgStatShared_Column *shstat;
						bool		created = false;

						if (fread(&rec, sizeof(rec), 1, file) != 1)
						{
							ereport(LOG,
									(errmsg("pg_stat_columns: truncated stats file \"%s\" after " UINT64_FORMAT " entries",
											PGSC_DUMP_FILE, loaded)));
							break;
						}

						if (loaded >= (uint64) pgsc_max)
							break;

						if (!OidIsValid(rec.dboid) ||
							!OidIsValid(pgsc_unpack_relid(rec.objid)) ||
							pgsc_unpack_attnum(rec.objid) <= 0)
							continue;

						sr = pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS,
												  rec.dboid, rec.objid,
												  true, &created);
						if (sr != NULL)
						{
							pgstat_lock_entry(sr, false);
							shstat = (PgStatShared_Column *) sr->shared_stats;
							shstat->stats = rec.stats;
							pgstat_unlock_entry(sr);

							if (created)
								loaded++;
						}
					}
				}

				FreeFile(file);
				file = NULL;

				/*
				 * Remove the dump file after reading (matching core pgstat) so
				 * an unclean crash cannot reload stale pre-crash counters.
				 */
				if (unlink(PGSC_DUMP_FILE) != 0 && errno != ENOENT)
					ereport(LOG,
							(errcode_for_file_access(),
							 errmsg("pg_stat_columns: could not unlink \"%s\": %m",
									PGSC_DUMP_FILE)));
			}
		}

#if PG_VERSION_NUM < 190000
		pg_atomic_fetch_add_u64(&pgsc_shared->count_gen, 1);
		pg_atomic_write_u64(&pgsc_shared->entry_count, loaded);
		pg_atomic_write_u32(&pgsc_shared->entry_count_dirty, 0);
#endif
	}
	PG_FINALLY();
	{
		if (file != NULL)
			FreeFile(file);
		pg_atomic_write_u32(&pgsc_shared->load_state, 2);
	}
	PG_END_TRY();
}

/*
 * Checkpointer / standalone-backend before_shmem_exit callback:
 * Runs in LIFO order right after pgstat_before_server_shutdown() and before
 * pgstat_shutdown_hook() detaches pgStatLocal.shared_hash, after all client
 * backends have exited and flushed pending column counters.
 */
static void
pgsc_shutdown_save(int code, Datum arg)
{
	dshash_seq_status hstat;
	PgStatShared_HashEntry *ps;
	PgscFileRecord *records = NULL;
	uint64		capacity = 64;
	uint64		count = 0;
	uint64		skipped = 0;
	int64		reset_ts = 0;
	FILE	   *file = NULL;
	PgscFileHeader hdr;
	bool		write_ok = true;
	bool		attached_here = false;

	/* Do not persist on abnormal / crash exit */
	if (code != 0)
		return;

	if (!pgsc_save)
	{
		unlink(PGSC_DUMP_FILE);
		return;
	}

	/*
	 * pgstat_initialize() registers pgstat_shutdown_hook AFTER init_backend_cb,
	 * so LIFO before_shmem_exit runs pgstat_shutdown_hook first and detaches
	 * pgStatLocal.shared_hash. Re-attach briefly while shared memory is still
	 * live (postmaster holds the base DSA refcount until on_shmem_exit).
	 */
	if (pgStatLocal.shared_hash == NULL)
	{
		if (pgStatLocal.shmem == NULL || pgStatLocal.shmem->raw_dsa_area == NULL)
			return;
		pgstat_attach_shmem();
		attached_here = true;
	}

	if (pgStatLocal.shared_hash == NULL || pgStatLocal.dsa == NULL)
		return;

	/* Ensure any restored entries are loaded even across idle restarts */
	pgsc_ensure_loaded();

	if (pgsc_shared != NULL)
	{
		skipped = pg_atomic_read_u64(&pgsc_shared->skipped);
		reset_ts = (int64) pg_atomic_read_u64(&pgsc_shared->stats_reset_ts);
	}

	records = (PgscFileRecord *) palloc(sizeof(PgscFileRecord) * capacity);

	dshash_seq_init(&hstat, pgStatLocal.shared_hash, false);
	while ((ps = dshash_seq_next(&hstat)) != NULL)
	{
		PgStatShared_Column *shstat;
		PgscFileRecord *rec;

		if (ps->key.kind != PGSTAT_KIND_COLUMNS || ps->dropped)
			continue;

		if (count >= capacity)
		{
			capacity *= 2;
			records = (PgscFileRecord *)
				repalloc(records, sizeof(PgscFileRecord) * capacity);
		}

		rec = &records[count];
		memset(rec, 0, sizeof(PgscFileRecord));
		rec->dboid = ps->key.dboid;
		rec->objid = ps->key.objid;

		shstat = (PgStatShared_Column *)
			dsa_get_address(pgStatLocal.dsa, ps->body);

		LWLockAcquire(&shstat->header.lock, LW_SHARED);
		rec->stats = shstat->stats;
		LWLockRelease(&shstat->header.lock);

		count++;
	}
	dshash_seq_term(&hstat);

	if (attached_here)
		pgstat_detach_shmem();

	if (count == 0 && skipped == 0 && reset_ts == 0)
	{
		unlink(PGSC_DUMP_FILE);
		pfree(records);
		return;
	}

	file = AllocateFile(PGSC_DUMP_TMPFILE, PG_BINARY_W);
	if (file == NULL)
	{
		ereport(LOG,
				(errcode_for_file_access(),
				 errmsg("pg_stat_columns: could not open temporary stats file \"%s\": %m",
						PGSC_DUMP_TMPFILE)));
		pfree(records);
		return;
	}

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = PGSC_FILE_MAGIC;
	hdr.version = PGSC_FILE_VERSION;
	hdr.stats_size = sizeof(PgStat_ColumnStats);
	hdr.nentries = count;
	hdr.skipped = skipped;
	hdr.stats_reset_ts = reset_ts;

	if (fwrite(&hdr, sizeof(hdr), 1, file) != 1)
		write_ok = false;

	if (write_ok && count > 0 &&
		fwrite(records, sizeof(PgscFileRecord), (size_t) count, file) != (size_t) count)
		write_ok = false;

	if (ferror(file))
		write_ok = false;

	if (FreeFile(file) != 0)
		write_ok = false;

	pfree(records);

	if (!write_ok)
	{
		ereport(LOG,
				(errcode_for_file_access(),
				 errmsg("pg_stat_columns: could not write stats file \"%s\": %m",
						PGSC_DUMP_TMPFILE)));
		unlink(PGSC_DUMP_TMPFILE);
		return;
	}

	(void) durable_rename(PGSC_DUMP_TMPFILE, PGSC_DUMP_FILE, LOG);
}

/*
 * Per-process pgstat initialization callback.
 * Registers the clean-shutdown save hook in checkpointer / standalone mode
 * and triggers one-time load of pg_stat/pg_stat_columns.stat.
 */
static void
pgsc_init_backend_cb(void)
{
	if (MyBackendType == B_CHECKPOINTER ||
		MyBackendType == B_STANDALONE_BACKEND)
	{
		before_shmem_exit(pgsc_shutdown_save, 0);
		pgsc_ensure_loaded();
	}
	else if (MyBackendType == B_BACKEND ||
			 MyBackendType == B_BG_WORKER)
	{
		pgsc_ensure_loaded();
	}
}

/*
 * Commit/abort callback for transactional stats drops.
 * Only bumps reset_epoch (and PG 18's entry_count_dirty/count_gen) on COMMIT
 * so rollbacks leave shared state untouched and pre-commit queries cannot
 * prematurely clear entry_count_dirty while entries are still live.
 */
static void
pgsc_xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_PARALLEL_COMMIT:
			if (pgsc_xact_had_drops)
			{
				pgsc_xact_had_drops = false;
				if (pgsc_shared != NULL)
				{
					pg_atomic_fetch_add_u64(&pgsc_shared->reset_epoch, 1);
#if PG_VERSION_NUM < 190000
					pg_atomic_fetch_add_u64(&pgsc_shared->count_gen, 1);
					pg_atomic_write_u32(&pgsc_shared->entry_count_dirty, 1);
#endif
				}
			}
			break;

		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_ABORT:
			pgsc_xact_had_drops = false;
			break;

		default:
			break;
	}
}

static inline uint32
pgsc_skip_slot_idx(Oid dboid, uint64 objid)
{
	uint64		h = ((uint64) dboid * 2654435761ULL) ^ (objid * 11400714819323198485ULL);

	return (uint32) ((h >> 32) ^ h) & PGSC_SKIP_CACHE_MASK;
}

static inline void
pgsc_skip_cache_clear(void)
{
	if (pgsc_skip_cache_dirty)
	{
		memset(pgsc_skip_cache, 0, sizeof(pgsc_skip_cache));
		pgsc_skip_cache_dirty = false;
	}
}

static inline void
pgsc_skip_cache_store(Oid dboid, uint64 objid)
{
	uint64		epoch = (pgsc_shared != NULL) ?
		pg_atomic_read_u64(&pgsc_shared->reset_epoch) : 0;
	PgscSkipSlot *s;

	if (!pgsc_skip_cache_dirty || epoch != pgsc_skip_cache_epoch)
	{
		pgsc_skip_cache_clear();
		pgsc_skip_cache_epoch = epoch;
	}

	s = &pgsc_skip_cache[pgsc_skip_slot_idx(dboid, objid)];
	s->dboid = dboid;
	s->objid = objid;
	pgsc_skip_cache_dirty = true;
}

/*
 * Register the custom cumulative stats kind, shared state, and xact callback
 * during shared_preload_libraries.
 */
void
pgsc_register_stats_kind(void)
{
	pgstat_register_kind(PGSTAT_KIND_COLUMNS, &pgsc_stats_kind_info);
	RegisterXactCallback(pgsc_xact_callback, NULL);
#if PG_VERSION_NUM >= 190000
	RegisterShmemCallbacks(&pgsc_shmem_callbacks);
#else
	prev_shmem_request_hook = shmem_request_hook;
	shmem_request_hook = pgsc_shmem_request;

	prev_shmem_startup_hook = shmem_startup_hook;
	shmem_startup_hook = pgsc_shmem_startup;
#endif
}

/*
 * Flush backend-local pending column counters into shared memory.
 */
static bool
pgsc_flush_pending_cb(PgStat_EntryRef *sr, bool nowait)
{
	PgStat_ColumnPending *pending = (PgStat_ColumnPending *) sr->pending;
	PgStatShared_Column *shstat = (PgStatShared_Column *) sr->shared_stats;

	if (!pgstat_lock_entry(sr, nowait))
		return false;

	shstat->stats.select_count += pending->select_count;
	shstat->stats.insert_count += pending->insert_count;
	shstat->stats.update_count += pending->update_count;
	shstat->stats.select_rows += pending->select_rows;
	shstat->stats.insert_rows += pending->insert_rows;
	shstat->stats.update_rows += pending->update_rows;

	if (pending->last_select > shstat->stats.last_select)
		shstat->stats.last_select = pending->last_select;
	if (pending->last_insert > shstat->stats.last_insert)
		shstat->stats.last_insert = pending->last_insert;
	if (pending->last_update > shstat->stats.last_update)
		shstat->stats.last_update = pending->last_update;

	pgstat_unlock_entry(sr);
	return true;
}

/*
 * Record column access/modification into the backend-local pending entry.
 */
void
pgsc_record_column_op(Oid dboid, Oid relid, AttrNumber attnum,
					  int64 sel_stmts, int64 ins_stmts, int64 upd_stmts,
					  int64 sel_rows, int64 ins_rows, int64 upd_rows,
					  TimestampTz now)
{
	uint64		objid = pgsc_pack_objid(relid, attnum);
	PgStat_EntryRef *entry_ref;
	PgStat_ColumnPending *pending;
	bool		at_capacity;

	if (!OidIsValid(dboid) || !OidIsValid(relid) || attnum <= 0)
		return;

	if (sel_stmts == 0 && ins_stmts == 0 && upd_stmts == 0 &&
		sel_rows == 0 && ins_rows == 0 && upd_rows == 0)
		return;

	pgsc_ensure_loaded();

	at_capacity = (pgsc_read_entry_count_fast() >= (uint64) pgsc_max);

	if (at_capacity)
	{
		uint64		epoch = (pgsc_shared != NULL) ?
			pg_atomic_read_u64(&pgsc_shared->reset_epoch) : 0;

		if (epoch != pgsc_skip_cache_epoch)
		{
			pgsc_skip_cache_clear();
			pgsc_skip_cache_epoch = epoch;
		}
		else if (pgsc_skip_cache_dirty)
		{
			PgscSkipSlot *s = &pgsc_skip_cache[pgsc_skip_slot_idx(dboid, objid)];

			if (s->dboid == dboid && s->objid == objid)
			{
				if (pgsc_shared != NULL)
					pg_atomic_fetch_add_u64(&pgsc_shared->skipped, 1);
				return;
			}
		}
	}
	else if (pgsc_skip_cache_dirty)
	{
		pgsc_skip_cache_clear();
	}

	/*
	 * Single backend-local hash lookup first: if the entry is already cached
	 * with pending storage allocated, avoid any second lookup.
	 */
	entry_ref = pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS, dboid, objid,
									 false, NULL);
	/*
	 * Parallel workers send their completion ('X') message to the leader
	 * before proc_exit() runs pgstat_shutdown_hook(). Flush worker row deltas
	 * directly into shared memory before ExecutorRun() returns so counts are
	 * immediately visible to the leader as soon as the parallel query ends.
	 */
	if (unlikely(IsParallelWorker()))
	{
		PgStatShared_Column *shstat;

		if (entry_ref == NULL)
		{
#if PG_VERSION_NUM >= 190000
			if (at_capacity ||
				pgstat_get_entry_count(PGSTAT_KIND_COLUMNS) >= (uint64) pgsc_max)
#else
			uint64		cur_count;

			if (pgsc_shared != NULL &&
				pg_atomic_read_u32(&pgsc_shared->entry_count_dirty) != 0)
				cur_count = pgsc_recount_entries();
			else
				cur_count = pgsc_read_entry_count_fast();

			if (cur_count >= (uint64) pgsc_max)
#endif
			{
				pgsc_skip_cache_store(dboid, objid);
				if (pgsc_shared != NULL)
					pg_atomic_fetch_add_u64(&pgsc_shared->skipped, 1);
				return;
			}

#if PG_VERSION_NUM >= 190000
			entry_ref = pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS, dboid,
											 objid, true, NULL);
#else
			{
				bool		created = false;

				entry_ref = pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS, dboid,
												 objid, true, &created);
				if (created && pgsc_shared != NULL)
				{
					pg_atomic_fetch_add_u64(&pgsc_shared->count_gen, 1);
					pg_atomic_fetch_add_u64(&pgsc_shared->entry_count, 1);
				}
			}
#endif
		}

		pgstat_lock_entry(entry_ref, false);
		shstat = (PgStatShared_Column *) entry_ref->shared_stats;
		if (sel_stmts > 0)
		{
			shstat->stats.select_count += sel_stmts;
			if (now > shstat->stats.last_select)
				shstat->stats.last_select = now;
		}
		if (ins_stmts > 0)
		{
			shstat->stats.insert_count += ins_stmts;
			if (now > shstat->stats.last_insert)
				shstat->stats.last_insert = now;
		}
		if (upd_stmts > 0)
		{
			shstat->stats.update_count += upd_stmts;
			if (now > shstat->stats.last_update)
				shstat->stats.last_update = now;
		}
		if (sel_rows > 0)
			shstat->stats.select_rows += sel_rows;
		if (ins_rows > 0)
			shstat->stats.insert_rows += ins_rows;
		if (upd_rows > 0)
			shstat->stats.update_rows += upd_rows;
		pgstat_unlock_entry(entry_ref);
		return;
	}

	if (entry_ref == NULL)
	{
#if PG_VERSION_NUM >= 190000
		/* Enforce pg_stat_columns.max before creating brand-new shared entries */
		if (at_capacity ||
			pgstat_get_entry_count(PGSTAT_KIND_COLUMNS) >= (uint64) pgsc_max)
#else
		uint64		cur_count;

		if (pgsc_shared != NULL &&
			pg_atomic_read_u32(&pgsc_shared->entry_count_dirty) != 0)
			cur_count = pgsc_recount_entries();
		else
			cur_count = pgsc_read_entry_count_fast();

		/* Enforce pg_stat_columns.max before creating brand-new shared entries */
		if (cur_count >= (uint64) pgsc_max)
#endif
		{
			pgsc_skip_cache_store(dboid, objid);
			if (pgsc_shared != NULL)
				pg_atomic_fetch_add_u64(&pgsc_shared->skipped, 1);
			return;
		}

#if PG_VERSION_NUM >= 190000
		entry_ref = pgstat_prep_pending_entry(PGSTAT_KIND_COLUMNS, dboid,
											  objid, NULL);
#else
		{
			bool		created = false;

			entry_ref = pgstat_prep_pending_entry(PGSTAT_KIND_COLUMNS, dboid,
												  objid, &created);
			if (created && pgsc_shared != NULL)
			{
				pg_atomic_fetch_add_u64(&pgsc_shared->count_gen, 1);
				pg_atomic_fetch_add_u64(&pgsc_shared->entry_count, 1);
			}
		}
#endif
	}
	else if (entry_ref->pending == NULL)
	{
#if PG_VERSION_NUM >= 190000
		entry_ref = pgstat_prep_pending_entry(PGSTAT_KIND_COLUMNS, dboid,
											  objid, NULL);
#else
		{
			bool		created = false;

			entry_ref = pgstat_prep_pending_entry(PGSTAT_KIND_COLUMNS, dboid,
												  objid, &created);
			if (created && pgsc_shared != NULL)
			{
				pg_atomic_fetch_add_u64(&pgsc_shared->count_gen, 1);
				pg_atomic_fetch_add_u64(&pgsc_shared->entry_count, 1);
			}
		}
#endif
	}

	pending = (PgStat_ColumnPending *) entry_ref->pending;

	if (sel_stmts > 0)
	{
		pending->select_count += sel_stmts;
		if (now > pending->last_select)
			pending->last_select = now;
	}
	if (ins_stmts > 0)
	{
		pending->insert_count += ins_stmts;
		if (now > pending->last_insert)
			pending->last_insert = now;
	}
	if (upd_stmts > 0)
	{
		pending->update_count += upd_stmts;
		if (now > pending->last_update)
			pending->last_update = now;
	}
	if (sel_rows > 0)
		pending->select_rows += sel_rows;
	if (ins_rows > 0)
		pending->insert_rows += ins_rows;
	if (upd_rows > 0)
		pending->update_rows += upd_rows;
}

/*
 * Queue a transactional drop for a column's stats entry (takes effect on commit).
 */
void
pgsc_drop_column_stat_transactional(Oid dboid, Oid relid, AttrNumber attnum)
{
	uint64		objid = pgsc_pack_objid(relid, attnum);

	if (!OidIsValid(dboid) || !OidIsValid(relid) || attnum <= 0)
		return;

	pgsc_ensure_loaded();

	/* Only enqueue a drop if an entry currently exists */
	if (pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS, dboid, objid,
							 false, NULL) != NULL)
	{
		pgstat_drop_transactional(PGSTAT_KIND_COLUMNS, dboid, objid);
		pgsc_xact_had_drops = true;
	}
}

/*
 * Record that a DROP DATABASE occurred so commit-time epoch/entry_count
 * refresh picks up core's pgstat_drop_database() cleanup.
 */
void
pgsc_note_database_drop(void)
{
	pgsc_xact_had_drops = true;
}

/*
 * Predicate callback for pgstat_drop_matching_entries().
 */
static bool
pgsc_match_drop_cb(PgStatShared_HashEntry *entry, Datum data)
{
	PgscDropFilter *filter = (PgscDropFilter *) DatumGetPointer(data);

	if (entry->key.kind != PGSTAT_KIND_COLUMNS)
		return false;

	if (filter->has_db && entry->key.dboid != filter->dboid)
		return false;

	if (filter->has_rel && pgsc_unpack_relid(entry->key.objid) != filter->relid)
		return false;

	if (filter->has_att && pgsc_unpack_attnum(entry->key.objid) != filter->attnum)
		return false;

	return true;
}

/*
 * Drop matching entries from the shared stats hash table.
 */
void
pgsc_reset_stats(Oid dboid, Oid relid, AttrNumber attnum,
				 bool has_db, bool has_rel, bool has_att)
{
	pgstat_assert_is_up();
	pgsc_ensure_loaded();

	if (has_db && has_rel && has_att)
	{
#if PG_VERSION_NUM >= 190000
		pgstat_drop_entry(PGSTAT_KIND_COLUMNS, dboid,
						  pgsc_pack_objid(relid, attnum), true);
#else
		pgstat_drop_entry(PGSTAT_KIND_COLUMNS, dboid,
						  pgsc_pack_objid(relid, attnum));
#endif
	}
	else
	{
		PgscDropFilter filter;

		filter.has_db = has_db;
		filter.has_rel = has_rel;
		filter.has_att = has_att;
		filter.dboid = dboid;
		filter.relid = relid;
		filter.attnum = attnum;

		pgstat_drop_matching_entries(pgsc_match_drop_cb,
									 PointerGetDatum(&filter));
	}

	if (pgsc_shared != NULL)
	{
		pg_atomic_fetch_add_u64(&pgsc_shared->reset_epoch, 1);

		/* On a full reset, also clear skipped counter and stamp stats_reset */
		if (!has_db && !has_rel && !has_att)
		{
			pg_atomic_write_u64(&pgsc_shared->skipped, 0);
			pg_atomic_write_u64(&pgsc_shared->stats_reset_ts,
								(uint64) GetCurrentTimestamp());
#if PG_VERSION_NUM < 190000
			pg_atomic_fetch_add_u64(&pgsc_shared->count_gen, 1);
			pg_atomic_write_u64(&pgsc_shared->entry_count, 0);
			pg_atomic_write_u32(&pgsc_shared->entry_count_dirty, 0);
#endif
		}
#if PG_VERSION_NUM < 190000
		else
		{
			pg_atomic_fetch_add_u64(&pgsc_shared->count_gen, 1);
			pgsc_recount_entries();
		}
#endif
	}
}

/*
 * Snapshot all matching entries from pgStatLocal.shared_hash into a local array.
 *
 * Copies data out while holding dshash partition / entry locks, then releases
 * all locks before returning so callers can safely emit tuples or query catalogs.
 */
void
pgsc_collect_stats(Oid filter_dboid, bool show_all_dbs,
				   PgStat_ColumnSnapshotEntry **out_entries,
				   int *out_count)
{
	dshash_seq_status hstat;
	PgStatShared_HashEntry *ps;
	int			capacity;
	int			count = 0;
	PgStat_ColumnSnapshotEntry *entries;

	pgstat_assert_is_up();
	pgsc_ensure_loaded();

	/* Pre-size based on tracked entry count to avoid repalloc inside dshash scan */
	capacity = (int) Min(pgsc_read_entry_count_fast() + 16,
						 (uint64) MaxAllocSize / sizeof(PgStat_ColumnSnapshotEntry));
	if (capacity < 16)
		capacity = 16;

	entries = (PgStat_ColumnSnapshotEntry *)
		palloc(sizeof(PgStat_ColumnSnapshotEntry) * capacity);

	dshash_seq_init(&hstat, pgStatLocal.shared_hash, false);
	while ((ps = dshash_seq_next(&hstat)) != NULL)
	{
		PgStatShared_Column *shstat;
		PgStat_ColumnSnapshotEntry *dst;

		if (ps->key.kind != PGSTAT_KIND_COLUMNS)
			continue;

		if (ps->dropped)
			continue;

		if (!show_all_dbs && ps->key.dboid != filter_dboid)
			continue;

		if (count >= capacity)
		{
			capacity *= 2;
			entries = (PgStat_ColumnSnapshotEntry *)
				repalloc(entries, sizeof(PgStat_ColumnSnapshotEntry) * capacity);
		}

		dst = &entries[count];
		dst->dboid = ps->key.dboid;
		dst->relid = pgsc_unpack_relid(ps->key.objid);
		dst->attnum = pgsc_unpack_attnum(ps->key.objid);

		shstat = (PgStatShared_Column *)
			dsa_get_address(pgStatLocal.dsa, ps->body);

		LWLockAcquire(&shstat->header.lock, LW_SHARED);
		dst->stats = shstat->stats;
		LWLockRelease(&shstat->header.lock);

		count++;
	}
	dshash_seq_term(&hstat);

	*out_entries = entries;
	*out_count = count;
}

/*
 * Fast lock-free check used by OAT_DROP to skip work when no column stats
 * exist. Never triggers a shared_hash scan (even on PG 18).
 */
bool
pgsc_has_any_entries_fast(void)
{
	pgsc_ensure_loaded();

#if PG_VERSION_NUM >= 190000
	return pgstat_get_entry_count(PGSTAT_KIND_COLUMNS) > 0;
#else
	if (pgsc_shared == NULL)
		return true;
	return (pg_atomic_read_u64(&pgsc_shared->entry_count) > 0 ||
			pg_atomic_read_u32(&pgsc_shared->entry_count_dirty) != 0);
#endif
}

/*
 * Return the current number of live entries in shared memory.
 */
uint64
pgsc_get_entry_count(void)
{
	pgstat_assert_is_up();
	pgsc_ensure_loaded();

#if PG_VERSION_NUM >= 190000
	return pgstat_get_entry_count(PGSTAT_KIND_COLUMNS);
#else
	return pgsc_recount_entries();
#endif
}

/*
 * Return the cumulative count of skipped column ops due to pg_stat_columns.max.
 */
uint64
pgsc_get_skipped_count(void)
{
	pgsc_ensure_loaded();

	if (pgsc_shared == NULL)
		return 0;
	return pg_atomic_read_u64(&pgsc_shared->skipped);
}

/*
 * Return the timestamp of the last full pg_stat_columns_reset() (or 0 if never).
 */
TimestampTz
pgsc_get_stats_reset(void)
{
	pgsc_ensure_loaded();

	if (pgsc_shared == NULL)
		return 0;
	return (TimestampTz) pg_atomic_read_u64(&pgsc_shared->stats_reset_ts);
}

/*
 * Publish whether the current leader backend is tracking a parallel query so
 * its parallel workers inherit the leader's track = 'top' decision.
 */
uint32
pgsc_set_worker_track(bool track_this)
{
	uint32		prev = 0;

	if (pgsc_shared != NULL &&
		MyProcNumber >= 0 && MyProcNumber < pgsc_shared->num_procs)
	{
		prev = pg_atomic_read_u32(&pgsc_shared->worker_track[MyProcNumber]);
		pg_atomic_write_u32(&pgsc_shared->worker_track[MyProcNumber],
							track_this ? 1 : 0);
	}
	return prev;
}

void
pgsc_restore_worker_track(uint32 prev_val)
{
	if (pgsc_shared != NULL &&
		MyProcNumber >= 0 && MyProcNumber < pgsc_shared->num_procs)
	{
		pg_atomic_write_u32(&pgsc_shared->worker_track[MyProcNumber], prev_val);
	}
}

/*
 * Called by a parallel worker to check whether its parallel leader wants this
 * query tracked.
 */
bool
pgsc_get_leader_worker_track(void)
{
	if (pgsc_shared == NULL)
		return false;

	if (ParallelLeaderProcNumber >= 0 &&
		ParallelLeaderProcNumber < pgsc_shared->num_procs)
		return pg_atomic_read_u32(&pgsc_shared->worker_track[ParallelLeaderProcNumber]) != 0;

	return false;
}
