/* pg_stat_columns--0.9.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION pg_stat_columns" to load this file. \quit

-- Raw set-returning function over PostgreSQL's shared cumulative stats hash
CREATE FUNCTION pg_stat_columns(
    IN show_all_dbs boolean DEFAULT false,
    OUT dbid oid,
    OUT relid oid,
    OUT attnum int2,
    OUT select_count int8,
    OUT insert_count int8,
    OUT update_count int8,
    OUT select_rows int8,
    OUT insert_rows int8,
    OUT update_rows int8,
    OUT last_select timestamptz,
    OUT last_insert timestamptz,
    OUT last_update timestamptz,
    OUT stats_reset timestamptz
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pg_stat_columns'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- Current-database human-readable view (user tables only)
CREATE VIEW pg_stat_columns AS
SELECT
    s.relid,
    n.nspname AS schemaname,
    c.relname,
    s.attnum,
    a.attname,
    s.select_count,
    s.insert_count,
    s.update_count,
    s.select_rows,
    s.insert_rows,
    s.update_rows,
    s.last_select,
    s.last_insert,
    s.last_update,
    s.stats_reset
FROM pg_stat_columns(false) AS s
LEFT JOIN pg_catalog.pg_class AS c ON c.oid = s.relid
LEFT JOIN pg_catalog.pg_namespace AS n ON n.oid = c.relnamespace
LEFT JOIN pg_catalog.pg_attribute AS a
    ON a.attrelid = s.relid AND a.attnum = s.attnum;

-- Cluster-wide view (requires pg_read_all_stats)
CREATE VIEW pg_stat_columns_all AS
SELECT
    s.dbid,
    d.datname,
    s.relid,
    s.attnum,
    s.select_count,
    s.insert_count,
    s.update_count,
    s.select_rows,
    s.insert_rows,
    s.update_rows,
    s.last_select,
    s.last_insert,
    s.last_update,
    s.stats_reset
FROM pg_stat_columns(true) AS s
LEFT JOIN pg_catalog.pg_database AS d ON d.oid = s.dbid;

-- Reset statistics (all, per database, per table, or per column)
CREATE FUNCTION pg_stat_columns_reset(
    dbid oid DEFAULT NULL,
    relid oid DEFAULT NULL,
    attnum int2 DEFAULT NULL
)
RETURNS void
AS 'MODULE_PATHNAME', 'pg_stat_columns_reset'
LANGUAGE C VOLATILE PARALLEL SAFE;

-- Extension stats summary
CREATE FUNCTION pg_stat_columns_info(
    OUT entry_count int8,
    OUT max_entries int4,
    OUT stats_kind int4
)
RETURNS record
AS 'MODULE_PATHNAME', 'pg_stat_columns_info'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- Permissions (matching pg_stat_statements / pg_stat_plans)
GRANT SELECT ON pg_stat_columns TO PUBLIC;
GRANT SELECT ON pg_stat_columns_all TO pg_read_all_stats;
GRANT EXECUTE ON FUNCTION pg_stat_columns_info() TO PUBLIC;
REVOKE ALL ON FUNCTION pg_stat_columns_reset(oid, oid, int2) FROM PUBLIC;
