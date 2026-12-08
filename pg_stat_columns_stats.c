/*-------------------------------------------------------------------------
 *
 * pg_stat_columns_stats.c
 *		Custom Cumulative Statistics (pgstats) backend for pg_stat_columns.
 *
 * Registers PGSTAT_KIND_COLUMNS with PostgreSQL 19's shared-memory
 * cumulative statistics system, handles local pending accumulation,
 * flushing, resets, transactional drops, and lock-safe dshash scanning.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "lib/dshash.h"
#include "storage/lwlock.h"
#include "utils/dsa.h"
#include "utils/memutils.h"
#include "utils/timestamp.h"

#include "pg_stat_columns.h"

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

static bool pgsc_flush_pending_cb(PgStat_EntryRef *sr, bool nowait);
static void pgsc_reset_timestamp_cb(PgStatShared_Common *header, TimestampTz ts);
static bool pgsc_match_drop_cb(PgStatShared_HashEntry *entry, Datum data);

static const PgStat_KindInfo pgsc_stats_kind_info = {
	.name = "pg_stat_columns",
	.fixed_amount = false,
	.accessed_across_databases = true,
	.write_to_file = true,
	.track_entry_count = true,
	.shared_size = sizeof(PgStatShared_Column),
	.shared_data_off = offsetof(PgStatShared_Column, stats),
	.shared_data_len = sizeof(((PgStatShared_Column *) 0)->stats),
	.pending_size = sizeof(PgStat_ColumnPending),
	.flush_pending_cb = pgsc_flush_pending_cb,
	.reset_timestamp_cb = pgsc_reset_timestamp_cb,
};

/*
 * Register the custom cumulative stats kind during shared_preload_libraries.
 */
void
pgsc_register_stats_kind(void)
{
	pgstat_register_kind(PGSTAT_KIND_COLUMNS, &pgsc_stats_kind_info);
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
 * Update reset timestamp when an entry is reset in place.
 */
static void
pgsc_reset_timestamp_cb(PgStatShared_Common *header, TimestampTz ts)
{
	((PgStatShared_Column *) header)->stats.stat_reset_timestamp = ts;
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

	if (!OidIsValid(dboid) || !OidIsValid(relid) || attnum <= 0)
		return;

	if (sel_stmts == 0 && ins_stmts == 0 && upd_stmts == 0 &&
		sel_rows == 0 && ins_rows == 0 && upd_rows == 0)
		return;

	/*
	 * Single backend-local hash lookup first: if the entry is already cached
	 * with pending storage allocated, avoid any second lookup.
	 */
	entry_ref = pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS, dboid, objid,
									 false, NULL);
	if (entry_ref == NULL)
	{
		/* Enforce pg_stat_columns.max before creating brand-new shared entries */
		if (pgstat_get_entry_count(PGSTAT_KIND_COLUMNS) >= (uint64) pgsc_max)
			return;

		entry_ref = pgstat_prep_pending_entry(PGSTAT_KIND_COLUMNS, dboid,
											  objid, NULL);
	}
	else if (entry_ref->pending == NULL)
	{
		entry_ref = pgstat_prep_pending_entry(PGSTAT_KIND_COLUMNS, dboid,
											  objid, NULL);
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

	/* Only enqueue a drop if an entry currently exists */
	if (pgstat_get_entry_ref(PGSTAT_KIND_COLUMNS, dboid, objid,
							 false, NULL) != NULL)
		pgstat_drop_transactional(PGSTAT_KIND_COLUMNS, dboid, objid);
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

	if (has_db && has_rel && has_att)
	{
		pgstat_drop_entry(PGSTAT_KIND_COLUMNS, dboid,
						  pgsc_pack_objid(relid, attnum), true);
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

	/* Pre-size based on tracked entry count to avoid repalloc inside dshash scan */
	capacity = (int) Min(pgstat_get_entry_count(PGSTAT_KIND_COLUMNS) + 16,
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
 * Return the current number of live entries in shared memory.
 */
uint64
pgsc_get_entry_count(void)
{
	pgstat_assert_is_up();
	return pgstat_get_entry_count(PGSTAT_KIND_COLUMNS);
}
