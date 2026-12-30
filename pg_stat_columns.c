/*-------------------------------------------------------------------------
 *
 * pg_stat_columns.c
 *		Track per-column SELECT, INSERT, and UPDATE statement counts and
 *		actual selected/inserted/updated row counts for user tables using
 *		PostgreSQL 18+'s Custom Cumulative Statistics API.
 *
 * Architecture:
 *   - ExecutorRun_hook: captures per-table + leaf-partition row deltas via
 *     PostgreSQL's live pending relation stats (zero palloc copy), merges
 *     multiple RTEs of the same table (self-joins) into one slot, and records
 *     statement counts, row counts, and statement-start timestamps in one pass.
 *   - ExecutorFinish_hook: increments nesting_level for AFTER triggers and
 *     captures any rows produced by unconsumed data-modifying CTEs.
 *   - ProcessUtility_hook: increments nesting_level so statements inside
 *     CALL / DO blocks are treated as nested under track = 'top', and tracks
 *     relation-targeted COPY FROM / COPY TO statements (while leaving
 *     COPY (SELECT ...) TO at the caller's nesting level for ExecutorRun_hook).
 *   - Parallel workers: record their own row deltas without inflating
 *     statement counts or timestamps.
 *   - object_access_hook: transactionally drops stats on DROP COLUMN / DROP TABLE.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/parallel.h"
#include "access/relation.h"
#include "access/sysattr.h"
#include "access/transam.h"
#include "access/xact.h"
#include "catalog/namespace.h"
#include "catalog/pg_authid_d.h"
#include "catalog/pg_class_d.h"
#include "catalog/pg_database_d.h"
#include "catalog/objectaccess.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/bitmapset.h"
#include "nodes/parsenodes.h"
#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/guc.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/tuplestore.h"

#include "pg_stat_columns.h"

PG_MODULE_MAGIC_EXT(
					.name = "pg_stat_columns",
					.version = PGSC_VERSION
);

/* GUCs */
int			pgsc_max = 10000;
static int	pgsc_track = PGSC_TRACK_TOP;
static bool pgsc_track_catalogs = false;
static bool pgsc_track_timestamps = true;
static bool pgsc_track_defaults = true;

static const struct config_enum_entry track_options[] = {
	{"none", PGSC_TRACK_NONE, false},
	{"top", PGSC_TRACK_TOP, false},
	{"all", PGSC_TRACK_ALL, false},
	{NULL, 0, false}
};

/*
 * Inline capacities keep typical queries free of heap allocations.
 */
#define PGSC_INLINE_SLOTS	8
#define PGSC_INLINE_PHYS	8
#define PGSC_INLINE_IDXS	8
#define PGSC_INLINE_RTES	32

/*
 * One physical heap relation (either a regular table or a leaf partition
 * mapped to a parent logical slot via PlannedStmt->appendRelations).
 */
typedef struct PgscPhysRel
{
	Oid			relid;
	Relation	rel;			/* borrowed from estate->es_relations (may be NULL) */
	PgStat_TableStatus *tabstat;	/* cached before-run table status */
	int			slot_idx;		/* owning logical PgscLogicalSlot index */
	bool		need_idxs;		/* true if index scan/IOS deltas are needed */
	bool		idx_overflow;	/* true if table has > PGSC_INLINE_IDXS indexes */
	int			nidxs;
	Oid			idxoids[PGSC_INLINE_IDXS];
	PgStat_TableStatus *idx_tabstats[PGSC_INLINE_IDXS];
	int64		sel_before;		/* heap returned + heap fetched + idx fetched */
	int64		idx_ret_before; /* sum of index tuples_returned (for IOS) */
	int64		ins_before;
	int64		upd_before;
	int64		child_sel;
	int64		child_idx_ret;
	int64		child_ins;
	int64		child_upd;
} PgscPhysRel;

/*
 * One logical tracked table per query (multiple RTEs of the same table in
 * a self-join merge their bitmaps into a single slot).
 */
typedef struct PgscLogicalSlot
{
	Oid			relid;
	Relation	rel;			/* borrowed from estate->es_relations (may be NULL) */
	bool		is_partitioned;
	bool		record_this;	/* false for empty-bitmap nested subtraction slots */
	bool		need_defaults;	/* track_defaults && ACL_INSERT */
	bool		bms_owned;		/* true if sel/ins/upd bitmaps were copied/merged */
	int			nphys;			/* number of PgscPhysRel entries mapped here */
	Bitmapset  *selectedCols;
	Bitmapset  *insertedCols;
	Bitmapset  *updatedCols;
	int64		sel_delta;
	int64		idx_ret_delta;
	int64		ins_delta;
	int64		upd_delta;
} PgscLogicalSlot;

typedef struct PgscRunFrame
{
	struct PgscRunFrame *prev;
	int			nslots;
	int			maxslots;
	PgscLogicalSlot inline_slots[PGSC_INLINE_SLOTS];
	PgscLogicalSlot *slots;
	int			nphys;
	int			maxphys;
	PgscPhysRel inline_phys[PGSC_INLINE_PHYS];
	PgscPhysRel *phys;
} PgscRunFrame;

/* Saved hook values */
static ExecutorRun_hook_type prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;
static object_access_hook_type prev_object_access_hook = NULL;

/* Current nesting depth and active row-delta stack */
static int	nesting_level = 0;
static PgscRunFrame *active_run_frame = NULL;

/* Module initialization guard */
static bool pgsc_stats_registered = false;

/* Hook implementations */
static void pgsc_ExecutorRun(QueryDesc *queryDesc,
							 ScanDirection direction,
							 uint64 count);
static void pgsc_ExecutorFinish(QueryDesc *queryDesc);
static void pgsc_ProcessUtility(PlannedStmt *pstmt,
								const char *queryString,
								bool readOnlyTree,
								ProcessUtilityContext context,
								ParamListInfo params,
								QueryEnvironment *queryEnv,
								DestReceiver *dest,
								QueryCompletion *qc);
static void pgsc_object_access(ObjectAccessType access,
							   Oid classId,
							   Oid objectId,
							   int subId,
							   void *arg);

/* Internal helpers */
static inline bool pgsc_enabled(int nest_level);
static inline bool pgsc_is_trackable_relkind(Oid relid, char relkind);
static PgStat_TableStatus *pgsc_fetch_live_tabstat(Oid relid, Relation rel);
static void pgsc_init_phys_indexes(PgscPhysRel *phys);
static void pgsc_read_phys_siu(PgscPhysRel *phys, bool is_before,
							   int64 *sel, int64 *idx_ret,
							   int64 *ins, int64 *upd);
static inline int pgsc_frame_find_slot(const PgscRunFrame *frame, Oid relid);
static int	pgsc_frame_get_or_add_slot(PgscRunFrame *frame, Oid relid,
									   char relkind, Relation rel);
static void pgsc_slot_merge_perminfo(PgscLogicalSlot *slot,
									 const RTEPermissionInfo *perminfo);
static void pgsc_frame_add_phys(PgscRunFrame *frame, int slot_idx,
								Oid relid, Relation rel, bool check_dup,
								bool need_idxs);
static bool pgsc_prepare_frame(PgscRunFrame *frame, QueryDesc *queryDesc,
							   bool track_this);
static void pgsc_finish_frame(PgscRunFrame *frame, QueryDesc *queryDesc,
							  bool track_this, bool count_stmts,
							  bool is_worker);
static void pgsc_cleanup_frame(PgscRunFrame *frame);
static void pgsc_record_whole_row(const PgscLogicalSlot *slot,
								  int64 sel_stmts, int64 ins_stmts, int64 upd_stmts,
								  int64 sel_rows, int64 ins_rows, int64 upd_rows,
								  TimestampTz now);
static void pgsc_record_insert_defaults(const PgscLogicalSlot *slot,
										int64 ins_stmts, int64 ins_rows,
										TimestampTz now);
static void pgsc_record_slot(const PgscLogicalSlot *slot,
							 bool count_stmts,
							 int64 sel_rows, int64 ins_rows, int64 upd_rows,
							 TimestampTz now);
static void pgsc_record_copy(const CopyStmt *cstmt, Oid relid, uint64 nprocessed);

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
							PGC_SIGHUP,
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

	/* Register our custom cumulative stats kind and shared state */
	pgsc_register_stats_kind();
	pgsc_stats_registered = true;

	/* Install hooks */
	prev_ExecutorRun = ExecutorRun_hook;
	ExecutorRun_hook = pgsc_ExecutorRun;

	prev_ExecutorFinish = ExecutorFinish_hook;
	ExecutorFinish_hook = pgsc_ExecutorFinish;

	prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = pgsc_ProcessUtility;

	prev_object_access_hook = object_access_hook;
	object_access_hook = pgsc_object_access;
}

/*
 * Fetch the live backend-local PgStat_TableStatus directly without palloc().
 */
static PgStat_TableStatus *
pgsc_fetch_live_tabstat(Oid relid, Relation rel)
{
	PgStat_EntryRef *entry_ref;

	if (rel != NULL && rel->pgstat_info != NULL)
		return rel->pgstat_info;

	entry_ref = pgstat_fetch_pending_entry(PGSTAT_KIND_RELATION,
										   MyDatabaseId,
										   (uint64) relid);
	if (entry_ref != NULL)
		return (PgStat_TableStatus *) entry_ref->pending;

	/* Fallback for shared catalogs when pg_stat_columns.track_catalogs = on */
	if (pgsc_track_catalogs && relid < FirstNormalObjectId)
	{
		entry_ref = pgstat_fetch_pending_entry(PGSTAT_KIND_RELATION,
											   InvalidOid,
											   (uint64) relid);
		if (entry_ref != NULL)
			return (PgStat_TableStatus *) entry_ref->pending;
	}

	return NULL;
}

/*
 * Populate inline index OID cache on a physical relation using the
 * already-open Relation (no list_copy when rel->rd_indexvalid is true).
 */
static void
pgsc_init_phys_indexes(PgscPhysRel *phys)
{
	Relation	rel = phys->rel;
	bool		opened_here = false;
	List	   *idxlist = NIL;
	bool		free_idxlist = false;
	ListCell   *lc;

	phys->nidxs = 0;
	phys->idx_overflow = false;

	if (!pgstat_track_counts)
		return;

	if (rel == NULL)
	{
		rel = try_relation_open(phys->relid, AccessShareLock);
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
		if (phys->nidxs >= PGSC_INLINE_IDXS)
		{
			phys->idx_overflow = true;
			break;
		}
		phys->idx_tabstats[phys->nidxs] = NULL;
		phys->idxoids[phys->nidxs++] = lfirst_oid(lc);
	}

	if (free_idxlist)
		list_free(idxlist);
	if (opened_here)
		relation_close(rel, AccessShareLock);
}

/*
 * Read the backend's live scan/fetch and insert/update tuple counters for
 * one physical table and (when phys->need_idxs is true) its indexes.
 *
 * When is_before is true, caches live PgStat_TableStatus pointers on phys so
 * the post-execution read can dereference them directly without repeating
 * pgstat_fetch_pending_entry() hash lookups (identical lifetime to
 * Relation->pgstat_info within a single ExecutorRun).
 *
 * Per pgstat.h:
 *   - table->tuples_returned  = Seq Scan rows (heap_getnext)
 *   - table->tuples_fetched   = Bitmap Index Scan heap fetches
 *   - index->tuples_fetched   = Simple Index Scan heap fetches
 *   - index->tuples_returned  = Index entries returned (covers Index-Only Scans)
 */
static void
pgsc_read_phys_siu(PgscPhysRel *phys, bool is_before,
				   int64 *sel, int64 *idx_ret,
				   int64 *ins, int64 *upd)
{
	PgStat_TableStatus *ts = phys->tabstat;
	int64		total_sel = 0;
	int64		total_idx_ret = 0;
	int64		total_ins = 0;
	int64		total_upd = 0;

	if (ts == NULL)
	{
		ts = pgsc_fetch_live_tabstat(phys->relid, phys->rel);
		if (is_before)
			phys->tabstat = ts;
	}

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

	if (phys->need_idxs)
	{
		if (!phys->idx_overflow)
		{
			for (int i = 0; i < phys->nidxs; i++)
			{
				PgStat_TableStatus *its = phys->idx_tabstats[i];

				if (its == NULL)
				{
					its = pgsc_fetch_live_tabstat(phys->idxoids[i], NULL);
					if (is_before)
						phys->idx_tabstats[i] = its;
				}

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
			Relation	rel = phys->rel;
			bool		opened_here = false;

			if (rel == NULL)
			{
				rel = try_relation_open(phys->relid, AccessShareLock);
				opened_here = (rel != NULL);
			}

			if (rel != NULL)
			{
				List	   *idxlist;
				bool		free_idxlist = false;
				ListCell   *lc;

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
					PgStat_TableStatus *its = pgsc_fetch_live_tabstat(lfirst_oid(lc), NULL);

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
	}

	*sel = total_sel;
	*idx_ret = total_idx_ret;
	*ins = total_ins;
	*upd = total_upd;
}

static inline int
pgsc_frame_find_slot(const PgscRunFrame *frame, Oid relid)
{
	for (int i = 0; i < frame->nslots; i++)
	{
		if (frame->slots[i].relid == relid)
			return i;
	}
	return -1;
}

static int
pgsc_frame_get_or_add_slot(PgscRunFrame *frame, Oid relid,
						   char relkind, Relation rel)
{
	int			idx;
	PgscLogicalSlot *slot;

	if (frame->nslots > 0)
	{
		idx = pgsc_frame_find_slot(frame, relid);
		if (idx >= 0)
		{
			if (frame->slots[idx].rel == NULL && rel != NULL)
				frame->slots[idx].rel = rel;
			return idx;
		}
	}

	if (unlikely(frame->nslots >= frame->maxslots))
	{
		int			newmax = frame->maxslots * 2;

		if (frame->slots == frame->inline_slots)
		{
			frame->slots = (PgscLogicalSlot *)
				palloc(sizeof(PgscLogicalSlot) * newmax);
			memcpy(frame->slots, frame->inline_slots,
				   sizeof(PgscLogicalSlot) * frame->nslots);
		}
		else
		{
			frame->slots = (PgscLogicalSlot *)
				repalloc(frame->slots, sizeof(PgscLogicalSlot) * newmax);
		}
		frame->maxslots = newmax;
	}

	idx = frame->nslots++;
	slot = &frame->slots[idx];
	slot->relid = relid;
	slot->rel = rel;
	slot->is_partitioned = (relkind == RELKIND_PARTITIONED_TABLE);
	slot->record_this = false;
	slot->need_defaults = false;
	slot->bms_owned = false;
	slot->nphys = 0;
	slot->selectedCols = NULL;
	slot->insertedCols = NULL;
	slot->updatedCols = NULL;
	slot->sel_delta = 0;
	slot->idx_ret_delta = 0;
	slot->ins_delta = 0;
	slot->upd_delta = 0;

	return idx;
}

/*
 * Merge an RTEPermissionInfo's column bitmaps into its logical slot.
 * Zero-copy for the common single-RTE case; copies and unions only on
 * self-joins where the same table appears multiple times in one query.
 */
static void
pgsc_slot_merge_perminfo(PgscLogicalSlot *slot, const RTEPermissionInfo *perminfo)
{
	bool		ins_def = (pgsc_track_defaults &&
						   (perminfo->requiredPerms & ACL_INSERT) != 0);

	if (!slot->record_this)
	{
		slot->selectedCols = perminfo->selectedCols;
		slot->insertedCols = perminfo->insertedCols;
		slot->updatedCols = perminfo->updatedCols;
		slot->need_defaults = ins_def;
		slot->bms_owned = false;
		slot->record_this = true;
		return;
	}

	/* Second+ RTE for the same table (self-join): switch to owned union bitmaps */
	if (!slot->bms_owned)
	{
		slot->selectedCols = bms_copy(slot->selectedCols);
		slot->insertedCols = bms_copy(slot->insertedCols);
		slot->updatedCols = bms_copy(slot->updatedCols);
		slot->bms_owned = true;
	}

	slot->selectedCols = bms_add_members(slot->selectedCols, perminfo->selectedCols);
	slot->insertedCols = bms_add_members(slot->insertedCols, perminfo->insertedCols);
	slot->updatedCols = bms_add_members(slot->updatedCols, perminfo->updatedCols);
	slot->need_defaults |= ins_def;
}

/*
 * Attach a physical heap table (regular table or leaf partition) to a slot,
 * deduplicating by (slot_idx, relid) when check_dup is true (e.g. self-joins)
 * and snapshotting its initial counters.
 */
static void
pgsc_frame_add_phys(PgscRunFrame *frame, int slot_idx,
					Oid relid, Relation rel, bool check_dup,
					bool need_idxs)
{
	PgscPhysRel *phys;

	if (check_dup)
	{
		for (int i = 0; i < frame->nphys; i++)
		{
			if (frame->phys[i].slot_idx == slot_idx &&
				frame->phys[i].relid == relid)
			{
				if (frame->phys[i].rel == NULL && rel != NULL)
					frame->phys[i].rel = rel;
				if (need_idxs && !frame->phys[i].need_idxs)
				{
					frame->phys[i].need_idxs = true;
					pgsc_init_phys_indexes(&frame->phys[i]);
					if (pgstat_track_counts)
						pgsc_read_phys_siu(&frame->phys[i], true,
										   &frame->phys[i].sel_before,
										   &frame->phys[i].idx_ret_before,
										   &frame->phys[i].ins_before,
										   &frame->phys[i].upd_before);
				}
				return;
			}
		}
	}

	if (unlikely(frame->nphys >= frame->maxphys))
	{
		int			newmax = frame->maxphys * 2;

		if (frame->phys == frame->inline_phys)
		{
			frame->phys = (PgscPhysRel *)
				palloc(sizeof(PgscPhysRel) * newmax);
			memcpy(frame->phys, frame->inline_phys,
				   sizeof(PgscPhysRel) * frame->nphys);
		}
		else
		{
			frame->phys = (PgscPhysRel *)
				repalloc(frame->phys, sizeof(PgscPhysRel) * newmax);
		}
		frame->maxphys = newmax;
	}

	phys = &frame->phys[frame->nphys++];
	phys->relid = relid;
	phys->rel = rel;
	phys->tabstat = NULL;
	phys->slot_idx = slot_idx;
	phys->need_idxs = need_idxs;
	phys->idx_overflow = false;
	phys->nidxs = 0;
	phys->child_sel = 0;
	phys->child_idx_ret = 0;
	phys->child_ins = 0;
	phys->child_upd = 0;

	if (need_idxs)
		pgsc_init_phys_indexes(phys);

	if (pgstat_track_counts)
		pgsc_read_phys_siu(phys, true, &phys->sel_before, &phys->idx_ret_before,
						   &phys->ins_before, &phys->upd_before);
	else
	{
		phys->sel_before = 0;
		phys->idx_ret_before = 0;
		phys->ins_before = 0;
		phys->upd_before = 0;
	}

	frame->slots[slot_idx].nphys++;
}

/*
 * Build a PgscRunFrame for queryDesc, snapshotting all relevant tables and
 * unpruned leaf partitions (via PlannedStmt->appendRelations and
 * EState->es_unpruned_relids).
 */
static bool
pgsc_prepare_frame(PgscRunFrame *frame, QueryDesc *queryDesc,
				   bool track_this)
{
	EState	   *estate;
	List	   *permInfos;
	int			nperm;
	int			rtlen;
	bool		has_append_rels;
	int			inline_rti_to_slot[PGSC_INLINE_RTES];
	int		   *rti_to_slot = NULL;
	Index		rti = 0;
	ListCell   *lc;

	frame->prev = active_run_frame;
	frame->nslots = 0;
	frame->maxslots = PGSC_INLINE_SLOTS;
	frame->slots = frame->inline_slots;
	frame->nphys = 0;
	frame->maxphys = PGSC_INLINE_PHYS;
	frame->phys = frame->inline_phys;

	if ((!track_this && active_run_frame == NULL) ||
		queryDesc == NULL ||
		queryDesc->plannedstmt == NULL ||
		queryDesc->estate == NULL ||
		(queryDesc->estate->es_top_eflags & EXEC_FLAG_EXPLAIN_ONLY) != 0 ||
		queryDesc->plannedstmt->permInfos == NIL ||
		!OidIsValid(MyDatabaseId))
		return false;

	estate = queryDesc->estate;
	permInfos = queryDesc->plannedstmt->permInfos;
	nperm = list_length(permInfos);
	rtlen = list_length(estate->es_range_table);
	has_append_rels = (queryDesc->plannedstmt->appendRelations != NIL);

	if (unlikely(has_append_rels))
	{
		if (rtlen + 1 > PGSC_INLINE_RTES)
			rti_to_slot = (int *) palloc(sizeof(int) * (rtlen + 1));
		else
			rti_to_slot = inline_rti_to_slot;

		for (int i = 0; i <= rtlen; i++)
			rti_to_slot[i] = -1;
	}

	/*
	 * Pass 1: walk es_range_table for RTEs with permission infos.
	 * Even when column bitmaps are empty (e.g. SELECT count(*), DELETE),
	 * create a non-recording slot if an outer frame is active so nested
	 * scans/modifications are subtracted from the outer frame.
	 */
	foreach(lc, estate->es_range_table)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);
		RTEPermissionInfo *perminfo;
		Relation	open_rel;
		bool		has_dml;
		bool		has_work;
		int			slot_idx;

		rti++;

		if (rte->perminfoindex == 0 || (int) rte->perminfoindex > nperm)
			continue;

		if (!pgsc_is_trackable_relkind(rte->relid, rte->relkind))
			continue;

		perminfo = list_nth_node(RTEPermissionInfo, permInfos,
								 rte->perminfoindex - 1);

		has_dml = !bms_is_empty(perminfo->insertedCols) ||
			!bms_is_empty(perminfo->updatedCols) ||
			(pgsc_track_defaults && (perminfo->requiredPerms & ACL_INSERT) != 0);

		has_work = has_dml || !bms_is_empty(perminfo->selectedCols);

		if (!has_work && active_run_frame == NULL)
			continue;

		open_rel = (estate->es_relations != NULL &&
					rti <= estate->es_range_table_size) ?
			estate->es_relations[rti - 1] : NULL;

		slot_idx = pgsc_frame_get_or_add_slot(frame, perminfo->relid,
											  rte->relkind, open_rel);
		if (unlikely(has_append_rels))
			rti_to_slot[rti] = slot_idx;

		if (has_work)
			pgsc_slot_merge_perminfo(&frame->slots[slot_idx], perminfo);

		if (rte->relkind == RELKIND_RELATION)
		{
			bool		need_idxs = (active_run_frame != NULL ||
									 !bms_is_empty(frame->slots[slot_idx].selectedCols));

			pgsc_frame_add_phys(frame, slot_idx, perminfo->relid, open_rel,
								frame->slots[slot_idx].bms_owned, need_idxs);
		}
	}

	/*
	 * Pass 2: map partitioned/inherited leaf children via appendRelations so
	 * partitioned tables sum actual child tabstat deltas instead of relying
	 * on whole-query es_processed. Respect es_unpruned_relids so initial
	 * partition pruning is never defeated by opening/locking pruned children.
	 */
	if (unlikely(has_append_rels) && frame->nslots > 0)
	{
		Index		inline_parent_of[PGSC_INLINE_RTES];
		Index	   *parent_of = inline_parent_of;

		if (rtlen + 1 > PGSC_INLINE_RTES)
			parent_of = (Index *) palloc0(sizeof(Index) * (rtlen + 1));
		else
			memset(parent_of, 0, sizeof(Index) * (rtlen + 1));

		foreach(lc, queryDesc->plannedstmt->appendRelations)
		{
			AppendRelInfo *appinfo = lfirst_node(AppendRelInfo, lc);

			if ((int) appinfo->child_relid <= rtlen &&
				(int) appinfo->parent_relid <= rtlen)
				parent_of[appinfo->child_relid] = appinfo->parent_relid;
		}

		foreach(lc, queryDesc->plannedstmt->appendRelations)
		{
			AppendRelInfo *appinfo = lfirst_node(AppendRelInfo, lc);
			Index		root_rti = appinfo->parent_relid;
			int			parent_slot_idx;
			RangeTblEntry *child_rte;
			Relation	child_rel;
			bool		need_idxs;

			if ((int) appinfo->child_relid > rtlen ||
				(int) appinfo->parent_relid > rtlen)
				continue;

			/* Skip partitions eliminated by initial partition pruning */
			if (estate->es_unpruned_relids != NULL &&
				!bms_is_member(appinfo->child_relid, estate->es_unpruned_relids))
				continue;

			/* Walk to root parent in case of multi-level sub-partitioning */
			while (root_rti <= (Index) rtlen && parent_of[root_rti] != 0)
				root_rti = parent_of[root_rti];

			if ((int) root_rti > rtlen)
				continue;

			parent_slot_idx = rti_to_slot[root_rti];
			if (parent_slot_idx < 0)
				continue;

			child_rte = list_nth_node(RangeTblEntry, estate->es_range_table,
									  appinfo->child_relid - 1);
			if (child_rte->relkind != RELKIND_RELATION)
				continue;

			child_rel = (estate->es_relations != NULL &&
						 appinfo->child_relid <= estate->es_range_table_size) ?
				estate->es_relations[appinfo->child_relid - 1] : NULL;

			need_idxs = (active_run_frame != NULL ||
						 !bms_is_empty(frame->slots[parent_slot_idx].selectedCols));

			pgsc_frame_add_phys(frame, parent_slot_idx, child_rte->relid,
								child_rel,
								frame->slots[parent_slot_idx].bms_owned,
								need_idxs);
		}

		if (parent_of != inline_parent_of)
			pfree(parent_of);
	}

	if (rti_to_slot != NULL && rti_to_slot != inline_rti_to_slot)
		pfree(rti_to_slot);

	return (frame->nslots > 0);
}

/*
 * Compute deltas across all physical relations in frame, propagate raw deltas
 * to any enclosing frame, and record merged logical slots once per statement.
 */
static void
pgsc_finish_frame(PgscRunFrame *frame, QueryDesc *queryDesc,
				  bool track_this, bool count_stmts, bool is_worker)
{
	int64		es_rows = (int64) queryDesc->estate->es_processed;
	CmdType		cmd = queryDesc->plannedstmt->commandType;
	TimestampTz now = (track_this && count_stmts && !is_worker && pgsc_track_timestamps) ?
		GetCurrentStatementStartTimestamp() : 0;

	/* First pass: compute physical deltas, propagate to parent, sum into slots */
	for (int i = 0; i < frame->nphys; i++)
	{
		PgscPhysRel *phys = &frame->phys[i];
		int64		raw_sel = 0;
		int64		raw_idx_ret = 0;
		int64		raw_ins = 0;
		int64		raw_upd = 0;
		PgscLogicalSlot *slot = &frame->slots[phys->slot_idx];

		if (pgstat_track_counts)
		{
			int64		sel_after = 0;
			int64		idx_ret_after = 0;
			int64		ins_after = 0;
			int64		upd_after = 0;

			pgsc_read_phys_siu(phys, false, &sel_after, &idx_ret_after,
							   &ins_after, &upd_after);
			raw_sel = (sel_after > phys->sel_before) ? (sel_after - phys->sel_before) : 0;
			raw_idx_ret = (idx_ret_after > phys->idx_ret_before) ? (idx_ret_after - phys->idx_ret_before) : 0;
			raw_ins = (ins_after > phys->ins_before) ? (ins_after - phys->ins_before) : 0;
			raw_upd = (upd_after > phys->upd_before) ? (upd_after - phys->upd_before) : 0;
		}

		/*
		 * Propagate raw delta up to the nearest enclosing frame that tracks
		 * this physical relation (walking past intermediate frames that do
		 * not touch it, and stopping at the first match to avoid double
		 * subtraction).
		 */
		if (frame->prev != NULL &&
			(raw_sel > 0 || raw_idx_ret > 0 || raw_ins > 0 || raw_upd > 0))
		{
			for (PgscRunFrame *anc = frame->prev; anc != NULL; anc = anc->prev)
			{
				bool		matched = false;

				for (int j = 0; j < anc->nphys; j++)
				{
					if (anc->phys[j].relid == phys->relid)
					{
						anc->phys[j].child_sel += raw_sel;
						anc->phys[j].child_idx_ret += raw_idx_ret;
						anc->phys[j].child_ins += raw_ins;
						anc->phys[j].child_upd += raw_upd;
						matched = true;
					}
				}
				if (matched)
					break;
			}
		}

		slot->sel_delta += (raw_sel > phys->child_sel) ? (raw_sel - phys->child_sel) : 0;
		slot->idx_ret_delta += (raw_idx_ret > phys->child_idx_ret) ? (raw_idx_ret - phys->child_idx_ret) : 0;
		slot->ins_delta += (raw_ins > phys->child_ins) ? (raw_ins - phys->child_ins) : 0;
		slot->upd_delta += (raw_upd > phys->child_upd) ? (raw_upd - phys->child_upd) : 0;
	}

	if (!track_this)
		return;

	/* Second pass: record each logical table once with merged bitmaps */
	for (int i = 0; i < frame->nslots; i++)
	{
		PgscLogicalSlot *slot = &frame->slots[i];
		int64		sel_rows;
		int64		ins_rows;
		int64		upd_rows;

		if (!slot->record_this)
			continue;

		sel_rows = slot->sel_delta;
		ins_rows = slot->ins_delta;
		upd_rows = slot->upd_delta;

		/* Index-Only Scans record index tuples_returned without heap fetches */
		if (sel_rows == 0 && !bms_is_empty(slot->selectedCols) &&
			slot->idx_ret_delta > 0)
			sel_rows = slot->idx_ret_delta;

		/*
		 * For partitioned INSERT tuple routing (where child partitions are not
		 * in appendRelations), use es_processed on the leader only.
		 */
		if (slot->is_partitioned && slot->nphys == 0 && !is_worker &&
			cmd == CMD_INSERT &&
			(!bms_is_empty(slot->insertedCols) || slot->need_defaults) &&
			bms_is_empty(slot->updatedCols))
		{
			ins_rows = es_rows;
		}

		pgsc_record_slot(slot, count_stmts && !is_worker,
						 sel_rows, ins_rows, upd_rows, now);
	}
}

static void
pgsc_cleanup_frame(PgscRunFrame *frame)
{
	for (int i = 0; i < frame->nslots; i++)
	{
		if (frame->slots[i].bms_owned)
		{
			bms_free(frame->slots[i].selectedCols);
			bms_free(frame->slots[i].insertedCols);
			bms_free(frame->slots[i].updatedCols);
		}
	}

	if (frame->slots != frame->inline_slots)
		pfree(frame->slots);
	if (frame->phys != frame->inline_phys)
		pfree(frame->phys);
}

/*
 * Expand a whole-row reference (InvalidAttrNumber) to all non-dropped user
 * columns not already accounted for by an explicit per-column bit.
 */
static void
pgsc_record_whole_row(const PgscLogicalSlot *slot,
					  int64 sel_stmts, int64 ins_stmts, int64 upd_stmts,
					  int64 sel_rows, int64 ins_rows, int64 upd_rows,
					  TimestampTz now)
{
	Relation	rel = slot->rel;
	bool		opened_here = false;
	TupleDesc	tupdesc;

	if (rel == NULL)
	{
		rel = relation_open(slot->relid, AccessShareLock);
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
		need_sel = (sel_stmts > 0 || sel_rows > 0) && !bms_is_member(bit, slot->selectedCols);
		need_ins = (ins_stmts > 0 || ins_rows > 0) && !bms_is_member(bit, slot->insertedCols);
		need_upd = (upd_stmts > 0 || upd_rows > 0) && !bms_is_member(bit, slot->updatedCols);

		if (need_sel || need_ins || need_upd)
			pgsc_record_column_op(MyDatabaseId,
								  slot->relid,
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
 * explicitly listed in slot->insertedCols.
 */
static void
pgsc_record_insert_defaults(const PgscLogicalSlot *slot,
							int64 ins_stmts, int64 ins_rows,
							TimestampTz now)
{
	Relation	rel = slot->rel;
	bool		opened_here = false;
	TupleDesc	tupdesc;

	if (ins_stmts <= 0 && ins_rows <= 0)
		return;

	if (rel == NULL)
	{
		rel = try_relation_open(slot->relid, AccessShareLock);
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
						  slot->insertedCols))
			continue;

		pgsc_record_column_op(MyDatabaseId, slot->relid, attr->attnum,
							  0, ins_stmts, 0, 0, ins_rows, 0, now);
	}

	if (opened_here)
		relation_close(rel, AccessShareLock);
}

/*
 * Record statement counts, row counts, and timestamps in a single pass for
 * one merged logical slot. Uses zero-allocation fast paths when only a single
 * operation bitmap is non-empty.
 */
static void
pgsc_record_slot(const PgscLogicalSlot *slot,
				 bool count_stmts,
				 int64 sel_rows, int64 ins_rows, int64 upd_rows,
				 TimestampTz now)
{
	bool		has_sel = !bms_is_empty(slot->selectedCols);
	bool		has_ins = !bms_is_empty(slot->insertedCols);
	bool		has_upd = !bms_is_empty(slot->updatedCols);
	int64		stmt_inc = count_stmts ? 1 : 0;

	/* Fast path 0: INSERT ... DEFAULT VALUES (all bitmaps empty) */
	if (!has_sel && !has_ins && !has_upd)
	{
		if (slot->need_defaults)
			pgsc_record_insert_defaults(slot, stmt_inc, ins_rows, now);
		return;
	}

	/* Fast path 1: pure SELECT (batched single-op pass, zero allocation) */
	if (has_sel && !has_ins && !has_upd && !slot->need_defaults)
	{
		bool		whole_row;

		if (stmt_inc == 0 && sel_rows <= 0)
			return;

		whole_row = pgsc_record_single_op_bms(MyDatabaseId, slot->relid,
											  slot->selectedCols,
											  PGSC_OP_SELECT,
											  stmt_inc, sel_rows, now);
		if (unlikely(whole_row))
			pgsc_record_whole_row(slot, stmt_inc, 0, 0, sel_rows, 0, 0, now);
		return;
	}

	/* Fast path 2: pure INSERT (batched single-op pass, zero allocation) */
	if (has_ins && !has_sel && !has_upd)
	{
		bool		whole_row;

		if (stmt_inc == 0 && ins_rows <= 0)
			return;

		whole_row = pgsc_record_single_op_bms(MyDatabaseId, slot->relid,
											  slot->insertedCols,
											  PGSC_OP_INSERT,
											  stmt_inc, ins_rows, now);
		if (unlikely(whole_row))
			pgsc_record_whole_row(slot, 0, stmt_inc, 0, 0, ins_rows, 0, now);
		else if (slot->need_defaults)
			pgsc_record_insert_defaults(slot, stmt_inc, ins_rows, now);
		return;
	}

	/* Fast path 3: pure UPDATE without reads (batched single-op pass) */
	if (has_upd && !has_sel && !has_ins && !slot->need_defaults)
	{
		bool		whole_row;

		if (stmt_inc == 0 && upd_rows <= 0)
			return;

		whole_row = pgsc_record_single_op_bms(MyDatabaseId, slot->relid,
											  slot->updatedCols,
											  PGSC_OP_UPDATE,
											  stmt_inc, upd_rows, now);
		if (unlikely(whole_row))
			pgsc_record_whole_row(slot, 0, 0, stmt_inc, 0, 0, upd_rows, now);
		return;
	}

	/*
	 * General path: 2+ bitmaps non-empty (e.g. UPDATE ... WHERE, ON CONFLICT,
	 * MERGE). Walks Bitmapset words directly without bms_union()/bms_free().
	 */
	{
		bool		wr_sel = false;
		bool		wr_ins = false;
		bool		wr_upd = false;

		pgsc_record_multi_op_bms(MyDatabaseId, slot->relid,
								 has_sel ? slot->selectedCols : NULL,
								 has_ins ? slot->insertedCols : NULL,
								 has_upd ? slot->updatedCols : NULL,
								 stmt_inc, sel_rows, ins_rows, upd_rows, now,
								 &wr_sel, &wr_ins, &wr_upd);

		if (unlikely(wr_sel || wr_ins || wr_upd))
			pgsc_record_whole_row(slot,
								  wr_sel ? stmt_inc : 0,
								  wr_ins ? stmt_inc : 0,
								  wr_upd ? stmt_inc : 0,
								  wr_sel ? sel_rows : 0,
								  wr_ins ? ins_rows : 0,
								  wr_upd ? upd_rows : 0,
								  now);

		if (slot->need_defaults && !wr_ins)
			pgsc_record_insert_defaults(slot, stmt_inc, ins_rows, now);
	}
}

/*
 * ExecutorRun hook: maintain nesting_level, snapshot per-table + leaf
 * partition counters before execution, and record merged statement counts
 * and row deltas in one pass after execution succeeds.
 */
static void
pgsc_ExecutorRun(QueryDesc *queryDesc,
				 ScanDirection direction,
				 uint64 count)
{
	int			my_nest_level = nesting_level;
	volatile bool is_worker = IsParallelWorker();
	volatile bool track_this;
	volatile bool was_executed = (queryDesc != NULL && queryDesc->already_executed);
	volatile bool need_snapshot = false;
	volatile bool set_worker_flag = false;
	volatile uint32 prev_worker_flag = 0;
	PgscRunFrame frame;

	if (direction == NoMovementScanDirection)
	{
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count);
		else
			standard_ExecutorRun(queryDesc, direction, count);
		return;
	}

	if (is_worker)
		track_this = pgsc_stats_registered && pgsc_get_leader_worker_track();
	else
		track_this = pgsc_enabled(my_nest_level);

	need_snapshot = pgsc_prepare_frame(&frame, queryDesc, track_this);
	if (need_snapshot)
		active_run_frame = &frame;

	if (!is_worker && queryDesc != NULL && queryDesc->plannedstmt != NULL &&
		queryDesc->plannedstmt->parallelModeNeeded)
	{
		prev_worker_flag = pgsc_set_worker_track(track_this);
		set_worker_flag = true;
	}

	nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorRun)
			prev_ExecutorRun(queryDesc, direction, count);
		else
			standard_ExecutorRun(queryDesc, direction, count);

		if (need_snapshot)
		{
			bool		first_run = (!was_executed && queryDesc->already_executed);

			pgsc_finish_frame(&frame, queryDesc, track_this, first_run, is_worker);
		}
	}
	PG_FINALLY();
	{
		nesting_level--;
		if (set_worker_flag)
			pgsc_restore_worker_track(prev_worker_flag);
		if (need_snapshot)
			active_run_frame = frame.prev;
		pgsc_cleanup_frame(&frame);
	}
	PG_END_TRY();
}

/*
 * ExecutorFinish hook: increment nesting_level so AFTER triggers are treated
 * as nested under track = 'top', and capture any rows produced by unconsumed
 * data-modifying CTEs finished in ExecPostprocessPlan().
 */
static void
pgsc_ExecutorFinish(QueryDesc *queryDesc)
{
	int			my_nest_level = nesting_level;
	volatile bool is_worker = IsParallelWorker();
	volatile bool track_this;
	volatile bool need_snapshot = false;
	PgscRunFrame frame;

	if (is_worker)
		track_this = pgsc_stats_registered && pgsc_get_leader_worker_track();
	else
		track_this = pgsc_enabled(my_nest_level);

	if (queryDesc != NULL &&
		queryDesc->plannedstmt != NULL &&
		queryDesc->plannedstmt->hasModifyingCTE)
	{
		need_snapshot = pgsc_prepare_frame(&frame, queryDesc, track_this);
		if (need_snapshot)
			active_run_frame = &frame;
	}

	nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorFinish)
			prev_ExecutorFinish(queryDesc);
		else
			standard_ExecutorFinish(queryDesc);

		if (need_snapshot)
			pgsc_finish_frame(&frame, queryDesc, track_this, false, is_worker);
	}
	PG_FINALLY();
	{
		nesting_level--;
		if (need_snapshot)
		{
			active_run_frame = frame.prev;
			pgsc_cleanup_frame(&frame);
		}
	}
	PG_END_TRY();
}

/*
 * Record per-column SELECT (COPY TO) or INSERT (COPY FROM) stats for a
 * relation-targeted CopyStmt after standard_ProcessUtility() succeeds.
 *
 * COPY (SELECT ...) TO has cstmt->relation == NULL and is tracked via
 * ExecutorRun_hook instead.
 */
static void
pgsc_record_copy(const CopyStmt *cstmt, Oid relid, uint64 nprocessed)
{
	Relation	rel;
	TupleDesc	tupdesc;
	int64		rows = (int64) nprocessed;
	TimestampTz now;

	if (cstmt == NULL || cstmt->relation == NULL || !OidIsValid(MyDatabaseId))
		return;

	if (!OidIsValid(relid))
		relid = RangeVarGetRelid(cstmt->relation, NoLock, true);
	if (!OidIsValid(relid))
		return;

	rel = try_relation_open(relid, AccessShareLock);
	if (rel == NULL)
		return;

	if (!pgsc_is_trackable_relkind(relid, rel->rd_rel->relkind))
	{
		relation_close(rel, AccessShareLock);
		return;
	}

	tupdesc = RelationGetDescr(rel);
	now = pgsc_track_timestamps ? GetCurrentStatementStartTimestamp() : 0;

	if (cstmt->attlist != NIL)
	{
		Bitmapset  *explicit_cols = NULL;
		ListCell   *lc;

		foreach(lc, cstmt->attlist)
		{
			const char *colname = strVal(lfirst(lc));

			for (int i = 0; i < tupdesc->natts; i++)
			{
				Form_pg_attribute attr = TupleDescAttr(tupdesc, i);

				if (attr->attisdropped)
					continue;

				if (strcmp(NameStr(attr->attname), colname) == 0)
				{
					int			bit = attr->attnum - FirstLowInvalidHeapAttributeNumber;

					if (!bms_is_member(bit, explicit_cols))
					{
						explicit_cols = bms_add_member(explicit_cols, bit);

						if (cstmt->is_from)
							pgsc_record_column_op(MyDatabaseId, relid, attr->attnum,
												  0, 1, 0, 0, rows, 0, now);
						else
							pgsc_record_column_op(MyDatabaseId, relid, attr->attnum,
												  1, 0, 0, rows, 0, 0, now);
					}
					break;
				}
			}
		}

		/* Credit DEFAULT / IDENTITY / GENERATED STORED columns on COPY FROM */
		if (cstmt->is_from && pgsc_track_defaults)
		{
			for (int i = 0; i < tupdesc->natts; i++)
			{
				Form_pg_attribute attr = TupleDescAttr(tupdesc, i);
				int			bit;

				if (attr->attisdropped)
					continue;
				if (attr->attgenerated == ATTRIBUTE_GENERATED_VIRTUAL)
					continue;
				if (!attr->atthasdef && attr->attidentity == '\0')
					continue;

				bit = attr->attnum - FirstLowInvalidHeapAttributeNumber;
				if (bms_is_member(bit, explicit_cols))
					continue;

				pgsc_record_column_op(MyDatabaseId, relid, attr->attnum,
									  0, 1, 0, 0, rows, 0, now);
			}
		}

		bms_free(explicit_cols);
	}
	else
	{
		/*
		 * No explicit column list: COPY FROM/TO operates on all non-generated
		 * user columns; on COPY FROM with track_defaults = on, also credit
		 * GENERATED ... STORED columns populated automatically.
		 */
		for (int i = 0; i < tupdesc->natts; i++)
		{
			Form_pg_attribute attr = TupleDescAttr(tupdesc, i);

			if (attr->attisdropped)
				continue;

			if (cstmt->is_from)
			{
				if (attr->attgenerated == ATTRIBUTE_GENERATED_VIRTUAL)
					continue;
				if (attr->attgenerated == ATTRIBUTE_GENERATED_STORED &&
					!pgsc_track_defaults)
					continue;

				pgsc_record_column_op(MyDatabaseId, relid, attr->attnum,
									  0, 1, 0, 0, rows, 0, now);
			}
			else
			{
				/* COPY table TO skips generated columns unless named in attlist */
				if (attr->attgenerated != '\0')
					continue;

				pgsc_record_column_op(MyDatabaseId, relid, attr->attnum,
									  1, 0, 0, rows, 0, 0, now);
			}
		}
	}

	relation_close(rel, AccessShareLock);
}

/*
 * ProcessUtility hook: increment nesting_level so statements inside CALL
 * procedures and DO blocks are treated as nested under track = 'top', and
 * track relation-targeted COPY FROM / COPY TO statements.
 */
static void
pgsc_ProcessUtility(PlannedStmt *pstmt,
					const char *queryString,
					bool readOnlyTree,
					ProcessUtilityContext context,
					ParamListInfo params,
					QueryEnvironment *queryEnv,
					DestReceiver *dest,
					QueryCompletion *qc)
{
	int			my_nest_level = nesting_level;
	volatile bool track_this = pgsc_enabled(my_nest_level);
	volatile bool is_copy_rel = false;
	volatile bool bump_nesting = true;
	volatile Oid copy_relid = InvalidOid;
	const CopyStmt *volatile cstmt = NULL;

	if (pstmt != NULL && pstmt->utilityStmt != NULL)
	{
		switch (nodeTag(pstmt->utilityStmt))
		{
			case T_CopyStmt:
				cstmt = (const CopyStmt *) pstmt->utilityStmt;
				if (cstmt->relation != NULL)
				{
					is_copy_rel = true;
					/*
					 * Pre-resolve relation OID before standard_ProcessUtility
					 * so triggers modifying search_path or renaming the table
					 * cannot redirect attribution afterwards.
					 */
					if (track_this && !IsParallelWorker())
						copy_relid = RangeVarGetRelid(cstmt->relation, NoLock, true);
				}
				else
				{
					/*
					 * COPY (SELECT ...) TO runs its query via ExecutorRun_hook;
					 * keep nesting_level unchanged so track = 'top' tracks it.
					 */
					bump_nesting = false;
				}
				break;

			case T_ExecuteStmt:
			case T_FetchStmt:
			case T_CreateTableAsStmt:
			case T_RefreshMatViewStmt:
			case T_ExplainStmt:
				/*
				 * Utility statements that directly execute a top-level query
				 * through ExecutorRun_hook keep the caller's nesting_level so
				 * track = 'top' tracks them (plain EXPLAIN is filtered by
				 * EXEC_FLAG_EXPLAIN_ONLY in pgsc_prepare_frame).
				 */
				bump_nesting = false;
				break;

			default:
				break;
		}
	}

	if (bump_nesting)
		nesting_level++;
	PG_TRY();
	{
		if (prev_ProcessUtility)
			prev_ProcessUtility(pstmt, queryString, readOnlyTree,
								context, params, queryEnv, dest, qc);
		else
			standard_ProcessUtility(pstmt, queryString, readOnlyTree,
									context, params, queryEnv, dest, qc);

		if (is_copy_rel && track_this && !IsParallelWorker())
			pgsc_record_copy(cstmt, copy_relid, (qc != NULL) ? qc->nprocessed : 0);
	}
	PG_FINALLY();
	{
		if (bump_nesting)
			nesting_level--;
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

	if (classId == DatabaseRelationId)
	{
		pgsc_note_database_drop();
		return;
	}

	if (classId != RelationRelationId || !OidIsValid(MyDatabaseId))
		return;

	/* Fast lock-free exit if no column stats exist at all */
	if (!pgsc_has_any_entries_fast())
		return;

	if (subId > 0)
	{
		/* Single column dropped (ALTER TABLE ... DROP COLUMN) */
		pgsc_drop_column_stat_transactional(MyDatabaseId,
											objectId,
											(AttrNumber) subId);
	}
	else if (subId == 0)
	{
		/*
		 * Use a single RELOID syscache lookup instead of try_relation_open()
		 * so DROP SCHEMA ... CASCADE skips indexes, sequences, TOAST tables,
		 * and views cheaply without opening relations.
		 */
		HeapTuple	tp = SearchSysCache1(RELOID, ObjectIdGetDatum(objectId));

		if (HeapTupleIsValid(tp))
		{
			Form_pg_class cls = (Form_pg_class) GETSTRUCT(tp);
			char		relkind = cls->relkind;
			int			natts = cls->relnatts;

			ReleaseSysCache(tp);

			if (relkind == RELKIND_RELATION ||
				relkind == RELKIND_PARTITIONED_TABLE)
			{
				for (AttrNumber attnum = 1; attnum <= natts; attnum++)
					pgsc_drop_column_stat_transactional(MyDatabaseId,
														objectId,
														attnum);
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
#define PGSC_COLS 12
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

	/*
	 * If relid or attnum is supplied without dbid, default to MyDatabaseId so
	 * callers cannot accidentally drop matching OIDs/attnums in other DBs.
	 */
	if (!has_db && (has_rel || has_att))
	{
		has_db = true;
		dboid = MyDatabaseId;
	}

	pgsc_reset_stats(dboid, relid, attnum, has_db, has_rel, has_att);

	PG_RETURN_VOID();
}

/*
 * SQL function: pg_stat_columns_info()
 */
Datum
pg_stat_columns_info(PG_FUNCTION_ARGS)
{
#define PGSC_INFO_COLS 5
	TupleDesc	tupdesc;
	Datum		values[PGSC_INFO_COLS];
	bool		nulls[PGSC_INFO_COLS];
	TimestampTz reset_ts;

	if (!pgsc_stats_registered)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("pg_stat_columns must be loaded via \"shared_preload_libraries\"")));

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	memset(values, 0, sizeof(values));
	memset(nulls, 0, sizeof(nulls));

	values[0] = Int64GetDatum((int64) pgsc_get_entry_count());
	values[1] = Int32GetDatum(pgsc_max);
	values[2] = Int64GetDatum((int64) pgsc_get_skipped_count());

	reset_ts = pgsc_get_stats_reset();
	if (reset_ts != 0)
		values[3] = TimestampTzGetDatum(reset_ts);
	else
		nulls[3] = true;

	values[4] = Int32GetDatum((int32) PGSTAT_KIND_COLUMNS);

	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
#undef PGSC_INFO_COLS
}
