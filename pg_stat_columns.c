/*-------------------------------------------------------------------------
 *
 * pg_stat_columns.c
 *		Track per-column SELECT, INSERT, and UPDATE statement counts and
 *		actual selected/inserted/updated row counts for user tables using
 *		PostgreSQL 19's Custom Cumulative Statistics API.
 *
 * Hot-path design (modeled on pganalyze/pg_stat_plans):
 *   - Single ExecutorRun_hook records statement counts, timestamps, and
 *     per-table row deltas in one pass (no ExecutorEnd_hook work).
 *   - Reads rte->relkind and estate->es_relations[] directly (zero syscache
 *     lookups, zero extra relation_open/LockAcquire, zero RelationGetIndexList
 *     copies when rel->rd_indexvalid is set).
 *   - Zero-allocation single-bitmap fast paths for pure SELECT / INSERT / UPDATE.
 *   - object_access_hook transactionally drops stats on DROP COLUMN / DROP TABLE.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/relation.h"
#include "access/sysattr.h"
#include "access/transam.h"
#include "catalog/pg_authid_d.h"
#include "catalog/pg_class_d.h"
#include "catalog/objectaccess.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/bitmapset.h"
#include "nodes/parsenodes.h"
#include "nodes/plannodes.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/timestamp.h"
#include "utils/tuplestore.h"

#include "pg_stat_columns.h"

PG_MODULE_MAGIC_EXT(
					.name = "pg_stat_columns",
					.version = PGSC_VERSION
);

/* GUCs */
int			pgsc_max = 10000;
int			pgsc_track = PGSC_TRACK_TOP;
bool		pgsc_track_catalogs = false;
bool		pgsc_track_timestamps = true;
bool		pgsc_track_defaults = true;

static const struct config_enum_entry track_options[] = {
	{"none", PGSC_TRACK_NONE, false},
	{"top", PGSC_TRACK_TOP, false},
	{"all", PGSC_TRACK_ALL, false},
	{NULL, 0, false}
};

/*
 * Per-relation tuple counter snapshot taken across a single ExecutorRun call.
 * Inline arrays keep common queries (<= 8 tables, <= 8 indexes/table) free
 * of any heap allocations.
 */
#define PGSC_INLINE_RELS 8
#define PGSC_INLINE_IDXS 8

typedef struct PgscRelSnapshot
{
	Oid			relid;
	Relation	rel;			/* borrowed from estate->es_relations (may be NULL) */
	bool		is_partitioned;
	bool		idx_overflow;	/* true if table has > PGSC_INLINE_IDXS indexes */
	int			nidxs;
	Oid			idxoids[PGSC_INLINE_IDXS];
	int64		sel_before;		/* heap returned + heap fetched + idx fetched */
	int64		idx_ret_before; /* sum of index tuples_returned (for IOS) */
	int64		ins_before;
	int64		upd_before;
	int64		child_sel;
	int64		child_idx_ret;
	int64		child_ins;
	int64		child_upd;
} PgscRelSnapshot;

/* Per-RTEPermissionInfo entry bound directly to its PgscRelSnapshot index */
typedef struct PgscPermBind
{
	const RTEPermissionInfo *perminfo;
	int			slot_idx;
} PgscPermBind;

typedef struct PgscRunFrame
{
	struct PgscRunFrame *prev;
	int			nrels;
	int			maxrels;
	PgscRelSnapshot inline_rels[PGSC_INLINE_RELS];
	PgscRelSnapshot *rels;
	int			nbinds;
	int			maxbinds;
	PgscPermBind inline_binds[PGSC_INLINE_RELS];
	PgscPermBind *binds;
} PgscRunFrame;

/* Saved hook values */
static ExecutorRun_hook_type prev_ExecutorRun = NULL;
static object_access_hook_type prev_object_access_hook = NULL;

/* Current executor nesting depth and active row-delta stack */
static int	nesting_level = 0;
static PgscRunFrame *active_run_frame = NULL;

/* Module initialization guard */
static bool pgsc_stats_registered = false;

/* Hook implementations */
static void pgsc_ExecutorRun(QueryDesc *queryDesc,
							 ScanDirection direction,
							 uint64 count);
static void pgsc_object_access(ObjectAccessType access,
							   Oid classId,
							   Oid objectId,
							   int subId,
							   void *arg);

/* Internal helpers */
static inline bool pgsc_enabled(int nest_level);
static inline bool pgsc_is_trackable_relkind(Oid relid, char relkind);
static void pgsc_init_slot_indexes(PgscRelSnapshot *slot);
static void pgsc_read_slot_siu(const PgscRelSnapshot *slot,
							   int64 *sel, int64 *idx_ret,
							   int64 *ins, int64 *upd);
static int	pgsc_frame_find_rel_idx(const PgscRunFrame *frame, Oid relid);
static int	pgsc_frame_get_or_add_rel(PgscRunFrame *frame, Oid relid,
									  char relkind, Relation rel);
static void pgsc_frame_add_bind(PgscRunFrame *frame,
								const RTEPermissionInfo *perminfo,
								int slot_idx);
static void pgsc_record_whole_row(const RTEPermissionInfo *perminfo,
								  Relation open_rel,
								  int64 sel_stmts, int64 ins_stmts, int64 upd_stmts,
								  int64 sel_rows, int64 ins_rows, int64 upd_rows,
								  TimestampTz now);
static void pgsc_record_insert_defaults(const RTEPermissionInfo *perminfo,
										Relation open_rel,
										int64 ins_stmts, int64 ins_rows,
										TimestampTz now);
static void pgsc_record_perminfo(const RTEPermissionInfo *perminfo,
								 Relation open_rel,
								 bool count_stmts,
								 int64 sel_rows, int64 ins_rows, int64 upd_rows,
								 TimestampTz now);

/* SQL-callable functions */
PG_FUNCTION_INFO_V1(pg_stat_columns);
PG_FUNCTION_INFO_V1(pg_stat_columns_reset);
PG_FUNCTION_INFO_V1(pg_stat_columns_info);

/*
 * Check whether statement tracking is enabled at the given nesting depth.
 */
static inline bool
pgsc_enabled(int nest_level)
{
	if (!pgsc_stats_registered)
		return false;

	if (pgsc_track == PGSC_TRACK_ALL)
		return true;

	if (pgsc_track == PGSC_TRACK_TOP && nest_level == 0)
		return true;

	return false;
}

/*
 * Only track ordinary tables and partitioned tables (skip views such as
 * pg_stat_columns / pg_stat_columns_all, sequences, TOAST, indexes, etc.),
 * and skip system catalogs unless pg_stat_columns.track_catalogs is enabled.
 */
static inline bool
pgsc_is_trackable_relkind(Oid relid, char relkind)
{
	if (!OidIsValid(relid))
		return false;

	if (!pgsc_track_catalogs && relid < FirstNormalObjectId)
		return false;

	return (relkind == RELKIND_RELATION || relkind == RELKIND_PARTITIONED_TABLE);
}

/*
 * Module load callback.
 */
void
_PG_init(void)
{
	if (!process_shared_preload_libraries_in_progress)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("pg_stat_columns must be loaded via \"shared_preload_libraries\"")));

	DefineCustomIntVariable("pg_stat_columns.max",
							"Sets the maximum number of columns tracked by pg_stat_columns.",
							NULL,
							&pgsc_max,
							10000,
							100,
							1000000,
							PGC_SUSET,
							0,
							NULL,
							NULL,
							NULL);

	DefineCustomEnumVariable("pg_stat_columns.track",
							 "Selects which statements are tracked by pg_stat_columns.",
							 NULL,
							 &pgsc_track,
							 PGSC_TRACK_TOP,
							 track_options,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomBoolVariable("pg_stat_columns.track_catalogs",
							 "Track columns belonging to system catalogs.",
							 NULL,
							 &pgsc_track_catalogs,
							 false,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomBoolVariable("pg_stat_columns.track_timestamps",
							 "Record last_select, last_insert, and last_update timestamps.",
							 NULL,
							 &pgsc_track_timestamps,
							 true,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	DefineCustomBoolVariable("pg_stat_columns.track_defaults",
							 "Track columns populated via DEFAULT, IDENTITY, or GENERATED STORED on INSERT.",
							 NULL,
							 &pgsc_track_defaults,
							 true,
							 PGC_SUSET,
							 0,
							 NULL,
							 NULL,
							 NULL);

	MarkGUCPrefixReserved("pg_stat_columns");

	/* Register our custom cumulative stats kind with pgstats */
	pgsc_register_stats_kind();
	pgsc_stats_registered = true;

	/* Install hooks */
	prev_ExecutorRun = ExecutorRun_hook;
	ExecutorRun_hook = pgsc_ExecutorRun;

	prev_object_access_hook = object_access_hook;
	object_access_hook = pgsc_object_access;
}

/*
 * Populate inline index OID cache on a slot using the already-open Relation
 * (zero lock traffic and zero list_copy when rel->rd_indexvalid is true).
 */
static void
pgsc_init_slot_indexes(PgscRelSnapshot *slot)
{
	Relation	rel = slot->rel;
	bool		opened_here = false;
	List	   *idxlist = NIL;
	bool		free_idxlist = false;
	ListCell   *lc;

	slot->nidxs = 0;
	slot->idx_overflow = false;

	if (slot->is_partitioned || !pgstat_track_counts)
		return;

	if (rel == NULL)
	{
		rel = try_relation_open(slot->relid, AccessShareLock);
		if (rel == NULL)
			return;
		opened_here = true;
	}

	if (rel->rd_indexvalid)
	{
		idxlist = rel->rd_indexlist;
	}
	else
	{
		idxlist = RelationGetIndexList(rel);
		free_idxlist = true;
	}

	foreach(lc, idxlist)
	{
		if (slot->nidxs >= PGSC_INLINE_IDXS)
		{
			slot->idx_overflow = true;
			break;
		}
		slot->idxoids[slot->nidxs++] = lfirst_oid(lc);
	}

	if (free_idxlist)
		list_free(idxlist);
	if (opened_here)
		relation_close(rel, AccessShareLock);
}

/*
 * Read the backend's current scan/fetch and insert/update tuple counters
 * for a slot (table + its indexes).
 *
 * Per pgstat.h:
 *   - table->tuples_returned  = Seq Scan rows (heap_getnext)
 *   - table->tuples_fetched   = Bitmap Index Scan heap fetches
 *   - index->tuples_fetched   = Simple Index Scan heap fetches
 *   - index->tuples_returned  = Index entries returned (covers Index-Only Scans)
 */
static void
pgsc_read_slot_siu(const PgscRelSnapshot *slot,
				   int64 *sel, int64 *idx_ret,
				   int64 *ins, int64 *upd)
{
	PgStat_TableStatus *ts;
	int64		total_sel = 0;
	int64		total_idx_ret = 0;
	int64		total_ins = 0;
	int64		total_upd = 0;

	/* Fast path: read rel->pgstat_info directly when already associated */
	if (slot->rel != NULL && slot->rel->pgstat_info != NULL)
		ts = slot->rel->pgstat_info;
	else
		ts = find_tabstat_entry(slot->relid);

	if (ts != NULL)
	{
		PgStat_TableXactStatus *tx;

		total_sel = ts->counts.tuples_returned + ts->counts.tuples_fetched;
		total_ins = ts->counts.tuples_inserted;
		total_upd = ts->counts.tuples_updated;

		for (tx = ts->trans; tx != NULL; tx = tx->upper)
		{
			total_ins += tx->tuples_inserted;
			total_upd += tx->tuples_updated;
		}
	}

	if (!slot->idx_overflow)
	{
		for (int i = 0; i < slot->nidxs; i++)
		{
			PgStat_TableStatus *its = find_tabstat_entry(slot->idxoids[i]);

			if (its != NULL)
			{
				total_sel += its->counts.tuples_fetched;
				total_idx_ret += its->counts.tuples_returned;
			}
		}
	}
	else
	{
		/* Rare fallback for tables with > PGSC_INLINE_IDXS indexes */
		Relation	rel = slot->rel;
		bool		opened_here = false;

		if (rel == NULL)
		{
			rel = try_relation_open(slot->relid, AccessShareLock);
			opened_here = (rel != NULL);
		}

		if (rel != NULL)
		{
			List	   *idxlist = rel->rd_indexvalid ? rel->rd_indexlist : RelationGetIndexList(rel);
			bool		free_idxlist = !rel->rd_indexvalid;
			ListCell   *lc;

			foreach(lc, idxlist)
			{
				PgStat_TableStatus *its = find_tabstat_entry(lfirst_oid(lc));

				if (its != NULL)
				{
					total_sel += its->counts.tuples_fetched;
					total_idx_ret += its->counts.tuples_returned;
				}
			}

			if (free_idxlist)
				list_free(idxlist);
			if (opened_here)
				relation_close(rel, AccessShareLock);
		}
	}

	*sel = total_sel;
	*idx_ret = total_idx_ret;
	*ins = total_ins;
	*upd = total_upd;
}

static int
pgsc_frame_find_rel_idx(const PgscRunFrame *frame, Oid relid)
{
	for (int i = 0; i < frame->nrels; i++)
	{
		if (frame->rels[i].relid == relid)
			return i;
	}
	return -1;
}

static int
pgsc_frame_get_or_add_rel(PgscRunFrame *frame, Oid relid,
						  char relkind, Relation rel)
{
	int			idx = pgsc_frame_find_rel_idx(frame, relid);
	PgscRelSnapshot *slot;

	if (idx >= 0)
	{
		if (frame->rels[idx].rel == NULL && rel != NULL)
			frame->rels[idx].rel = rel;
		return idx;
	}

	if (frame->nrels >= frame->maxrels)
	{
		int			newmax = frame->maxrels * 2;

		if (frame->rels == frame->inline_rels)
		{
			frame->rels = (PgscRelSnapshot *)
				palloc(sizeof(PgscRelSnapshot) * newmax);
			memcpy(frame->rels, frame->inline_rels,
				   sizeof(PgscRelSnapshot) * frame->nrels);
		}
		else
		{
			frame->rels = (PgscRelSnapshot *)
				repalloc(frame->rels, sizeof(PgscRelSnapshot) * newmax);
		}
		frame->maxrels = newmax;
	}

	idx = frame->nrels++;
	slot = &frame->rels[idx];
	slot->relid = relid;
	slot->rel = rel;
	slot->is_partitioned = (relkind == RELKIND_PARTITIONED_TABLE);
	slot->child_sel = 0;
	slot->child_idx_ret = 0;
	slot->child_ins = 0;
	slot->child_upd = 0;

	pgsc_init_slot_indexes(slot);

	if (!slot->is_partitioned && pgstat_track_counts)
		pgsc_read_slot_siu(slot, &slot->sel_before, &slot->idx_ret_before,
						   &slot->ins_before, &slot->upd_before);
	else
	{
		slot->sel_before = 0;
		slot->idx_ret_before = 0;
		slot->ins_before = 0;
		slot->upd_before = 0;
	}

	return idx;
}

static void
pgsc_frame_add_bind(PgscRunFrame *frame,
					const RTEPermissionInfo *perminfo,
					int slot_idx)
{
	if (frame->nbinds >= frame->maxbinds)
	{
		int			newmax = frame->maxbinds * 2;

		if (frame->binds == frame->inline_binds)
		{
			frame->binds = (PgscPermBind *)
				palloc(sizeof(PgscPermBind) * newmax);
			memcpy(frame->binds, frame->inline_binds,
				   sizeof(PgscPermBind) * frame->nbinds);
		}
		else
		{
			frame->binds = (PgscPermBind *)
				repalloc(frame->binds, sizeof(PgscPermBind) * newmax);
		}
		frame->maxbinds = newmax;
	}

	frame->binds[frame->nbinds].perminfo = perminfo;
	frame->binds[frame->nbinds].slot_idx = slot_idx;
	frame->nbinds++;
}

/*
 * Expand a whole-row reference (InvalidAttrNumber) to all non-dropped user
 * columns not already accounted for by an explicit per-column bit.
 */
static void
pgsc_record_whole_row(const RTEPermissionInfo *perminfo,
					  Relation open_rel,
					  int64 sel_stmts, int64 ins_stmts, int64 upd_stmts,
					  int64 sel_rows, int64 ins_rows, int64 upd_rows,
					  TimestampTz now)
{
	Relation	rel = open_rel;
	bool		opened_here = false;
	TupleDesc	tupdesc;

	if (rel == NULL)
	{
		rel = relation_open(perminfo->relid, AccessShareLock);
		opened_here = true;
	}

	tupdesc = RelationGetDescr(rel);

	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(tupdesc, i);
		int			bit;
		bool		need_sel;
		bool		need_ins;
		bool		need_upd;

		if (attr->attisdropped)
			continue;

		bit = attr->attnum - FirstLowInvalidHeapAttributeNumber;
		need_sel = (sel_stmts > 0 || sel_rows > 0) && !bms_is_member(bit, perminfo->selectedCols);
		need_ins = (ins_stmts > 0 || ins_rows > 0) && !bms_is_member(bit, perminfo->insertedCols);
		need_upd = (upd_stmts > 0 || upd_rows > 0) && !bms_is_member(bit, perminfo->updatedCols);

		if (need_sel || need_ins || need_upd)
			pgsc_record_column_op(MyDatabaseId,
								  perminfo->relid,
								  attr->attnum,
								  need_sel ? sel_stmts : 0,
								  need_ins ? ins_stmts : 0,
								  need_upd ? upd_stmts : 0,
								  need_sel ? sel_rows : 0,
								  need_ins ? ins_rows : 0,
								  need_upd ? upd_rows : 0,
								  now);
	}

	if (opened_here)
		relation_close(rel, AccessShareLock);
}

/*
 * Record columns populated automatically on INSERT via DEFAULT (including
 * serial/bigserial), IDENTITY, or GENERATED ... STORED that were not
 * explicitly listed in perminfo->insertedCols.
 */
static void
pgsc_record_insert_defaults(const RTEPermissionInfo *perminfo,
							Relation open_rel,
							int64 ins_stmts, int64 ins_rows,
							TimestampTz now)
{
	Relation	rel = open_rel;
	bool		opened_here = false;
	TupleDesc	tupdesc;

	if (ins_stmts <= 0 && ins_rows <= 0)
		return;

	if (rel == NULL)
	{
		rel = try_relation_open(perminfo->relid, AccessShareLock);
		if (rel == NULL)
			return;
		opened_here = true;
	}

	tupdesc = RelationGetDescr(rel);

	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(tupdesc, i);

		if (attr->attisdropped)
			continue;

		/* Virtual generated columns are computed on read, not stored on INSERT */
		if (attr->attgenerated == ATTRIBUTE_GENERATED_VIRTUAL)
			continue;

		if (!attr->atthasdef && attr->attidentity == '\0')
			continue;

		/* Skip if already counted explicitly in insertedCols */
		if (bms_is_member(attr->attnum - FirstLowInvalidHeapAttributeNumber,
						  perminfo->insertedCols))
			continue;

		pgsc_record_column_op(MyDatabaseId, perminfo->relid, attr->attnum,
							  0, ins_stmts, 0, 0, ins_rows, 0, now);
	}

	if (opened_here)
		relation_close(rel, AccessShareLock);
}

/*
 * Record statement counts, row counts, and timestamps in a single pass for
 * one RTEPermissionInfo. Uses zero-allocation fast paths when only a single
 * operation bitmap is non-empty (pure SELECT, pure INSERT, or pure UPDATE).
 */
static void
pgsc_record_perminfo(const RTEPermissionInfo *perminfo,
					 Relation open_rel,
					 bool count_stmts,
					 int64 sel_rows, int64 ins_rows, int64 upd_rows,
					 TimestampTz now)
{
	bool		has_sel = !bms_is_empty(perminfo->selectedCols);
	bool		has_ins = !bms_is_empty(perminfo->insertedCols);
	bool		has_upd = !bms_is_empty(perminfo->updatedCols);
	bool		need_defaults = (pgsc_track_defaults &&
								 (perminfo->requiredPerms & ACL_INSERT) != 0);
	int64		stmt_inc = count_stmts ? 1 : 0;
	int			col = -1;

	/* Fast path 0: INSERT ... DEFAULT VALUES (all bitmaps empty) */
	if (!has_sel && !has_ins && !has_upd)
	{
		if (need_defaults)
			pgsc_record_insert_defaults(perminfo, open_rel, stmt_inc, ins_rows, now);
		return;
	}

	/* Fast path 1: pure SELECT (no bms_union allocation) */
	if (has_sel && !has_ins && !has_upd && !need_defaults)
	{
		bool		whole_row = false;

		if (stmt_inc == 0 && sel_rows <= 0)
			return;

		while ((col = bms_next_member(perminfo->selectedCols, col)) >= 0)
		{
			AttrNumber	attnum = (AttrNumber) (col + FirstLowInvalidHeapAttributeNumber);

			if (attnum > 0)
				pgsc_record_column_op(MyDatabaseId, perminfo->relid, attnum,
									  stmt_inc, 0, 0, sel_rows, 0, 0, now);
			else if (attnum == InvalidAttrNumber)
				whole_row = true;
		}

		if (whole_row)
			pgsc_record_whole_row(perminfo, open_rel,
								  stmt_inc, 0, 0, sel_rows, 0, 0, now);
		return;
	}

	/* Fast path 2: pure INSERT (no bms_union allocation) */
	if (has_ins && !has_sel && !has_upd)
	{
		bool		whole_row = false;

		if (stmt_inc == 0 && ins_rows <= 0)
			return;

		while ((col = bms_next_member(perminfo->insertedCols, col)) >= 0)
		{
			AttrNumber	attnum = (AttrNumber) (col + FirstLowInvalidHeapAttributeNumber);

			if (attnum > 0)
				pgsc_record_column_op(MyDatabaseId, perminfo->relid, attnum,
									  0, stmt_inc, 0, 0, ins_rows, 0, now);
			else if (attnum == InvalidAttrNumber)
				whole_row = true;
		}

		if (whole_row)
			pgsc_record_whole_row(perminfo, open_rel,
								  0, stmt_inc, 0, 0, ins_rows, 0, now);
		else if (need_defaults)
			pgsc_record_insert_defaults(perminfo, open_rel, stmt_inc, ins_rows, now);
		return;
	}

	/* Fast path 3: pure UPDATE without reads (no bms_union allocation) */
	if (has_upd && !has_sel && !has_ins && !need_defaults)
	{
		bool		whole_row = false;

		if (stmt_inc == 0 && upd_rows <= 0)
			return;

		while ((col = bms_next_member(perminfo->updatedCols, col)) >= 0)
		{
			AttrNumber	attnum = (AttrNumber) (col + FirstLowInvalidHeapAttributeNumber);

			if (attnum > 0)
				pgsc_record_column_op(MyDatabaseId, perminfo->relid, attnum,
									  0, 0, stmt_inc, 0, 0, upd_rows, now);
			else if (attnum == InvalidAttrNumber)
				whole_row = true;
		}

		if (whole_row)
			pgsc_record_whole_row(perminfo, open_rel,
								  0, 0, stmt_inc, 0, 0, upd_rows, now);
		return;
	}

	/* General path: 2+ bitmaps non-empty (e.g. UPDATE ... WHERE, ON CONFLICT) */
	{
		Bitmapset  *all_cols = bms_union(perminfo->selectedCols, perminfo->insertedCols);
		bool		wr_sel = false;
		bool		wr_ins = false;
		bool		wr_upd = false;

		all_cols = bms_add_members(all_cols, perminfo->updatedCols);

		while ((col = bms_next_member(all_cols, col)) >= 0)
		{
			AttrNumber	attnum = (AttrNumber) (col + FirstLowInvalidHeapAttributeNumber);
			bool		is_sel = has_sel && bms_is_member(col, perminfo->selectedCols);
			bool		is_ins = has_ins && bms_is_member(col, perminfo->insertedCols);
			bool		is_upd = has_upd && bms_is_member(col, perminfo->updatedCols);

			if (attnum > 0)
				pgsc_record_column_op(MyDatabaseId, perminfo->relid, attnum,
									  is_sel ? stmt_inc : 0,
									  is_ins ? stmt_inc : 0,
									  is_upd ? stmt_inc : 0,
									  is_sel ? sel_rows : 0,
									  is_ins ? ins_rows : 0,
									  is_upd ? upd_rows : 0,
									  now);
			else if (attnum == InvalidAttrNumber)
			{
				wr_sel |= is_sel;
				wr_ins |= is_ins;
				wr_upd |= is_upd;
			}
		}

		if (wr_sel || wr_ins || wr_upd)
			pgsc_record_whole_row(perminfo, open_rel,
								  wr_sel ? stmt_inc : 0,
								  wr_ins ? stmt_inc : 0,
								  wr_upd ? stmt_inc : 0,
								  wr_sel ? sel_rows : 0,
								  wr_ins ? ins_rows : 0,
								  wr_upd ? upd_rows : 0,
								  now);

		if (need_defaults && !wr_ins)
			pgsc_record_insert_defaults(perminfo, open_rel, stmt_inc, ins_rows, now);

		bms_free(all_cols);
	}
}

/*
 * ExecutorRun hook: maintain nesting_level, snapshot per-table counters before
 * execution, and record both statement counts and row deltas in a single pass
 * after execution succeeds.
 */
static void
pgsc_ExecutorRun(QueryDesc *queryDesc,
				 ScanDirection direction,
				 uint64 count)
{
	int			my_nest_level = nesting_level;
	volatile bool track_this = pgsc_enabled(my_nest_level);
	volatile bool first_run = (queryDesc != NULL && !queryDesc->already_executed);
	volatile bool need_snapshot = false;
	PgscRunFrame frame;

	frame.prev = active_run_frame;
	frame.nrels = 0;
	frame.maxrels = PGSC_INLINE_RELS;
	frame.rels = frame.inline_rels;
	frame.nbinds = 0;
	frame.maxbinds = PGSC_INLINE_RELS;
	frame.binds = frame.inline_binds;

	/*
	 * Snapshot any user tables touched by this query if either this call
	 * is tracked OR an outer tracked call is active (so we can subtract rows
	 * touched by nested triggers/functions on the same table).
	 */
	if ((track_this || active_run_frame != NULL) &&
		queryDesc != NULL &&
		queryDesc->plannedstmt != NULL &&
		queryDesc->estate != NULL &&
		(queryDesc->estate->es_top_eflags & EXEC_FLAG_EXPLAIN_ONLY) == 0 &&
		queryDesc->plannedstmt->permInfos != NIL &&
		OidIsValid(MyDatabaseId))
	{
		EState	   *estate = queryDesc->estate;
		List	   *permInfos = queryDesc->plannedstmt->permInfos;
		int			nperm = list_length(permInfos);
		Index		rti = 0;
		ListCell   *lc;

		/*
		 * Walk es_range_table once to grab rte->relkind and already-open
		 * estate->es_relations[] without any syscache or lock overhead.
		 */
		foreach(lc, estate->es_range_table)
		{
			RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);
			RTEPermissionInfo *perminfo;
			Relation	open_rel;
			int			slot_idx;

			rti++;

			if (rte->perminfoindex == 0 || (int) rte->perminfoindex > nperm)
				continue;

			if (!pgsc_is_trackable_relkind(rte->relid, rte->relkind))
				continue;

			perminfo = list_nth_node(RTEPermissionInfo, permInfos,
									 rte->perminfoindex - 1);

			if (bms_is_empty(perminfo->selectedCols) &&
				bms_is_empty(perminfo->insertedCols) &&
				bms_is_empty(perminfo->updatedCols) &&
				!(pgsc_track_defaults && (perminfo->requiredPerms & ACL_INSERT)))
				continue;

			open_rel = (estate->es_relations != NULL &&
						rti <= estate->es_range_table_size) ?
				estate->es_relations[rti - 1] : NULL;

			slot_idx = pgsc_frame_get_or_add_rel(&frame, perminfo->relid,
												 rte->relkind, open_rel);
			pgsc_frame_add_bind(&frame, perminfo, slot_idx);
		}

		need_snapshot = (frame.nrels > 0);
	}

	if (need_snapshot)
		active_run_frame = &frame;

	nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count);
		else
			standard_ExecutorRun(queryDesc, direction, count);

		if (need_snapshot)
		{
			int64		es_rows = (int64) queryDesc->estate->es_processed;
			CmdType		cmd = queryDesc->plannedstmt->commandType;
			TimestampTz now = (track_this && first_run && pgsc_track_timestamps) ?
				GetCurrentTimestamp() : 0;

			/* First pass: compute raw deltas & propagate to parent frame */
			for (int i = 0; i < frame.nrels; i++)
			{
				PgscRelSnapshot *slot = &frame.rels[i];
				int64		raw_sel = 0;
				int64		raw_idx_ret = 0;
				int64		raw_ins = 0;
				int64		raw_upd = 0;

				if (!slot->is_partitioned && pgstat_track_counts)
				{
					int64		sel_after = 0;
					int64		idx_ret_after = 0;
					int64		ins_after = 0;
					int64		upd_after = 0;

					pgsc_read_slot_siu(slot, &sel_after, &idx_ret_after,
									   &ins_after, &upd_after);
					raw_sel = (sel_after > slot->sel_before) ? (sel_after - slot->sel_before) : 0;
					raw_idx_ret = (idx_ret_after > slot->idx_ret_before) ? (idx_ret_after - slot->idx_ret_before) : 0;
					raw_ins = (ins_after > slot->ins_before) ? (ins_after - slot->ins_before) : 0;
					raw_upd = (upd_after > slot->upd_before) ? (upd_after - slot->upd_before) : 0;
				}

				/* Propagate raw delta so any active outer frame excludes it */
				if (frame.prev != NULL &&
					(raw_sel > 0 || raw_idx_ret > 0 || raw_ins > 0 || raw_upd > 0))
				{
					int			pidx = pgsc_frame_find_rel_idx(frame.prev, slot->relid);

					if (pidx >= 0)
					{
						PgscRelSnapshot *parent = &frame.prev->rels[pidx];

						parent->child_sel += raw_sel;
						parent->child_idx_ret += raw_idx_ret;
						parent->child_ins += raw_ins;
						parent->child_upd += raw_upd;
					}
				}

				/* Store net delta (this frame only) back in *_before fields */
				slot->sel_before = (raw_sel > slot->child_sel) ? (raw_sel - slot->child_sel) : 0;
				slot->idx_ret_before = (raw_idx_ret > slot->child_idx_ret) ? (raw_idx_ret - slot->child_idx_ret) : 0;
				slot->ins_before = (raw_ins > slot->child_ins) ? (raw_ins - slot->child_ins) : 0;
				slot->upd_before = (raw_upd > slot->child_upd) ? (raw_upd - slot->child_upd) : 0;
			}

			/* Second pass: record statement counts + row counts in one pass */
			if (track_this)
			{
				for (int i = 0; i < frame.nbinds; i++)
				{
					const RTEPermissionInfo *perminfo = frame.binds[i].perminfo;
					PgscRelSnapshot *slot = &frame.rels[frame.binds[i].slot_idx];
					int64		sel_rows;
					int64		ins_rows;
					int64		upd_rows;

					if (!slot->is_partitioned && pgstat_track_counts)
					{
						sel_rows = slot->sel_before;
						ins_rows = slot->ins_before;
						upd_rows = slot->upd_before;

						/*
						 * Index-Only Scans do not touch heap tuples (so
						 * heap returned + heap fetched + idx fetched stays 0);
						 * use index tuples_returned (or es_processed fallback).
						 */
						if (sel_rows == 0 && !bms_is_empty(perminfo->selectedCols))
						{
							if (slot->idx_ret_before > 0)
								sel_rows = slot->idx_ret_before;
							else if (cmd == CMD_SELECT && es_rows > 0)
								sel_rows = es_rows;
						}
					}
					else
					{
						/*
						 * Partitioned tables have no heap of their own (and
						 * when track_counts = off, tabstat is not populated);
						 * fall back to es_processed for straightforward DML/SELECT.
						 */
						sel_rows = (cmd == CMD_SELECT &&
									!bms_is_empty(perminfo->selectedCols)) ? es_rows : 0;
						ins_rows = (cmd == CMD_INSERT &&
									(!bms_is_empty(perminfo->insertedCols) ||
									 (pgsc_track_defaults && (perminfo->requiredPerms & ACL_INSERT))) &&
									bms_is_empty(perminfo->updatedCols)) ? es_rows : 0;
						upd_rows = (cmd == CMD_UPDATE &&
									!bms_is_empty(perminfo->updatedCols)) ? es_rows : 0;
					}

					pgsc_record_perminfo(perminfo, slot->rel, first_run,
										 sel_rows, ins_rows, upd_rows, now);
				}
			}
		}
	}
	PG_FINALLY();
	{
		nesting_level--;
		if (need_snapshot)
			active_run_frame = frame.prev;
		if (frame.rels != frame.inline_rels)
			pfree(frame.rels);
		if (frame.binds != frame.inline_binds)
			pfree(frame.binds);
	}
	PG_END_TRY();
}

/*
 * Object access hook: transactionally drop stats when columns or tables are dropped.
 */
static void
pgsc_object_access(ObjectAccessType access,
				   Oid classId,
				   Oid objectId,
				   int subId,
				   void *arg)
{
	if (prev_object_access_hook)
		prev_object_access_hook(access, classId, objectId, subId, arg);

	if (!pgsc_stats_registered || access != OAT_DROP)
		return;

	if (classId == RelationRelationId && OidIsValid(MyDatabaseId))
	{
		if (subId > 0)
		{
			/* Single column dropped (ALTER TABLE ... DROP COLUMN) */
			pgsc_drop_column_stat_transactional(MyDatabaseId,
												objectId,
												(AttrNumber) subId);
		}
		else if (subId == 0)
		{
			/* Entire relation dropped: clean up any tracked column entries */
			Relation	rel = try_relation_open(objectId, AccessShareLock);

			if (rel != NULL)
			{
				TupleDesc	tupdesc = RelationGetDescr(rel);

				for (int i = 0; i < tupdesc->natts; i++)
				{
					Form_pg_attribute attr = TupleDescAttr(tupdesc, i);

					pgsc_drop_column_stat_transactional(MyDatabaseId,
														objectId,
														attr->attnum);
				}
				relation_close(rel, AccessShareLock);
			}
		}
	}
}

/*
 * SQL function: pg_stat_columns(show_all_dbs boolean DEFAULT false)
 */
Datum
pg_stat_columns(PG_FUNCTION_ARGS)
{
#define PGSC_COLS 13
	bool		show_all_dbs = PG_GETARG_BOOL(0);
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	PgStat_ColumnSnapshotEntry *entries = NULL;
	int			count = 0;

	if (!pgsc_stats_registered)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("pg_stat_columns must be loaded via \"shared_preload_libraries\"")));

	if (show_all_dbs && !has_privs_of_role(GetUserId(), ROLE_PG_READ_ALL_STATS))
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("permission denied to view column statistics across all databases"),
				 errdetail("Only roles with privileges of the \"%s\" role may view statistics for all databases.",
						   "pg_read_all_stats")));

	InitMaterializedSRF(fcinfo, 0);

	pgsc_collect_stats(MyDatabaseId, show_all_dbs, &entries, &count);

	for (int i = 0; i < count; i++)
	{
		PgStat_ColumnSnapshotEntry *e = &entries[i];
		Datum		values[PGSC_COLS];
		bool		nulls[PGSC_COLS];

		memset(values, 0, sizeof(values));
		memset(nulls, 0, sizeof(nulls));

		values[0] = ObjectIdGetDatum(e->dboid);
		values[1] = ObjectIdGetDatum(e->relid);
		values[2] = Int16GetDatum(e->attnum);
		values[3] = Int64GetDatum(e->stats.select_count);
		values[4] = Int64GetDatum(e->stats.insert_count);
		values[5] = Int64GetDatum(e->stats.update_count);
		values[6] = Int64GetDatum(e->stats.select_rows);
		values[7] = Int64GetDatum(e->stats.insert_rows);
		values[8] = Int64GetDatum(e->stats.update_rows);

		if (e->stats.last_select != 0)
			values[9] = TimestampTzGetDatum(e->stats.last_select);
		else
			nulls[9] = true;

		if (e->stats.last_insert != 0)
			values[10] = TimestampTzGetDatum(e->stats.last_insert);
		else
			nulls[10] = true;

		if (e->stats.last_update != 0)
			values[11] = TimestampTzGetDatum(e->stats.last_update);
		else
			nulls[11] = true;

		if (e->stats.stat_reset_timestamp != 0)
			values[12] = TimestampTzGetDatum(e->stats.stat_reset_timestamp);
		else
			nulls[12] = true;

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	if (entries != NULL)
		pfree(entries);

	return (Datum) 0;
#undef PGSC_COLS
}

/*
 * SQL function: pg_stat_columns_reset(dbid oid, relid oid, attnum int2)
 */
Datum
pg_stat_columns_reset(PG_FUNCTION_ARGS)
{
	bool		has_db = !PG_ARGISNULL(0);
	bool		has_rel = !PG_ARGISNULL(1);
	bool		has_att = !PG_ARGISNULL(2);
	Oid			dboid = has_db ? PG_GETARG_OID(0) : InvalidOid;
	Oid			relid = has_rel ? PG_GETARG_OID(1) : InvalidOid;
	AttrNumber	attnum = has_att ? PG_GETARG_INT16(2) : InvalidAttrNumber;

	if (!pgsc_stats_registered)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("pg_stat_columns must be loaded via \"shared_preload_libraries\"")));

	pgsc_reset_stats(dboid, relid, attnum, has_db, has_rel, has_att);

	PG_RETURN_VOID();
}

/*
 * SQL function: pg_stat_columns_info()
 */
Datum
pg_stat_columns_info(PG_FUNCTION_ARGS)
{
#define PGSC_INFO_COLS 3
	TupleDesc	tupdesc;
	Datum		values[PGSC_INFO_COLS];
	bool		nulls[PGSC_INFO_COLS];

	if (!pgsc_stats_registered)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("pg_stat_columns must be loaded via \"shared_preload_libraries\"")));

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	memset(nulls, 0, sizeof(nulls));
	values[0] = Int64GetDatum((int64) pgsc_get_entry_count());
	values[1] = Int32GetDatum(pgsc_max);
	values[2] = Int32GetDatum((int32) PGSTAT_KIND_COLUMNS);

	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
#undef PGSC_INFO_COLS
}
