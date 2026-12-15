/*-------------------------------------------------------------------------
 *
 * pg_stat_columns.h
 *		Shared definitions for pg_stat_columns (PostgreSQL 18+).
 *
 * Tracks per-column SELECT, INSERT, and UPDATE statement counts,
 * actual selected/inserted/updated row counts, and last-seen timestamps
 * for user tables using PostgreSQL's Custom Cumulative Statistics API
 * (pgstat_register_kind).
 *
 * Note: Per PostgreSQL header convention, callers must include "postgres.h"
 * before including this header.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PG_STAT_COLUMNS_H
#define PG_STAT_COLUMNS_H

#include "access/attnum.h"
#include "datatype/timestamp.h"
#include "nodes/bitmapset.h"
#include "pgstat.h"
#include "utils/pgstat_internal.h"
#include "utils/pgstat_kind.h"

/*
 * Custom cumulative stats kind ID.
 *
 * Uses PGSTAT_KIND_EXPERIMENTAL (24) during development. Before publishing a
 * release, reserve a dedicated ID in [25, 32] on
 * https://wiki.postgresql.org/wiki/CustomCumulativeStats.
 */
#define PGSTAT_KIND_COLUMNS		PGSTAT_KIND_EXPERIMENTAL

#define PGSC_VERSION			"0.9"

/* Tracking scope GUC values (mirrors pg_stat_plans / pg_stat_statements) */
typedef enum PgscTrackLevel
{
	PGSC_TRACK_NONE = 0,		/* track no statements */
	PGSC_TRACK_TOP,				/* track only top-level statements */
	PGSC_TRACK_ALL,				/* track top-level and nested statements */
} PgscTrackLevel;

/*
 * Cumulative counters persisted per (dboid, relid, attnum).
 */
typedef struct PgStat_ColumnStats
{
	PgStat_Counter select_count;
	PgStat_Counter insert_count;
	PgStat_Counter update_count;
	PgStat_Counter select_rows;
	PgStat_Counter insert_rows;
	PgStat_Counter update_rows;
	TimestampTz last_select;
	TimestampTz last_insert;
	TimestampTz last_update;
} PgStat_ColumnStats;

/*
 * Shared-memory entry body pointed to by PgStatShared_HashEntry->body.
 * Must start with PgStatShared_Common.
 */
typedef struct PgStatShared_Column
{
	PgStatShared_Common header;
	PgStat_ColumnStats stats;
} PgStatShared_Column;

/*
 * Backend-local pending accumulator flushed on pgstat_report_stat().
 */
typedef struct PgStat_ColumnPending
{
	PgStat_Counter select_count;
	PgStat_Counter insert_count;
	PgStat_Counter update_count;
	PgStat_Counter select_rows;
	PgStat_Counter insert_rows;
	PgStat_Counter update_rows;
	TimestampTz last_select;
	TimestampTz last_insert;
	TimestampTz last_update;
} PgStat_ColumnPending;

/*
 * Snapshot record returned by pgsc_collect_stats() after releasing dshash locks.
 */
typedef struct PgStat_ColumnSnapshotEntry
{
	Oid			dboid;
	Oid			relid;
	AttrNumber	attnum;
	PgStat_ColumnStats stats;
} PgStat_ColumnSnapshotEntry;

/*
 * Pack/unpack (Oid relid, AttrNumber attnum) losslessly into PostgreSQL 18+'s
 * 64-bit PgStat_HashKey.objid.
 */
static inline uint64
pgsc_pack_objid(Oid relid, AttrNumber attnum)
{
	return (((uint64) relid) << 16) | ((uint64) (uint16) attnum);
}

static inline Oid
pgsc_unpack_relid(uint64 objid)
{
	return (Oid) (objid >> 16);
}

static inline AttrNumber
pgsc_unpack_attnum(uint64 objid)
{
	return (AttrNumber) (uint16) (objid & 0xFFFF);
}

/* Single-operation tag for pgsc_record_single_op_bms() */
typedef enum PgscSingleOp
{
	PGSC_OP_SELECT = 0,
	PGSC_OP_INSERT,
	PGSC_OP_UPDATE,
} PgscSingleOp;

/* GUC defined in pg_stat_columns.c */
extern int	pgsc_max;

/* Stats subsystem functions in pg_stat_columns_stats.c */
extern void pgsc_register_stats_kind(void);
extern void pgsc_record_column_op(Oid dboid, Oid relid, AttrNumber attnum,
								  int64 sel_stmts, int64 ins_stmts, int64 upd_stmts,
								  int64 sel_rows, int64 ins_rows, int64 upd_rows,
								  TimestampTz now);
extern bool pgsc_record_single_op_bms(Oid dboid, Oid relid,
									  const Bitmapset *cols,
									  PgscSingleOp op,
									  int64 stmts, int64 rows,
									  TimestampTz now);
extern void pgsc_record_multi_op_bms(Oid dboid, Oid relid,
									 const Bitmapset *sel_cols,
									 const Bitmapset *ins_cols,
									 const Bitmapset *upd_cols,
									 int64 stmt_inc,
									 int64 sel_rows, int64 ins_rows, int64 upd_rows,
									 TimestampTz now,
									 bool *wr_sel, bool *wr_ins, bool *wr_upd);
extern void pgsc_drop_column_stat_transactional(Oid dboid, Oid relid, AttrNumber attnum);
extern void pgsc_note_database_drop(void);
extern void pgsc_reset_stats(Oid dboid, Oid relid, AttrNumber attnum,
							 bool has_db, bool has_rel, bool has_att);
extern void pgsc_collect_stats(Oid filter_dboid, bool show_all_dbs,
							   PgStat_ColumnSnapshotEntry **out_entries,
							   int *out_count);
extern bool pgsc_has_any_entries_fast(void);
extern uint64 pgsc_get_entry_count(void);
extern uint64 pgsc_get_skipped_count(void);
extern TimestampTz pgsc_get_stats_reset(void);
extern uint32 pgsc_set_worker_track(bool track_this);
extern void pgsc_restore_worker_track(uint32 prev_val);
extern bool pgsc_get_leader_worker_track(void);

#endif							/* PG_STAT_COLUMNS_H */
