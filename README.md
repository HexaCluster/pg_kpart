# pg_kpart

A PostgreSQL extension that **rejects queries which would scan every partition
of a partitioned table without a usable predicate on the partition key**. It
prevents accidental full-hierarchy scans caused by missing `WHERE`/`JOIN`
conditions on the partition key.

## How it works

`pg_kpart` installs an `ExecutorStart_hook` (and a `planner_hook`, see
`pg_kpart.check_mode`). When a query starts, after initial partition pruning,
the whole executor tree is walked and every scan of a leaf partition is
attributed to the partitioned table referenced in the query it comes from.
For each referenced partitioned table:

* If its partitions sit below an `Append` / `MergeAppend` that still has
  pruning to do during execution (e.g. the partition key compared to a value
  coming from the outer side of a nested loop), the key **is** used and the
  query is allowed.
* Otherwise, if the number of scanned leaf partitions equals the *total*
  number of leaf partitions of the table, no pruning happened: the
  partition key was not restricted, and the configured message is raised.

Because the check runs at executor startup, the partitions removed by
initial pruning with the actual parameter values are taken into account:
a prepared statement `WHERE logdate > $1` run with a generic plan is
accepted when `$1` prunes some partitions and rejected when it matches all
of them. A cached plan is checked at each execution.

With `pg_kpart.check_mode = planner`, the check is done instead when the
query is planned, on the plan tree: any run-time pruning information on an
`Append` / `MergeAppend` is then enough for the query to be allowed, and a
cached plan is only checked when it is (re)planned.

Since the whole plan tree is walked, partitionwise join and aggregation plans
(`enable_partitionwise_join`, `enable_partitionwise_aggregate`), where the
partition scans sit below a join or an aggregate, are checked too. Each
reference to a partitioned table is checked on its own: in a self-join, both
sides must restrict the partition key.

A predicate that prunes only *some* partitions (e.g. a range on the key
spanning a few partitions) leaves fewer leaves than the total and is accepted.

## Build & install

Requires the PostgreSQL server development files (`pg_config` on `PATH`).

```sh
make
make install      # may need sudo
```

The functional part is a planner hook installed at library load, so the
library must be **preloaded**. Add to `postgresql.conf` (cluster-wide):

```
shared_preload_libraries = 'pg_kpart'   # then restart
```

or per-session / per-database without a restart:

```
session_preload_libraries = 'pg_kpart'
-- or:  ALTER DATABASE mydb SET session_preload_libraries = 'pg_kpart';
```

The `CREATE EXTENSION` step is only needed for the `pg_kpart_check()`
function (see [Checking queries without running them](#checking-queries-without-running-them));
the check itself only requires the library to be loaded. An existing
installation is upgraded with `ALTER EXTENSION pg_kpart UPDATE TO '2.1';`.

## Configuration (GUCs)

| GUC | Default | Description |
|-----|---------|-------------|
| `pg_kpart.enabled` | `on` | Master switch. |
| `pg_kpart.ignore_default_partition` | `off` | When `on`, default partitions are not counted, neither as scanned nor in the total. See [Default partitions](#default-partitions). |
| `pg_kpart.message_level` | `error` | `error`, `warning`, `notice`, `log`, … Use `warning` to audit before enforcing. |
| `pg_kpart.check_mode` | `executor` | `executor`: check at executor startup, after initial partition pruning, at each execution. `planner`: check when the query is planned (behavior of version 2.0). |
| `pg_kpart.min_partitions` | `2` | Only check tables with at least this many leaf partitions. |
| `pg_kpart.max_scan_ratio` | `1` | Report a query that scans at least this fraction (`0` to `1`) of the leaf partitions of a table, not only all of them. `1` = only full scans. See [Reporting scans of most partitions](#reporting-scans-of-most-partitions). |
| `pg_kpart.check_superuser` | `off` | When `off`, superusers bypass the check. |
| `pg_kpart.explain_message_level` | `warning` | Level used for an `EXPLAIN` without `ANALYZE`, which does not run the query, when lower than `pg_kpart.message_level`: by default the plan is displayed with a warning. Set to `error` to make `EXPLAIN` fail as the query would. |
| `pg_kpart.exempt_roles` | _(empty)_ | Comma-separated roles whose members (directly or through other roles) are exempt from the check. Superuser status alone does not exempt. Unknown roles are ignored. See [Exemptions](#exemptions). |
| `pg_kpart.exempt_applications` | _(empty)_ | Comma-separated `application_name` values exempt from the check. An item ending with `*` is a prefix (`etl*`); otherwise the match is exact. Case-sensitive. |
| `pg_kpart.blacklisted` | _(empty)_ | Comma-separated partitioned tables the check applies to, **and their sub-partitions**. When set, only these tables are checked and `pg_kpart.whitelisted` is ignored. Empty = all partitioned tables. |
| `pg_kpart.whitelisted` | _(empty)_ | Comma-separated partitioned tables exempt from the check, **and their sub-partitions**. Ignored when `pg_kpart.blacklisted` is set. |
| `pg_kpart.nouser_change` | `off` | When `on`, disallow non superuser roles to mofidy the settings of the pg_kpart extension. |
| `pg_kpart.deny_partition_creation` | _(empty)_ | Comma-separated time-of-day windows (`HH:MM[:SS]-HH:MM[:SS]`) during which creating a partition is forbidden. Empty = no restriction. See [Forbidding partition creation at given hours](#forbidding-partition-creation-at-given-hours). |
| `pg_kpart.deny_partition_creation_lock_timeout` | `0` | Soft mode for the windows: when greater than 0, a partition creation inside a window is allowed with a `NOTICE`, and `lock_timeout` is limited to this value (in ms by default, units accepted) for the statement. `0` = reject. See [Soft mode](#soft-mode-bounded-lock-waits-instead-of-rejection). |

Names may be schema-qualified (`schema.table`); unqualified names are resolved
through the current `search_path`. Listing a partitioned table also covers any
sub-partitioned tables beneath it, so a sub-partition queried directly is
matched when one of its ancestors is listed. Membership is decided from the
partitioned table referenced in the query.

```sql
-- only police these two tables (and their sub-partitions)
ALTER SYSTEM SET pg_kpart.blacklisted = 'public.measurement, public.orders';

-- alternatively: police everything except a few audit tables
ALTER SYSTEM SET pg_kpart.whitelisted = 'public.audit_log';
SELECT pg_reload_conf();
```

```sql
-- roll out in audit mode first
ALTER SYSTEM SET pg_kpart.message_level = 'warning';
SELECT pg_reload_conf();
```

## Behavior

```sql
-- partition key is logdate
SELECT * FROM measurement WHERE city_id = 5;          -- ERROR: would scan all N partitions
SELECT * FROM measurement WHERE logdate = '2024-03-01';  -- OK (pruned to 1)
SELECT * FROM measurement WHERE logdate >= '2024-06-01'; -- OK (key restricted)
SELECT * FROM measurement WHERE logdate = $1;         -- OK (run-time pruning)
```
If table `m_2025` is a partition of table `measurement` and have sub-partioning too,
a full scan on `m_2025` will report an error.
```sql
SELECT * FROM m_2025 WHERE logdate = '2025-03-01';  -- OK (pruned to 1 sub-partition)
SELECT * FROM m_2025 WHERE logdate >= '2025-01-01' AND logdate < '2026-01-01'; -- ERROR: would scan all N sub-partitions
```

The error tells which partition key to restrict, as defined on the table
(columns and expressions):

```
ERROR:  query on partitioned table "measurement" would scan all 4 partitions
DETAIL:  No partition pruning is possible because the query does not restrict the partition key.
HINT:  Add a condition on the partition key RANGE (logdate), or set pg_kpart.enabled = off to bypass this check.
```

Violations use the custom SQLSTATE `FS001`, so applications can trap them:

```sql
DO $$
BEGIN
  PERFORM count(*) FROM measurement;
EXCEPTION WHEN SQLSTATE 'FS001' THEN
  RAISE NOTICE 'caught a full-partition-scan attempt';
END $$;
```

## Reporting scans of most partitions

By default only a scan of *all* the leaf partitions is reported, so a
predicate that excludes a single partition out of hundreds is accepted.
`pg_kpart.max_scan_ratio` lowers the bar: a query that scans at least this
fraction of the leaf partitions is reported too.

```sql
SET pg_kpart.max_scan_ratio = 0.8;
-- 200 partitions
SELECT * FROM measurement WHERE logdate >= '2010-01-01';  -- 190 scanned: ERROR
SELECT * FROM measurement WHERE logdate >= '2025-01-01';  --  12 scanned: OK
```

```
ERROR:  query on partitioned table "measurement" would scan 190 of its 200 partitions
DETAIL:  The query scans at least the fraction 0.8 of the partitions set by pg_kpart.max_scan_ratio.
HINT:  Restrict the partition key RANGE (logdate) further, or set pg_kpart.enabled = off to bypass this check.
```

The ratio is compared to the partitions remaining after pruning, at
executor startup (or at planning with `pg_kpart.check_mode = planner`); a
scan of a single partition is never reported, and `pg_kpart.min_partitions`
still applies. As for a full scan, a table whose partitions are subject to
pruning during execution is not reported.

## Default partitions

A range or list partitioned table with a `DEFAULT` partition makes a
predicate that only excludes the default partition look like a restriction
of the partition key: it is pruned, so not every partition is scanned and
the query is accepted, although it reads all the "real" partitions.

```sql
-- measurement has partitions for 2024, 2025, 2026 and a DEFAULT partition
SELECT * FROM measurement WHERE logdate >= '2024-01-01' AND logdate < '2027-01-01';
```

With `pg_kpart.ignore_default_partition = on`, default partitions are left
out of the count, both from the partitions scanned and from the total, so
this query is reported:

```
ERROR:  query on partitioned table "measurement" would scan all 3 non-default partitions
DETAIL:  The query does not restrict the partition key enough to prune any partition other than a default partition, which is not counted with pg_kpart.ignore_default_partition.
```

This applies to the default partition at every level of sub-partitioning; a
default partition that is itself partitioned is left out with all the
partitions below it. It combines with `pg_kpart.max_scan_ratio`, which is then
applied to the non-default partitions, and `pg_kpart.min_partitions` is
compared to the number of non-default partitions. A query that scans only a
default partition is never reported.

## Forbidding partition creation at given hours

Creating or attaching a partition takes a lock on the parent partitioned
table, which can disturb a busy application. `pg_kpart.deny_partition_creation`
forbids it during the given time-of-day windows, for example during business
hours:

```sql
ALTER SYSTEM SET pg_kpart.deny_partition_creation = '08:00-20:00';
SELECT pg_reload_conf();
```

* Several windows can be given, separated by commas:
  `'08:00-12:00, 14:00-18:30'`. Seconds are optional (`'07:59:30-20:00'`).
* Each window includes its start and excludes its end: with `08:00-20:00`,
  creation is refused from 08:00:00 up to 19:59:59 and allowed again at 20:00.
  `24:00` may be used as the end of a window.
* A window whose start is after its end wraps around midnight:
  `'22:00-06:00'` forbids creation during the night.
* The time is the server clock read in **`log_timezone`**, not in the session
  `TimeZone`, so that a user cannot get around the rule with `SET TimeZone`.
* Invalid values are rejected when set.

The following statements are refused inside a window, whatever the role,
**superusers included** (`pg_kpart.check_superuser` does not apply here):

* `CREATE TABLE ... PARTITION OF ...` (and `CREATE FOREIGN TABLE ... PARTITION OF`),
* `ALTER TABLE ... ATTACH PARTITION ...`.

This also covers statements run from functions, procedures or tools such as
pg_partman. Other DDL is not affected: creating a partitioned table
(`PARTITION BY`), `DETACH PARTITION`, `ALTER INDEX ... ATTACH PARTITION`.
`pg_upgrade` (binary upgrade mode) is never blocked, but a `pg_restore` that
recreates partitions during a window is.

The error uses the custom SQLSTATE `FS002`:

```
ERROR:  creation of partition "m_2027" of table "measurement" is not allowed at this time
DETAIL:  Partition creation is forbidden between 08:00 and 20:00 by pg_kpart.deny_partition_creation; current time is 10:42:07 in time zone "Europe/Paris".
HINT:  Retry outside of the forbidden time window.
```

Like the other settings, the GUC is `USERSET` unless `pg_kpart.nouser_change`
is enabled, in which case only a superuser can change or clear it.

### Soft mode: bounded lock waits instead of rejection

What hurts during busy hours is less the partition creation itself than
its lock request on the parent table: while it waits behind a long query,
every new query on the table queues behind it. With
`pg_kpart.deny_partition_creation_lock_timeout`, a partition creation
inside a window is no longer rejected, but it may only wait that long for
its locks:

```sql
ALTER SYSTEM SET pg_kpart.deny_partition_creation = '08:00-20:00';
ALTER SYSTEM SET pg_kpart.deny_partition_creation_lock_timeout = '500ms';
SELECT pg_reload_conf();
```

```
NOTICE:  creating partition "m_2027" of table "measurement" during a restricted time window
DETAIL:  Partition creation is restricted between 08:00 and 20:00 by pg_kpart.deny_partition_creation; current time is 10:42:07 in time zone "Europe/Paris". Lock waits are limited to 500 ms by pg_kpart.deny_partition_creation_lock_timeout.
```

If the locks cannot be obtained in time, the statement fails with the
usual `canceling statement due to lock timeout` error (SQLSTATE `55P03`)
and can be retried, by pg_partman's next run for example.

* `lock_timeout` is limited for the duration of the statement only, then
  restored, also when the statement fails. A lower `lock_timeout` already
  in effect is kept.
* It applies to every lock the statement waits for, not only the one on the
  parent table.
* Outside the windows, nothing changes; with `0` (the default), statements
  inside a window are rejected as described above.

## Exemptions

Some workloads legitimately read whole partitioned tables: nightly batches,
ETL, reporting. Rather than turning the check off for them with
`pg_kpart.enabled`, they can be exempted by role or by application name:

```
pg_kpart.exempt_roles = 'batch, reporting'
pg_kpart.exempt_applications = 'etl*, pg_dump'
```

* A role is exempt when the current user is a member of one of the listed
  roles, directly or through other roles (`SET ROLE` and `SECURITY DEFINER`
  functions are taken into account, as the current user changes). A
  superuser is exempt only if it really is a member of one of them.
* `application_name` is compared to each item: exactly, or as a prefix when
  the item ends with `*`. The comparison is case-sensitive.
* Exemptions apply to the full-scan check only, not to
  `pg_kpart.deny_partition_creation` nor to `pg_kpart_check()`.
* `application_name` is set by the client: an application exemption is a
  convenience, not a security control. When `pg_kpart.nouser_change` is on,
  only superusers can change the two lists.

## Checking queries without running them

`pg_kpart_check(query text)` plans a query without executing it and
returns one row per partitioned table that would be reported. No row means
the query passes. It is meant to validate application queries, in a CI job
for example, and requires `CREATE EXTENSION pg_kpart`.

```sql
SELECT * FROM pg_kpart_check('SELECT count(*) FROM measurement');
```
```
  relation   | scanned_partitions | total_partitions | default_excluded |  partition_key  |                               message
-------------+--------------------+------------------+------------------+-----------------+----------------------------------------------------------------------
 measurement |                  4 |                4 | f                | RANGE (logdate) | query on partitioned table "measurement" would scan all 4 partitions
```

* Every table that would be reported is returned, not only the first one.
* `SELECT`, `INSERT`, `UPDATE`, `DELETE` and `MERGE` are accepted, one
  statement per call; they are planned, never executed. Other statements
  raise an error.
* Parameters (`$1`, ...) are allowed, their types are inferred from the
  query. Without values the check is done on the plan: a parameter compared
  to the partition key allows run-time pruning and the table is accepted.
* `pg_kpart.blacklisted` / `whitelisted`, `min_partitions`,
  `max_scan_ratio` and `ignore_default_partition` apply. `pg_kpart.enabled`,
  `message_level` and the superuser exemption do not: the function always
  checks and never raises the pg_kpart error itself.
* As for `EXPLAIN`, the caller must have the privileges needed to run the
  query, otherwise a permission error is raised. Planning takes the same
  locks as `EXPLAIN` and may evaluate immutable functions.

## Notes & limitations

* A predicate that happens to match *all* partitions (e.g. `logdate > '1900-01-01'`)
  is treated as a full scan and rejected - it is one, in practice.
* The check also covers `UPDATE`/`DELETE` and `EXPLAIN`, since those go
  through the planner and the executor startup too. An `EXPLAIN` without
  `ANALYZE` does not run the query, so it is reported at
  `pg_kpart.explain_message_level` (`warning` by default) and the plan is
  still displayed, which helps to see why no pruning happens. `EXPLAIN
  ANALYZE` runs the query and is reported at `pg_kpart.message_level`. If
  `EXPLAIN` is used to validate queries, in a CI job for example, set
  `pg_kpart.explain_message_level = error`.
* `COPY <partitioned table> TO`, available from PostgreSQL 19, reads all the
  partitions and is reported in the same way. Use
  `COPY (SELECT ... WHERE <partition key condition>) TO` instead.
* In parallel queries the check is done by the leader only.
* The check is a guardrail, not a hard barrier. `pg_kpart.enabled` and
  `pg_kpart.message_level` are `USERSET` GUCs, so any role can run
  `SET pg_kpart.enabled = off` (or lower the message level) to bypass
  enforcement for its own session. Treat it as protection against accidental
  full scans, not as a security control against deliberate ones. If you want
  to disallow non superuser roles to mofidy the pg_kpart settings, enable
  `pg_kpart.nouser_change`.
* With `pg_kpart.check_mode = planner`, enforcement happens at plan time,
  inside the planner hook. A prepared statement or cached generic plan is
  checked only when it is actually (re)planned; repeated `EXECUTE` of an
  already-cached full-scan plan will not re-trigger the check. With the
  default `executor` mode, every execution is checked.
* Tested on PostgreSQL >= 14.

## Authors

- Gilles Darold

## License

This extension is free software distributed under the PostgreSQL License.

    Copyright (c) 2026 HexaCluster Corp

