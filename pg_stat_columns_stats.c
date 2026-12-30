/*-------------------------------------------------------------------------
 *
 * pg_stat_columns_stats.c
 *		Custom Cumulative Statistics (pgstats) backend for pg_stat_columns.
 *
 * Registers PGSTAT_KIND_COLUMNS with PostgreSQL 18+'s shared-memory
 * cumulative statistics system while keeping core's pgstat.stat untouched
 * (so uninstalling the extension can never reset built-in cluster
 * statistics). Clean-restart persistence is always handled via a dedicated
 * pg_stat/pg_stat_columns.stat file.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <unistd.h>

#include "access/parallel.h"
#include "access/sysattr.h"
#include "access/xact.h"
#include "lib/dshash.h"
#include "miscadmin.h"
#include "port/atomics.h"
#include "port/pg_bitutils.h"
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
 * Backend-local direct-mapped coalescing cache keyed by (dboid, relid, op,
 * column bitmap). Repeated queries touching the same columns coalesce in O(1)
 * without touching pgStatEntryRefHash, pgstat atomics, or per-column loops.
 *
 * Flushed into pgstats shared memory via PgStat_KindInfo.flush_static_cb
 * (triggered by pgstat_report_fixed = true during pgstat_report_stat(),
 * pg_stat_force_next_flush(), and backend exit), on hash-bucket eviction,
 * and before transactional DROP handling.
 *
 * Invariant: pgsc_local_cache[idx].nwords != 0 iff idx appears exactly once
 * in pgsc_dirty_list[0 .. pgsc_dirty_count - 1].
 */
#define PGSC_LOCAL_WORDS		4	/* 256 bits on 64-bit (attnums up to ~248) */
#define PGSC_LOCAL_CACHE_SIZE	256
#define PGSC_LOCAL_CACHE_MASK	(PGSC_LOCAL_CACHE_SIZE - 1)
#define PGSC_WHOLE_ROW_BIT		(InvalidAttrNumber - FirstLowInvalidHeapAttributeNumber)
#define PGSC_WHOLE_ROW_MASK		(((bitmapword) 1) << PGSC_WHOLE_ROW_BIT)
#define PGSC_FIRST_USER_BIT		(1 - FirstLowInvalidHeapAttributeNumber)
#define PGSC_USER_WORD0_MASK	(~((((bitmapword) 1) << PGSC_FIRST_USER_BIT) - 1))

StaticAssertDecl(PGSC_FIRST_USER_BIT > 0 && PGSC_FIRST_USER_BIT < BITS_PER_BITMAPWORD,
				 "user column start bit must fit in bitmapword 0");
StaticAssertDecl(PGSC_LOCAL_CACHE_SIZE <= 256,
				 "pgsc_dirty_list stores uint8 slot indices");

typedef struct PgscLocalSlot
{
	Oid			dboid;
	Oid			relid;
	uint8		op;				/* PgscSingleOp */
	uint8		nwords;			/* 1..PGSC_LOCAL_WORDS (0 = empty) */
	uint16		pad;
	bitmapword	words[PGSC_LOCAL_WORDS];
	int64		stmts;
	int64		rows;
	TimestampTz last_ts;
} PgscLocalSlot;

static PgscLocalSlot pgsc_local_cache[PGSC_LOCAL_CACHE_SIZE];
static uint8 pgsc_dirty_list[PGSC_LOCAL_CACHE_SIZE];
static int	pgsc_dirty_count = 0;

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
static bool pgsc_flush_static_cb(bool nowait);
static bool pgsc_flush_local_cache(bool nowait);
static void pgsc_discard_local_matching(Oid dboid, Oid relid, AttrNumber attnum,
										bool has_db, bool has_rel, bool has_att);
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
	/*
	 * Use pending_size = 0 with flush_static_cb so per-backend stats coalesce
	 * in pgsc_local_cache instead of allocating per-column PgStat_EntryRef
	 * pending structs or probing pgStatEntryRefHash on every query.
	 */
	.pending_size = 0,
	.init_backend_cb = pgsc_init_backend_cb,
	.flush_static_cb = pgsc_flush_static_cb,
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
					PgStat_HashKey key;
					PgStatShared_HashEntry *shhashent;
					bool		found = false;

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

					/*
					 * Populate shared_hash directly via pgstat_init_entry()
					 * (matching core's pgstat_read_statsfile) so checkpointer
					 * does not pin local PgStat_EntryRef handles that delay
					 * entry reclamation after subsequent resets or drops.
					 */
					memset(&key, 0, sizeof(key));
					key.kind = PGSTAT_KIND_COLUMNS;
					key.dboid = rec.dboid;
					key.objid = rec.objid;

					shhashent = dshash_find_or_insert(pgStatLocal.shared_hash,
													  &key, &found);
					if (!found)
					{
						PgStatShared_Column *shstat = (PgStatShared_Column *)
							pgstat_init_entry(PGSTAT_KIND_COLUMNS, shhashent);

						shstat->stats = rec.stats;
						loaded++;
					}
					dshash_release_lock(pgStatLocal.shared_hash, shhashent);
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

static inline bool
pgsc_stats_is_zero(const PgStat_ColumnStats *st)
{
	return (st->select_count == 0 &&
			st->insert_count == 0 &&
			st->update_count == 0 &&
			st->select_rows == 0 &&
			st->insert_rows == 0 &&
			st->update_rows == 0);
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

	/* Flush any remaining backend-local buffered entries (e.g. standalone mode) */
	if (pgsc_dirty_count > 0)
		(void) pgsc_flush_local_cache(false);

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

		if (pgsc_stats_is_zero(&rec->stats))
			continue;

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

static inline uint32
pgsc_local_hash(Oid dboid, Oid relid, uint8 op, bitmapword w0, uint8 nwords)
{
	uint64		h = ((uint64) relid * 2654435761ULL) ^
		((uint64) dboid * 40503ULL) ^
		((uint64) op * 11400714819323198485ULL) ^
		((uint64) w0 * 14029467366897019727ULL) ^
		(uint64) nwords;

	return (uint32) ((h >> 32) ^ h) & PGSC_LOCAL_CACHE_MASK;
}

/*
 * Prepare shared/local state once per flush batch: ensure startup stats load
 * has completed, read capacity status, and keep the local skip cache
 * synchronized with reset_epoch.
 */
static inline void
pgsc_prepare_record_batch(bool *at_capacity)
{
	pgsc_ensure_loaded();

	*at_capacity = (pgsc_read_entry_count_fast() >= (uint64) pgsc_max);

	if (*at_capacity)
	{
		uint64		epoch = (pgsc_shared != NULL) ?
			pg_atomic_read_u64(&pgsc_shared->reset_epoch) : 0;

		if (epoch != pgsc_skip_cache_epoch)
		{
			pgsc_skip_cache_clear();
			pgsc_skip_cache_epoch = epoch;
		}
	}
	else if (pgsc_skip_cache_dirty)
	{
		pgsc_skip_cache_clear();
	}
}

/*
 * Resolve (or create, subject to pg_stat_columns.max) the PgStat_EntryRef for
 * a single column key, assuming pgsc_prepare_record_batch() has already run.
 * When skipped due to capacity, adds skip_inc to pgsc_shared->skipped.
 */
static inline PgStat_EntryRef *
pgsc_get_or_create_entry_ref(Oid dboid, uint64 objid,
							 bool *at_capacity, uint64 skip_inc)
{
	PgStat_EntryRef *entry_ref;

	if (unlikely(*at_capacity && pgsc_skip_cache_dirty))
	{
		PgscSkipSlot *s = &pgsc_skip_cache[pgsc_skip_slot_idx(dboid, objid)];

		if (s->dboid == dboid && s->objid == objid)
		{
			if (pgsc_shared != NULL)
				pg_atomic_fetch_add_u64(&pgsc_shared->skipped, skip_inc);
			return NULL;
		}
	}

	entry_ref = pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS, dboid, objid,
									 false, NULL);
	if (unlikely(entry_ref == NULL))
	{
#if PG_VERSION_NUM >= 190000
		if (*at_capacity ||
			pgstat_get_entry_count(PGSTAT_KIND_COLUMNS) >= (uint64) pgsc_max)
#else
		uint64		cur_count = pgsc_read_entry_count_fast();

		/*
		 * Only pay for a full shared_hash recount when entry_count appears
		 * to have reached pgsc_max and drops may have freed space. While
		 * entry_count < pgsc_max, entry_count_dirty (only set by drops)
		 * guarantees the true live count is strictly <= entry_count < max.
		 */
		if (cur_count >= (uint64) pgsc_max &&
			pgsc_shared != NULL &&
			pg_atomic_read_u32(&pgsc_shared->entry_count_dirty) != 0)
			cur_count = pgsc_recount_entries();

		if (cur_count >= (uint64) pgsc_max)
#endif
		{
			*at_capacity = true;
			pgsc_skip_cache_store(dboid, objid);
			if (pgsc_shared != NULL)
				pg_atomic_fetch_add_u64(&pgsc_shared->skipped, skip_inc);
			return NULL;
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

		if (pgsc_read_entry_count_fast() >= (uint64) pgsc_max)
			*at_capacity = true;
	}

	return entry_ref;
}

static inline bool
pgsc_merge_single_op_shared(PgStat_EntryRef *entry_ref, bool nowait,
							uint8 op, int64 stmts, int64 rows,
							TimestampTz last_ts)
{
	PgStatShared_Column *shstat;

	if (!pgstat_lock_entry(entry_ref, nowait))
		return false;

	shstat = (PgStatShared_Column *) entry_ref->shared_stats;
	if (op == PGSC_OP_SELECT)
	{
		if (stmts > 0)
		{
			shstat->stats.select_count += stmts;
			if (last_ts > shstat->stats.last_select)
				shstat->stats.last_select = last_ts;
		}
		if (rows > 0)
			shstat->stats.select_rows += rows;
	}
	else if (op == PGSC_OP_INSERT)
	{
		if (stmts > 0)
		{
			shstat->stats.insert_count += stmts;
			if (last_ts > shstat->stats.last_insert)
				shstat->stats.last_insert = last_ts;
		}
		if (rows > 0)
			shstat->stats.insert_rows += rows;
	}
	else
	{
		if (stmts > 0)
		{
			shstat->stats.update_count += stmts;
			if (last_ts > shstat->stats.last_update)
				shstat->stats.last_update = last_ts;
		}
		if (rows > 0)
			shstat->stats.update_rows += rows;
	}

	pgstat_unlock_entry(entry_ref);
	return true;
}

/*
 * Flush one PgscLocalSlot into shared memory using strictly create = false.
 * Because pgsc_local_record_miss() already created the shared entries while
 * the calling transaction held a lock on the table, a missing or dropped
 * entry means the table, column, or stats entry was dropped/reset since the
 * query ran and must be discarded rather than resurrected.
 *
 * Returns true if any column could not be locked under nowait = true and
 * remains in slot->words[].
 */
static bool
pgsc_flush_local_slot(PgscLocalSlot *slot, bool nowait)
{
	uint64		rel_prefix = ((uint64) slot->relid) << 16;
	int			nw = slot->nwords;

	for (int w = 0; w < nw; w++)
	{
		bitmapword	cw = slot->words[w];
		int			base;

		if (cw == 0)
			continue;

		base = w * BITS_PER_BITMAPWORD + FirstLowInvalidHeapAttributeNumber;

		while (cw != 0)
		{
			int			bitpos = bmw_rightmost_one_pos(cw);
			bitmapword	mask = ((bitmapword) 1) << bitpos;
			AttrNumber	attnum = (AttrNumber) (base + bitpos);

			cw &= cw - 1;

			if (likely(attnum > 0))
			{
				uint64		objid = rel_prefix | ((uint64) (uint16) attnum);
				PgStat_EntryRef *entry_ref;

				entry_ref = pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS,
												 slot->dboid, objid,
												 false, NULL);
				if (entry_ref != NULL &&
					!entry_ref->shared_entry->dropped &&
					!pgsc_merge_single_op_shared(entry_ref, nowait,
												 slot->op, slot->stmts,
												 slot->rows, slot->last_ts))
				{
					/* Contended under nowait: leave bit set for retry */
					continue;
				}
			}

			slot->words[w] &= ~mask;
		}
	}

	while (slot->nwords > 0 && slot->words[slot->nwords - 1] == 0)
		slot->nwords--;

	return (slot->nwords > 0);
}

/*
 * Flush all dirty slots in FIFO insertion order. Returns true if any column
 * could not be flushed due to nowait lock contention.
 */
static bool
pgsc_flush_local_cache(bool nowait)
{
	bool		any_remaining = false;
	int			out = 0;

	if (pgsc_dirty_count == 0)
		return false;

	if (pgStatLocal.shared_hash == NULL)
		return true;

	pgsc_ensure_loaded();

	for (int i = 0; i < pgsc_dirty_count; i++)
	{
		uint8		idx = pgsc_dirty_list[i];
		PgscLocalSlot *slot = &pgsc_local_cache[idx];

		if (slot->nwords == 0)
			continue;

		if (pgsc_flush_local_slot(slot, nowait))
		{
			pgsc_dirty_list[out++] = idx;
			any_remaining = true;
		}
	}

	pgsc_dirty_count = out;
	return any_remaining;
}

/*
 * PgStat_KindInfo.flush_static_cb callback invoked by pgstat_report_stat()
 * (periodic ~500 ms flush, pg_stat_force_next_flush(), and backend exit)
 * whenever pgstat_report_fixed is set.
 *
 * Returns true if some stats could not be flushed (e.g. lock contention).
 */
static bool
pgsc_flush_static_cb(bool nowait)
{
	if (pgsc_dirty_count == 0)
		return false;

	return pgsc_flush_local_cache(nowait);
}

/*
 * Discard locally buffered entries matching a pg_stat_columns_reset() filter.
 */
static void
pgsc_discard_local_matching(Oid dboid, Oid relid, AttrNumber attnum,
							bool has_db, bool has_rel, bool has_att)
{
	int			out = 0;

	if (pgsc_dirty_count == 0)
		return;

	if (!has_db && !has_rel && !has_att)
	{
		for (int i = 0; i < pgsc_dirty_count; i++)
			pgsc_local_cache[pgsc_dirty_list[i]].nwords = 0;
		pgsc_dirty_count = 0;
		return;
	}

	for (int i = 0; i < pgsc_dirty_count; i++)
	{
		uint8		idx = pgsc_dirty_list[i];
		PgscLocalSlot *slot = &pgsc_local_cache[idx];

		if (slot->nwords == 0)
			continue;

		if ((!has_db || slot->dboid == dboid) &&
			(!has_rel || slot->relid == relid))
		{
			if (!has_att)
			{
				slot->nwords = 0;
				continue;
			}

			if (attnum > 0)
			{
				int			bit = attnum - FirstLowInvalidHeapAttributeNumber;
				int			w = bit / BITS_PER_BITMAPWORD;

				if (w >= 0 && w < slot->nwords)
				{
					slot->words[w] &= ~(((bitmapword) 1) << (bit % BITS_PER_BITMAPWORD));
					while (slot->nwords > 0 && slot->words[slot->nwords - 1] == 0)
						slot->nwords--;
				}
			}

			if (slot->nwords == 0)
				continue;
		}

		pgsc_dirty_list[out++] = idx;
	}

	pgsc_dirty_count = out;
}

static void
pgsc_dirty_list_remove(uint8 idx)
{
	for (int i = 0; i < pgsc_dirty_count; i++)
	{
		if (pgsc_dirty_list[i] == idx)
		{
			pgsc_dirty_list[i] = pgsc_dirty_list[--pgsc_dirty_count];
			return;
		}
	}
}

/*
 * Cold path for pgsc_local_record(): flush an evicted bucket (if occupied),
 * ensure shared pgstats entries exist while the calling transaction still
 * holds table locks (preventing dropped tables/columns from resurrecting on
 * delayed flush), and install a new coalesced slot.
 */
static pg_noinline void
pgsc_local_record_miss(PgscLocalSlot *slot, uint32 idx,
					   Oid dboid, Oid relid, uint8 op,
					   bitmapword w0, const bitmapword *rest, int nw,
					   int64 stmts, int64 rows, TimestampTz now)
{
	bool		was_in_dirty_list = (slot->nwords != 0);
	bool		at_capacity;
	uint64		rel_prefix = ((uint64) relid) << 16;
	uint64		skip_inc = (stmts > 0) ? (uint64) stmts : 1;
	bitmapword	created[PGSC_LOCAL_WORDS];
	int			created_nw = 0;

	if (was_in_dirty_list)
	{
		/* Evict colliding slot into shared memory before reusing bucket */
		if (pgStatLocal.shared_hash != NULL)
			(void) pgsc_flush_local_slot(slot, false);
		else
			slot->nwords = 0;
	}

	if (pgStatLocal.shared_hash == NULL)
	{
		if (was_in_dirty_list)
			pgsc_dirty_list_remove((uint8) idx);
		return;
	}

	memset(created, 0, sizeof(created));
	pgsc_prepare_record_batch(&at_capacity);

	for (int w = 0; w < nw; w++)
	{
		bitmapword	cw = (w == 0) ? w0 : rest[w - 1];
		int			base;

		if (cw == 0)
			continue;

		base = w * BITS_PER_BITMAPWORD + FirstLowInvalidHeapAttributeNumber;

		while (cw != 0)
		{
			int			bitpos = bmw_rightmost_one_pos(cw);
			bitmapword	mask = ((bitmapword) 1) << bitpos;
			AttrNumber	attnum = (AttrNumber) (base + bitpos);

			cw &= cw - 1;

			if (likely(attnum > 0))
			{
				uint64		objid = rel_prefix | ((uint64) (uint16) attnum);

				if (pgsc_get_or_create_entry_ref(dboid, objid,
												 &at_capacity, skip_inc) != NULL)
				{
					created[w] |= mask;
					if (w + 1 > created_nw)
						created_nw = w + 1;
				}
			}
		}
	}

	if (created_nw == 0)
	{
		/* All columns skipped due to pg_stat_columns.max; keep bucket empty */
		slot->nwords = 0;
		if (was_in_dirty_list)
			pgsc_dirty_list_remove((uint8) idx);
		return;
	}

	if (!was_in_dirty_list)
		pgsc_dirty_list[pgsc_dirty_count++] = (uint8) idx;

	slot->dboid = dboid;
	slot->relid = relid;
	slot->op = op;
	slot->nwords = (uint8) created_nw;
	for (int i = 0; i < PGSC_LOCAL_WORDS; i++)
		slot->words[i] = created[i];
	slot->stmts = stmts;
	slot->rows = rows;
	slot->last_ts = (stmts > 0) ? now : 0;

	pgstat_report_fixed = true;
}

/*
 * O(1) hot path: coalesce a single-operation user-column bitmap into
 * pgsc_local_cache without touching pgStatEntryRefHash or shared atomics.
 */
static inline void
pgsc_local_record(Oid dboid, Oid relid, uint8 op,
				  bitmapword w0, const bitmapword *rest, int nw,
				  int64 stmts, int64 rows, TimestampTz now)
{
	uint32		idx = pgsc_local_hash(dboid, relid, op, w0, (uint8) nw);
	PgscLocalSlot *slot = &pgsc_local_cache[idx];

	if (likely(slot->nwords == (uint8) nw &&
			   slot->relid == relid &&
			   slot->dboid == dboid &&
			   slot->op == op &&
			   slot->words[0] == w0))
	{
		if (unlikely(nw > 1))
		{
			for (int i = 1; i < nw; i++)
			{
				if (slot->words[i] != rest[i - 1])
				{
					pgsc_local_record_miss(slot, idx, dboid, relid, op,
										   w0, rest, nw, stmts, rows, now);
					return;
				}
			}
		}

		slot->stmts += stmts;
		slot->rows += rows;
		if (stmts > 0 && now > slot->last_ts)
			slot->last_ts = now;
		return;
	}

	pgsc_local_record_miss(slot, idx, dboid, relid, op,
						   w0, rest, nw, stmts, rows, now);
}

/*
 * Direct shared-memory fallback for parallel workers (which send 'X' to the
 * leader before proc_exit() runs pgstat_shutdown_hook()) and very wide tables
 * exceeding PGSC_LOCAL_WORDS bitmap words.
 */
static pg_noinline void
pgsc_flush_words_direct(Oid dboid, Oid relid,
						const bitmapword *words, int nw,
						uint8 op, int64 stmts, int64 rows,
						TimestampTz now, bool is_worker)
{
	bool		at_capacity;
	uint64		rel_prefix = ((uint64) relid) << 16;
	int64		eff_stmts = is_worker ? 0 : stmts;
	TimestampTz eff_ts = (eff_stmts > 0) ? now : 0;
	uint64		skip_inc = (eff_stmts > 0) ? (uint64) eff_stmts : 1;

	if (eff_stmts == 0 && rows <= 0)
		return;

	pgsc_prepare_record_batch(&at_capacity);

	for (int w = 0; w < nw; w++)
	{
		bitmapword	cw = words[w];
		int			base;

		if (cw == 0)
			continue;

		base = w * BITS_PER_BITMAPWORD + FirstLowInvalidHeapAttributeNumber;

		while (cw != 0)
		{
			int			bitpos = bmw_rightmost_one_pos(cw);
			AttrNumber	attnum = (AttrNumber) (base + bitpos);

			cw &= cw - 1;

			if (likely(attnum > 0))
			{
				uint64		objid = rel_prefix | ((uint64) (uint16) attnum);
				PgStat_EntryRef *entry_ref;

				entry_ref = pgsc_get_or_create_entry_ref(dboid, objid,
														 &at_capacity, skip_inc);
				if (entry_ref != NULL)
					(void) pgsc_merge_single_op_shared(entry_ref, false,
													   op, eff_stmts, rows,
													   eff_ts);
			}
		}
	}
}

static inline void
pgsc_record_one_attnum(Oid dboid, Oid relid, AttrNumber attnum,
					   uint8 op, int64 stmts, int64 rows,
					   TimestampTz now, bool is_worker)
{
	int			bit = attnum - FirstLowInvalidHeapAttributeNumber;
	int			w = bit / BITS_PER_BITMAPWORD;

	if (stmts == 0 && rows <= 0)
		return;

	if (likely(!is_worker && w < PGSC_LOCAL_WORDS))
	{
		bitmapword	words[PGSC_LOCAL_WORDS];

		memset(words, 0, sizeof(bitmapword) * (w + 1));
		words[w] = ((bitmapword) 1) << (bit % BITS_PER_BITMAPWORD);
		pgsc_local_record(dboid, relid, op, words[0], words + 1, w + 1,
						  stmts, rows, now);
	}
	else
	{
		bool		at_capacity;
		int64		eff_stmts = is_worker ? 0 : stmts;
		TimestampTz eff_ts = (eff_stmts > 0) ? now : 0;
		uint64		skip_inc = (eff_stmts > 0) ? (uint64) eff_stmts : 1;
		PgStat_EntryRef *entry_ref;

		if (eff_stmts == 0 && rows <= 0)
			return;

		pgsc_prepare_record_batch(&at_capacity);
		entry_ref = pgsc_get_or_create_entry_ref(dboid,
												 pgsc_pack_objid(relid, attnum),
												 &at_capacity, skip_inc);
		if (entry_ref != NULL)
			(void) pgsc_merge_single_op_shared(entry_ref, false,
											   op, eff_stmts, rows, eff_ts);
	}
}

/*
 * Record a single column access/modification (used by COPY, whole-row
 * expansion, and insert defaults).
 */
void
pgsc_record_column_op(Oid dboid, Oid relid, AttrNumber attnum,
					  int64 sel_stmts, int64 ins_stmts, int64 upd_stmts,
					  int64 sel_rows, int64 ins_rows, int64 upd_rows,
					  TimestampTz now)
{
	bool		is_worker;

	if (!OidIsValid(dboid) || !OidIsValid(relid) || attnum <= 0)
		return;

	if (sel_stmts == 0 && ins_stmts == 0 && upd_stmts == 0 &&
		sel_rows <= 0 && ins_rows <= 0 && upd_rows <= 0)
		return;

	is_worker = IsParallelWorker();

	if (sel_stmts > 0 || sel_rows > 0)
		pgsc_record_one_attnum(dboid, relid, attnum, PGSC_OP_SELECT,
							   sel_stmts, sel_rows, now, is_worker);
	if (ins_stmts > 0 || ins_rows > 0)
		pgsc_record_one_attnum(dboid, relid, attnum, PGSC_OP_INSERT,
							   ins_stmts, ins_rows, now, is_worker);
	if (upd_stmts > 0 || upd_rows > 0)
		pgsc_record_one_attnum(dboid, relid, attnum, PGSC_OP_UPDATE,
							   upd_stmts, upd_rows, now, is_worker);
}

/*
 * Record all columns in a single-operation Bitmapset (pure SELECT, pure
 * INSERT, or pure UPDATE). Coalesces in O(1) in pgsc_local_cache on regular
 * backends for tables with up to PGSC_LOCAL_WORDS bitmap words.
 *
 * Returns true if InvalidAttrNumber (whole-row reference) was present.
 */
bool
pgsc_record_single_op_bms(Oid dboid, Oid relid,
						  const Bitmapset *cols,
						  PgscSingleOp op,
						  int64 stmts, int64 rows,
						  TimestampTz now)
{
	int			nw;
	bitmapword	raw_w0;
	bool		whole_row;
	bool		is_worker;

	if (unlikely(cols == NULL || !OidIsValid(dboid) || !OidIsValid(relid)))
		return false;

	nw = cols->nwords;
	if (unlikely(nw <= 0 || (stmts == 0 && rows <= 0)))
		return false;

	raw_w0 = cols->words[0];
	whole_row = ((raw_w0 & PGSC_WHOLE_ROW_MASK) != 0);
	is_worker = IsParallelWorker();

	if (likely(!is_worker && nw <= PGSC_LOCAL_WORDS))
	{
		bitmapword	w0 = raw_w0 & PGSC_USER_WORD0_MASK;

		if (nw > 1 || w0 != 0)
			pgsc_local_record(dboid, relid, (uint8) op,
							  w0, cols->words + 1, nw,
							  stmts, rows, now);
		return whole_row;
	}

	pgsc_flush_words_direct(dboid, relid, cols->words, nw,
							(uint8) op, stmts, rows, now, is_worker);
	return whole_row;
}

/*
 * Record columns across up to three operation Bitmapsets (e.g. UPDATE ...
 * WHERE, INSERT ... ON CONFLICT, MERGE) without bms_union() / bms_free().
 */
void
pgsc_record_multi_op_bms(Oid dboid, Oid relid,
						 const Bitmapset *sel_cols,
						 const Bitmapset *ins_cols,
						 const Bitmapset *upd_cols,
						 int64 stmt_inc,
						 int64 sel_rows, int64 ins_rows, int64 upd_rows,
						 TimestampTz now,
						 bool *wr_sel, bool *wr_ins, bool *wr_upd)
{
	*wr_sel = false;
	*wr_ins = false;
	*wr_upd = false;

	if (unlikely(!OidIsValid(dboid) || !OidIsValid(relid)))
		return;

	if (sel_cols != NULL && (stmt_inc > 0 || sel_rows > 0))
		*wr_sel = pgsc_record_single_op_bms(dboid, relid, sel_cols,
											PGSC_OP_SELECT,
											stmt_inc, sel_rows, now);
	if (ins_cols != NULL && (stmt_inc > 0 || ins_rows > 0))
		*wr_ins = pgsc_record_single_op_bms(dboid, relid, ins_cols,
											PGSC_OP_INSERT,
											stmt_inc, ins_rows, now);
	if (upd_cols != NULL && (stmt_inc > 0 || upd_rows > 0))
		*wr_upd = pgsc_record_single_op_bms(dboid, relid, upd_cols,
											PGSC_OP_UPDATE,
											stmt_inc, upd_rows, now);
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

	/*
	 * Push any locally buffered stats to shared memory before probing for an
	 * existing entry so pgstat_drop_transactional() drops on COMMIT and
	 * preserves on ROLLBACK even when the column has not yet flushed.
	 */
	if (pgsc_dirty_count > 0)
		(void) pgsc_flush_local_cache(false);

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

	/* Discard matching buffered local entries so they cannot resurrect later */
	pgsc_discard_local_matching(dboid, relid, attnum, has_db, has_rel, has_att);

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

		if (pgsc_stats_is_zero(&dst->stats))
			continue;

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
	if (pgsc_dirty_count > 0)
		return true;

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
