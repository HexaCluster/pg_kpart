-- complain if script is sourced in psql rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION pg_kpart UPDATE TO '2.1'" to load this file. \quit

-- Plan a query without executing it and return the partitioned tables
-- that pg_kpart would report. No row means the query passes the check.
CREATE FUNCTION pg_kpart_check(query text)
RETURNS TABLE (
    relation           regclass,
    scanned_partitions integer,
    total_partitions   integer,
    default_excluded   boolean,
    partition_key      text,
    message            text
)
AS 'MODULE_PATHNAME', 'pg_kpart_check'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

COMMENT ON FUNCTION pg_kpart_check(text) IS
'Plan a query without executing it and return the partitioned tables that pg_kpart would report';
