-- pg_kpart regression test
-- Run against a server started with: session_preload_libraries = 'pg_kpart'
-- The test role here is assumed to be a superuser, so we enable the check for
-- superusers. In production with non-superusers this is not needed.

CREATE EXTENSION IF NOT EXISTS pg_kpart;

SET pg_kpart.check_superuser = on;
SET pg_kpart.message_level = error;
SET pg_kpart.min_partitions = 2;

-- ========================================================================
-- RANGE partitioning (with a multi-level sub-partition)
-- ========================================================================
CREATE TABLE measurement (city_id int, logdate date, peaktemp int)
  PARTITION BY RANGE (logdate);
CREATE TABLE m_2024 PARTITION OF measurement
  FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE m_2025 PARTITION OF measurement
  FOR VALUES FROM ('2025-01-01') TO ('2026-01-01')
  PARTITION BY RANGE (logdate);
CREATE TABLE m_2025_h1 PARTITION OF m_2025
  FOR VALUES FROM ('2025-01-01') TO ('2025-07-01');
CREATE TABLE m_2025_h2 PARTITION OF m_2025
  FOR VALUES FROM ('2025-07-01') TO ('2026-01-01');
CREATE TABLE m_2026 PARTITION OF measurement
  FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');

\echo 'R1: no predicate on partition key            -> EXPECT ERROR'
SELECT * FROM measurement WHERE city_id = 5;

\echo 'R2: equality on partition key (1 partition)   -> EXPECT OK'
SELECT * FROM measurement WHERE logdate = DATE '2024-03-01';

\echo 'R3: range on key spanning 2 of 4 leaves       -> EXPECT OK'
SELECT * FROM measurement WHERE logdate >= DATE '2024-06-01'
                            AND logdate <  DATE '2025-03-01';

\echo 'R4: full scan, no predicate                   -> EXPECT ERROR'
SELECT count(*) FROM measurement;

\echo 'R5: parameterized key, generic plan (runtime) -> EXPECT OK'
SET plan_cache_mode = force_generic_plan;
PREPARE rq(date) AS SELECT * FROM measurement WHERE logdate = $1;
EXPLAIN (COSTS OFF) EXECUTE rq(DATE '2025-08-01');
SET plan_cache_mode = auto;

\echo 'R6: sub-partitioned table queried directly    -> EXPECT ERROR (2 parts)'
SELECT * FROM m_2025 WHERE city_id = 7;

\echo 'R7: UPDATE without partition key              -> EXPECT ERROR'
UPDATE measurement SET peaktemp = 0 WHERE city_id = 3;

\echo 'R8: DELETE without partition key              -> EXPECT ERROR'
DELETE FROM measurement WHERE city_id = 3;

\echo 'R9: range on key spanning 2 of 4 leaves       -> EXPECT OK'
UPDATE measurement SET peaktemp = 0 WHERE logdate >= DATE '2024-06-01'
                            AND logdate <  DATE '2025-03-01';

\echo 'R10: range on key spanning 2 of 4 leaves       -> EXPECT OK'
DELETE FROM measurement WHERE logdate >= DATE '2024-06-01'
                            AND logdate <  DATE '2025-03-01';

-- ========================================================================
-- HASH partitioning (only equality / IN prunes)
-- ========================================================================
CREATE TABLE evt (id bigint, payload text) PARTITION BY HASH (id);
CREATE TABLE evt_0 PARTITION OF evt FOR VALUES WITH (MODULUS 4, REMAINDER 0);
CREATE TABLE evt_1 PARTITION OF evt FOR VALUES WITH (MODULUS 4, REMAINDER 1);
CREATE TABLE evt_2 PARTITION OF evt FOR VALUES WITH (MODULUS 4, REMAINDER 2);
CREATE TABLE evt_3 PARTITION OF evt FOR VALUES WITH (MODULUS 4, REMAINDER 3);

\echo 'H1: equality on hash key                      -> EXPECT OK'
EXPLAIN (COSTS OFF) SELECT * FROM evt WHERE id = 42;

\echo 'H2: IN-list on hash key                       -> EXPECT OK'
EXPLAIN (COSTS OFF) SELECT * FROM evt WHERE id IN (42, 99);

\echo 'H3: filter on non-key column                  -> EXPECT ERROR'
SELECT * FROM evt WHERE payload = 'x';

\echo 'H4: range on hash key (cannot prune)          -> EXPECT ERROR'
SELECT * FROM evt WHERE id > 100;

\echo 'H5: parameterized equality, generic plan      -> EXPECT OK (runtime)'
SET plan_cache_mode = force_generic_plan;
PREPARE hq(bigint) AS SELECT * FROM evt WHERE id = $1;
EXPLAIN (COSTS OFF) EXECUTE hq(7);
SET plan_cache_mode = auto;

-- ========================================================================
-- LIST partitioning
-- ========================================================================
CREATE TABLE acct (region text, balance numeric) PARTITION BY LIST (region);
CREATE TABLE acct_emea PARTITION OF acct FOR VALUES IN ('eu', 'me', 'africa');
CREATE TABLE acct_amer PARTITION OF acct FOR VALUES IN ('na', 'sa');
CREATE TABLE acct_apac PARTITION OF acct FOR VALUES IN ('apac');

\echo 'L1: equality on list key                      -> EXPECT OK'
SELECT * FROM acct WHERE region = 'na';

\echo 'L2: no predicate on list key                  -> EXPECT ERROR'
SELECT count(*) FROM acct;

-- ========================================================================
-- Partitionwise join / aggregation: the partition scans are not direct
-- children of the Append but sit below a Join or an Agg node.
-- ========================================================================
CREATE TABLE pw1 (k int, v int) PARTITION BY RANGE (k);
CREATE TABLE pw1_a PARTITION OF pw1 FOR VALUES FROM (0) TO (100);
CREATE TABLE pw1_b PARTITION OF pw1 FOR VALUES FROM (100) TO (200);
CREATE TABLE pw1_c PARTITION OF pw1 FOR VALUES FROM (200) TO (300);
CREATE TABLE pw2 (k int, w int) PARTITION BY RANGE (k);
CREATE TABLE pw2_a PARTITION OF pw2 FOR VALUES FROM (0) TO (100);
CREATE TABLE pw2_b PARTITION OF pw2 FOR VALUES FROM (100) TO (200);
CREATE TABLE pw2_c PARTITION OF pw2 FOR VALUES FROM (200) TO (300);

-- Check the plan shape with the check disabled, so that the test does not
-- pass by accident if the planner stops choosing a partitionwise plan.
CREATE FUNCTION kpart_plan_matches(q text, pattern text) RETURNS boolean
LANGUAGE plpgsql AS $$
DECLARE
  l text;
  p text := '';
BEGIN
  PERFORM set_config('pg_kpart.enabled', 'off', true);
  FOR l IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    p := p || l || E'\n';
  END LOOP;
  PERFORM set_config('pg_kpart.enabled', 'on', true);
  RETURN p ~ pattern;
END $$;

SET enable_partitionwise_join = on;
SET enable_partitionwise_aggregate = on;

\echo 'PW1: partitionwise aggregate, no key predicate -> EXPECT ERROR'
SELECT kpart_plan_matches('SELECT k, count(*) FROM pw1 GROUP BY k',
                          'Append\s+->\s+(Hash|Group)?Aggregate') AS partitionwise;
SELECT k, count(*) FROM pw1 GROUP BY k;

\echo 'PW2: partitionwise aggregate, key restricted   -> EXPECT OK'
SELECT k, count(*) FROM pw1 WHERE k < 200 GROUP BY k;

\echo 'PW3: partitionwise join, no key predicate      -> EXPECT ERROR'
SELECT kpart_plan_matches('SELECT * FROM pw1 JOIN pw2 USING (k)',
                          'Append\s+->\s+(Hash|Merge|Nested Loop)') AS partitionwise;
SELECT * FROM pw1 JOIN pw2 USING (k);

\echo 'PW4: partitionwise join, key restricted        -> EXPECT OK'
SELECT * FROM pw1 JOIN pw2 USING (k) WHERE pw1.k < 200 AND pw2.k < 200;

RESET enable_partitionwise_join;
RESET enable_partitionwise_aggregate;

\echo 'PW5: self-join, each side pruned to a different subset -> EXPECT OK'
SELECT * FROM pw1 a, pw1 b WHERE a.k < 100 AND b.k >= 100 AND a.v = b.v;

\echo 'PW6: self-join, one side not restricted          -> EXPECT ERROR'
SELECT * FROM pw1 a, pw1 b WHERE a.k < 100 AND a.v = b.v;

\echo 'PW7: UNION ALL of two pruned scans of the same table -> EXPECT OK'
SELECT k FROM pw1 WHERE k < 100 UNION ALL SELECT k FROM pw1 WHERE k >= 100;

DROP TABLE pw1, pw2;
DROP FUNCTION kpart_plan_matches(text, text);

-- ========================================================================
-- Execution-time check (pg_kpart.check_mode = executor, the default):
-- the partitions that remain after initial pruning are counted, so cached
-- generic plans are checked at each execution with the actual parameters.
-- ========================================================================
\echo 'E1: default check_mode'
SHOW pg_kpart.check_mode;

SET plan_cache_mode = force_generic_plan;
PREPARE eq(date) AS SELECT count(*) FROM measurement WHERE logdate > $1;

\echo 'E2: generic plan, parameter prunes 2 of 4 leaves      -> EXPECT OK'
EXECUTE eq(DATE '2025-12-01');

\echo 'E3: generic plan, parameter matching every partition -> EXPECT ERROR'
EXECUTE eq(DATE '1900-01-01');

\echo 'E4: EXPLAIN of the same generic plan                 -> EXPECT WARNING + plan'
EXPLAIN (COSTS OFF) EXECUTE eq(DATE '1900-01-01');

\echo 'E5: cached plan built while the check was disabled   -> EXPECT ERROR'
SET pg_kpart.enabled = off;
PREPARE eall AS SELECT count(*) FROM measurement;
EXECUTE eall;
SET pg_kpart.enabled = on;
EXECUTE eall;
SET plan_cache_mode = auto;

\echo 'E6: run-time pruning during execution (nested loop)   -> EXPECT OK'
CREATE INDEX ON measurement (logdate);
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SELECT count(*) FROM (VALUES (DATE '2024-03-01'), (DATE '2024-04-01')) v(d)
  JOIN measurement m ON m.logdate = v.d;
RESET enable_hashjoin;
RESET enable_mergejoin;

\echo 'E7: check_mode = planner keeps the plan-time behavior'
SET pg_kpart.check_mode = planner;
SET plan_cache_mode = force_generic_plan;
\echo '   generic plan with run-time pruning info -> EXPECT OK'
EXECUTE eq(DATE '1900-01-01');
\echo '   cached plan, not replanned              -> EXPECT OK (not checked)'
DEALLOCATE eall;
SET pg_kpart.enabled = off;
PREPARE eall AS SELECT count(*) FROM measurement;
EXECUTE eall;
SET pg_kpart.enabled = on;
EXECUTE eall;
\echo '   full scan, planned now                  -> EXPECT ERROR'
SELECT count(*) FROM measurement;
SET plan_cache_mode = auto;
RESET pg_kpart.check_mode;
DEALLOCATE eq;
DEALLOCATE eall;

-- ========================================================================
-- The HINT gives the partition key definition
-- ========================================================================
CREATE TABLE kx (a int, b int, code text) PARTITION BY RANGE (a, lower(code));
CREATE TABLE kx_1 PARTITION OF kx FOR VALUES FROM (0, 'a') TO (10, 'a');
CREATE TABLE kx_2 PARTITION OF kx FOR VALUES FROM (10, 'a') TO (20, 'a');

\echo 'K1: multi-column / expression key in the HINT -> EXPECT ERROR'
SELECT count(*) FROM kx WHERE b = 1;
\echo 'K2: sub-partitioned table queried directly, its own key -> EXPECT ERROR'
SELECT count(*) FROM m_2025;
DROP TABLE kx;

-- ========================================================================
-- pg_kpart.max_scan_ratio: report scans of most, not only all, partitions
-- ========================================================================
\echo 'X1: default ratio'
SHOW pg_kpart.max_scan_ratio;

\echo 'X2: invalid values are rejected'
SET pg_kpart.max_scan_ratio = 1.5;
SET pg_kpart.max_scan_ratio = -0.1;

SET pg_kpart.max_scan_ratio = 0.75;
\echo 'X3: ratio 0.75, 3 of 4 leaves scanned -> EXPECT ERROR'
SELECT count(*) FROM measurement WHERE logdate >= DATE '2025-01-01';
\echo 'X4: ratio 0.75, 2 of 4 leaves scanned -> EXPECT OK'
SELECT count(*) FROM measurement WHERE logdate >= DATE '2025-07-01';
\echo 'X5: ratio 0.75, full scan             -> EXPECT ERROR (all partitions)'
SELECT count(*) FROM measurement;

SET pg_kpart.max_scan_ratio = 0.5;
\echo 'X6: ratio 0.5, 2 of 4 leaves scanned  -> EXPECT ERROR'
SELECT count(*) FROM measurement WHERE logdate >= DATE '2025-07-01';

SET pg_kpart.max_scan_ratio = 0;
\echo 'X7: ratio 0, 1 leaf scanned           -> EXPECT OK (never for one partition)'
SELECT count(*) FROM measurement WHERE logdate = DATE '2024-03-01';

\echo 'X8: ratio 0.28, 7 of 25 leaves scanned -> EXPECT ERROR (no rounding miss)'
CREATE TABLE r25 (k int) PARTITION BY RANGE (k);
SELECT format('CREATE TABLE r25_%s PARTITION OF r25 FOR VALUES FROM (%s) TO (%s)',
              i, i * 10, (i + 1) * 10)
  FROM generate_series(0, 24) i \gexec
SET pg_kpart.max_scan_ratio = 0.28;
SELECT count(*) FROM r25 WHERE k >= 180;
\echo 'X9: ratio 0.28, 6 of 25 leaves scanned -> EXPECT OK'
SELECT count(*) FROM r25 WHERE k >= 190;
DROP TABLE r25;

\echo 'X10: run-time pruning during execution is still accepted -> EXPECT OK'
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SELECT count(*) FROM (VALUES (DATE '2024-03-01'), (DATE '2024-04-01')) v(d)
  JOIN measurement m ON m.logdate = v.d;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET pg_kpart.max_scan_ratio;

-- ========================================================================
-- pg_kpart.ignore_default_partition: do not count the default partitions
-- ========================================================================
CREATE TABLE dp (k int) PARTITION BY RANGE (k);
CREATE TABLE dp_a PARTITION OF dp FOR VALUES FROM (0) TO (100);
CREATE TABLE dp_b PARTITION OF dp FOR VALUES FROM (100) TO (200);
CREATE TABLE dp_c PARTITION OF dp FOR VALUES FROM (200) TO (300);
CREATE TABLE dp_def PARTITION OF dp DEFAULT;

\echo 'D1: default setting'
SHOW pg_kpart.ignore_default_partition;

\echo 'D2: off, every partition but the default one  -> EXPECT OK'
SELECT count(*) FROM dp WHERE k >= 0 AND k < 300;

SET pg_kpart.ignore_default_partition = on;
\echo 'D3: on, every partition but the default one   -> EXPECT ERROR'
SELECT count(*) FROM dp WHERE k >= 0 AND k < 300;
\echo 'D4: on, full scan                             -> EXPECT ERROR'
SELECT count(*) FROM dp;
\echo 'D5: on, 2 of the 3 non-default partitions     -> EXPECT OK'
SELECT count(*) FROM dp WHERE k >= 100;
\echo 'D6: on, only the default partition            -> EXPECT OK'
SELECT count(*) FROM dp WHERE k >= 1000;
\echo 'D7: on with max_scan_ratio 0.6, 2 of 3        -> EXPECT ERROR'
SET pg_kpart.max_scan_ratio = 0.6;
SELECT count(*) FROM dp WHERE k >= 100;
RESET pg_kpart.max_scan_ratio;

\echo 'D8: on, default partition itself partitioned  -> EXPECT ERROR (all 2)'
CREATE TABLE dq (k int, s int) PARTITION BY RANGE (k);
CREATE TABLE dq_a PARTITION OF dq FOR VALUES FROM (0) TO (100);
CREATE TABLE dq_b PARTITION OF dq FOR VALUES FROM (100) TO (200);
CREATE TABLE dq_def PARTITION OF dq DEFAULT PARTITION BY LIST (s);
CREATE TABLE dq_def_1 PARTITION OF dq_def FOR VALUES IN (1);
CREATE TABLE dq_def_2 PARTITION OF dq_def FOR VALUES IN (2);
SELECT count(*) FROM dq WHERE k >= 0 AND k < 200;
\echo 'D9: on, sub-level default partition          -> EXPECT ERROR (all 2)'
CREATE TABLE dr (k int, s int) PARTITION BY RANGE (k);
CREATE TABLE dr_a PARTITION OF dr FOR VALUES FROM (0) TO (100) PARTITION BY LIST (s);
CREATE TABLE dr_a_1 PARTITION OF dr_a FOR VALUES IN (1);
CREATE TABLE dr_a_def PARTITION OF dr_a DEFAULT;
CREATE TABLE dr_b PARTITION OF dr FOR VALUES FROM (100) TO (200);
SELECT count(*) FROM dr WHERE s = 1;
RESET pg_kpart.ignore_default_partition;
\echo 'D10: off, same query, 2 of 3 leaves           -> EXPECT OK'
SELECT count(*) FROM dr WHERE s = 1;
DROP TABLE dp, dq, dr;

-- ========================================================================
-- EXPLAIN without ANALYZE does not run the query: it is reported at
-- pg_kpart.explain_message_level (WARNING by default) so the plan is shown.
-- ========================================================================
\echo 'EX1: default explain_message_level'
SHOW pg_kpart.explain_message_level;

\echo 'EX2: EXPLAIN of a full scan                       -> EXPECT WARNING + plan'
EXPLAIN (COSTS OFF) SELECT * FROM acct;
\echo 'EX3: EXPLAIN (ANALYZE false) of a full scan       -> EXPECT WARNING + plan'
EXPLAIN (ANALYZE false, COSTS OFF) SELECT * FROM acct;
\echo 'EX4: EXPLAIN ANALYZE runs the query               -> EXPECT ERROR'
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT * FROM acct;
\echo 'EX5: the query itself                             -> EXPECT ERROR'
SELECT * FROM acct;

\echo 'EX6: explain_message_level = error                -> EXPECT ERROR'
SET pg_kpart.explain_message_level = error;
EXPLAIN (COSTS OFF) SELECT * FROM acct;
RESET pg_kpart.explain_message_level;

\echo 'EX7: message_level lower than explain level       -> EXPECT NOTICE + plan'
SET pg_kpart.message_level = notice;
EXPLAIN (COSTS OFF) SELECT * FROM acct;
SET pg_kpart.message_level = error;

\echo 'EX8: EXPLAIN through PL/pgSQL                     -> EXPECT WARNING'
DO $$
DECLARE l text;
BEGIN
  FOR l IN EXPLAIN (COSTS OFF) SELECT * FROM acct LOOP END LOOP;
  RAISE NOTICE 'plan displayed';
END $$;

\echo 'EX9: check_mode = planner'
SET pg_kpart.check_mode = planner;
\echo '   EXPLAIN                                        -> EXPECT WARNING + plan'
EXPLAIN (COSTS OFF) SELECT * FROM acct;
\echo '   EXPLAIN ANALYZE                                -> EXPECT ERROR'
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT * FROM acct;
\echo '   the next query is checked at its own level     -> EXPECT ERROR'
SELECT * FROM acct;
\echo '   EXPLAIN EXECUTE                                -> EXPECT WARNING + plan'
PREPARE exq AS SELECT * FROM acct;
EXPLAIN (COSTS OFF) EXECUTE exq;
DEALLOCATE exq;
RESET pg_kpart.check_mode;

-- ========================================================================
-- pg_kpart_check(query): plan a query without executing it and list the
-- partitioned tables that would be reported.
-- ========================================================================
\echo 'C1: full scan                                   -> 1 row'
SELECT * FROM pg_kpart_check('SELECT count(*) FROM measurement');
\echo 'C2: partition key restricted                    -> no row'
SELECT * FROM pg_kpart_check($$SELECT * FROM measurement WHERE logdate = '2024-03-01'$$);
\echo 'C3: two tables scanned in full, both returned   -> 2 rows'
SELECT relation, scanned_partitions, total_partitions, partition_key
  FROM pg_kpart_check('SELECT * FROM measurement m, acct a WHERE m.city_id = a.balance')
 ORDER BY relation::text;
\echo 'C4: parameter on the partition key              -> no row'
SELECT * FROM pg_kpart_check('SELECT * FROM measurement WHERE logdate = $1');
\echo 'C5: parameter on another column                 -> 1 row'
SELECT relation FROM pg_kpart_check('SELECT * FROM measurement WHERE city_id = $1');
\echo 'C6: DML is checked, never executed              -> 1 row, data kept'
SET pg_kpart.enabled = off;
INSERT INTO acct VALUES ('eu', 10), ('na', 20);
SET pg_kpart.enabled = on;
SELECT relation, message FROM pg_kpart_check('DELETE FROM acct WHERE balance > 0');
SELECT relation FROM pg_kpart_check($$UPDATE acct SET balance = 0 WHERE region = 'eu'$$);
SET pg_kpart.enabled = off;
SELECT count(*) AS rows_kept FROM acct;
\echo 'C7: works with pg_kpart.enabled = off           -> 1 row'
SELECT relation FROM pg_kpart_check('SELECT * FROM acct');
SET pg_kpart.enabled = on;
DELETE FROM acct WHERE region IN ('eu', 'na');
\echo 'C8: check_mode = planner does not raise         -> 1 row'
SET pg_kpart.check_mode = planner;
SELECT relation FROM pg_kpart_check('SELECT * FROM acct');
RESET pg_kpart.check_mode;
\echo 'C9: settings apply (max_scan_ratio, whitelist) -> 1 row, no row'
SET pg_kpart.max_scan_ratio = 0.75;
SELECT relation, scanned_partitions, total_partitions, message
  FROM pg_kpart_check($$SELECT * FROM measurement WHERE logdate >= '2025-01-01'$$);
RESET pg_kpart.max_scan_ratio;
SET pg_kpart.whitelisted = 'acct';
SELECT relation FROM pg_kpart_check('SELECT * FROM acct');
RESET pg_kpart.whitelisted;
\echo 'C10: invalid input                              -> EXPECT ERRORs'
SELECT * FROM pg_kpart_check('CREATE TABLE x (a int)');
SELECT * FROM pg_kpart_check('EXPLAIN SELECT * FROM acct');
SELECT * FROM pg_kpart_check('SELECT 1; SELECT 2');
SELECT * FROM pg_kpart_check('SELEC 1');
SELECT * FROM pg_kpart_check('SELECT * FROM no_such_table');
SELECT * FROM pg_kpart_check(NULL);
\echo 'C11: no privilege on the table                  -> EXPECT ERROR'
CREATE ROLE kp_noaccess;
SET ROLE kp_noaccess;
SELECT * FROM pg_kpart_check('SELECT * FROM acct');
RESET ROLE;
DROP ROLE kp_noaccess;

-- ========================================================================
-- Exemptions by role (pg_kpart.exempt_roles) and by application_name
-- (pg_kpart.exempt_applications)
-- ========================================================================
\echo 'XR1: defaults'
SHOW pg_kpart.exempt_roles;
SHOW pg_kpart.exempt_applications;
\echo 'XR2: invalid list syntax                        -> EXPECT ERROR'
SET pg_kpart.exempt_roles = '"kp_batch';
SET pg_kpart.exempt_applications = '"etl';

CREATE ROLE kp_batch NOLOGIN;
CREATE ROLE kp_job NOLOGIN IN ROLE kp_batch;
CREATE ROLE kp_other NOLOGIN;
GRANT SELECT ON acct TO kp_job, kp_other;
SET pg_kpart.exempt_roles = 'no_such_role, kp_batch';

\echo 'XR3: member of an exempt role (via kp_batch)    -> EXPECT OK'
SET ROLE kp_job;
SELECT count(*) FROM acct;
RESET ROLE;
\echo 'XR4: role not exempt                            -> EXPECT ERROR'
SET ROLE kp_other;
SELECT count(*) FROM acct;
RESET ROLE;
\echo 'XR5: superuser not member of kp_batch           -> EXPECT ERROR'
SELECT count(*) FROM acct;
\echo 'XR6: pg_kpart_check() ignores exemptions        -> 1 row'
SET ROLE kp_job;
SELECT relation FROM pg_kpart_check('SELECT * FROM acct');
RESET ROLE;
RESET pg_kpart.exempt_roles;
REVOKE SELECT ON acct FROM kp_job, kp_other;
DROP ROLE kp_job, kp_other, kp_batch;

SET pg_kpart.exempt_applications = 'pgbench, etl*';
\echo 'XA1: application matching a prefix item         -> EXPECT OK'
SET application_name = 'etl_nightly';
SELECT count(*) FROM acct;
\echo 'XA2: exact item                                 -> EXPECT OK'
SET application_name = 'pgbench';
SELECT count(*) FROM acct;
\echo 'XA3: exact item does not match a longer name    -> EXPECT ERROR'
SET application_name = 'pgbench2';
SELECT count(*) FROM acct;
\echo 'XA4: matching is case-sensitive                 -> EXPECT ERROR'
SET application_name = 'ETL_nightly';
SELECT count(*) FROM acct;
RESET application_name;
RESET pg_kpart.exempt_applications;

-- ========================================================================
-- Modes
-- ========================================================================
\echo 'M1: warning mode -> WARNING, query proceeds'
SET pg_kpart.message_level = warning;
SELECT count(*) FROM measurement;

\echo 'M2: disabled -> OK'
SET pg_kpart.message_level = error;
SET pg_kpart.enabled = off;
SELECT count(*) FROM measurement;
SET pg_kpart.enabled = on;

\echo 'M3: SQLSTATE FS001 is trappable'
DO $$
BEGIN
  PERFORM count(*) FROM measurement;
EXCEPTION WHEN SQLSTATE 'FS001' THEN
  RAISE NOTICE 'trapped pg_kpart violation via SQLSTATE FS001';
END $$;

-- ========================================================================
-- Blacklist / whitelist scoping
-- ========================================================================
CREATE TABLE acct2 (region text) PARTITION BY LIST (region);
CREATE TABLE acct2_na PARTITION OF acct2 FOR VALUES IN ('na');
CREATE TABLE acct2_eu PARTITION OF acct2 FOR VALUES IN ('eu');

\echo 'B1: blacklist=measurement (whitelist set but ignored)'
SET pg_kpart.blacklisted = 'measurement';
SET pg_kpart.whitelisted = 'measurement';
\echo '   measurement full scan        -> EXPECT ERROR'
SELECT count(*) FROM measurement;
\echo '   m_2025 sub-partition direct  -> EXPECT ERROR (ancestor blacklisted)'
SELECT count(*) FROM m_2025;
\echo '   acct2 full scan              -> EXPECT OK (not blacklisted)'
SELECT count(*) FROM acct2;

\echo 'W1: whitelist=measurement (all except it)'
RESET pg_kpart.blacklisted;
SET pg_kpart.whitelisted = 'measurement';
\echo '   measurement full scan        -> EXPECT OK (whitelisted)'
SELECT count(*) FROM measurement;
\echo '   m_2025 sub-partition direct  -> EXPECT OK (ancestor whitelisted)'
SELECT count(*) FROM m_2025;
\echo '   acct2 full scan              -> EXPECT ERROR (not whitelisted)'
SELECT count(*) FROM acct2;

\echo 'S1: schema-qualified name'
RESET pg_kpart.whitelisted;
SET pg_kpart.blacklisted = 'public.acct2';
\echo '   acct2 full scan              -> EXPECT ERROR'
SELECT count(*) FROM acct2;
\echo '   measurement full scan        -> EXPECT OK'
SELECT count(*) FROM measurement;
RESET pg_kpart.blacklisted;


-- ========================================================================
-- Forbidden partition-creation time windows (pg_kpart.deny_partition_creation)
-- Windows are built relative to the current time in log_timezone so the test
-- is deterministic whatever the hour it runs at. VERBOSITY terse hides the
-- DETAIL line, which contains the current time.
-- ========================================================================
\set VERBOSITY terse
CREATE TABLE tw (d date) PARTITION BY RANGE (d);
CREATE TABLE tw_2024 PARTITION OF tw FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE tw_2025 (d date);

\echo 'T1: invalid values are rejected'
SET pg_kpart.deny_partition_creation = '8h-20h';
SET pg_kpart.deny_partition_creation = '08:00-25:00';
SET pg_kpart.deny_partition_creation = '08:00-08:00';
SET pg_kpart.deny_partition_creation = '24:00-08:00';
SET pg_kpart.deny_partition_creation = '08:00-12:00 14:00-18:00';
SHOW pg_kpart.deny_partition_creation;

\echo 'T2: valid values are accepted (list, seconds, wrap-around, 24:00)'
SET pg_kpart.deny_partition_creation = '08:00-12:00, 14:00:30-18:00, 22:00-06:00, 23:00-24:00';
SHOW pg_kpart.deny_partition_creation;

\echo 'T3: current time inside the window -> EXPECT ERROR (CREATE and ATTACH)'
SELECT set_config('pg_kpart.deny_partition_creation',
       to_char((now() AT TIME ZONE current_setting('log_timezone')) - interval '1 hour', 'HH24:MI')
       || '-' ||
       to_char((now() AT TIME ZONE current_setting('log_timezone')) + interval '1 hour', 'HH24:MI'),
       false) IS NOT NULL AS set;
CREATE TABLE tw_2026 PARTITION OF tw FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');
ALTER TABLE tw ATTACH PARTITION tw_2025 FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
CREATE TABLE public.tw_2027 PARTITION OF public.tw FOR VALUES FROM ('2027-01-01') TO ('2028-01-01');

\echo 'T3b: window starting after now and wrapping midnight -> EXPECT ERROR'
SELECT set_config('pg_kpart.deny_partition_creation',
       to_char((now() AT TIME ZONE current_setting('log_timezone')) + interval '1 hour', 'HH24:MI')
       || '-' ||
       to_char((now() AT TIME ZONE current_setting('log_timezone')) + interval '30 minutes', 'HH24:MI'),
       false) IS NOT NULL AS set;
CREATE TABLE tw_2026 PARTITION OF tw FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');

\echo 'T4: non-partition DDL is not affected -> EXPECT OK'
CREATE TABLE tw_plain (d date);
CREATE TABLE tw_parted (d date) PARTITION BY RANGE (d);
CREATE INDEX ON tw (d);
ALTER TABLE tw DETACH PARTITION tw_2024;
ALTER TABLE tw_2024 ALTER COLUMN d SET STATISTICS 200;
DROP TABLE tw_plain, tw_parted;

\echo 'T5: SQLSTATE FS002 is trappable (also through PL/pgSQL / SPI)'
DO $$
BEGIN
  EXECUTE 'CREATE TABLE tw_2026 PARTITION OF tw FOR VALUES FROM (''2026-01-01'') TO (''2027-01-01'')';
EXCEPTION WHEN SQLSTATE 'FS002' THEN
  RAISE NOTICE 'trapped pg_kpart partition creation denial via SQLSTATE FS002';
END $$;

\echo 'T6: applies to superusers even with check_superuser = off -> EXPECT ERROR'
SET pg_kpart.check_superuser = off;
CREATE TABLE tw_2026 PARTITION OF tw FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');
SET pg_kpart.check_superuser = on;

\echo 'T6b: soft mode, inside the window -> EXPECT NOTICE, DDL done with a bounded lock_timeout'
CREATE TABLE tws (d date) PARTITION BY RANGE (d);
CREATE TABLE tws_2025 (d date);
CREATE TABLE tws_2027 (d date);
-- Show lock_timeout as seen while the DDL runs
CREATE FUNCTION kp_show_lock_timeout() RETURNS event_trigger LANGUAGE plpgsql AS $$
BEGIN
  RAISE NOTICE 'lock_timeout during the DDL: %', current_setting('lock_timeout');
END $$;
CREATE EVENT TRIGGER kp_show_lock_timeout ON ddl_command_end
  WHEN TAG IN ('CREATE TABLE', 'ALTER TABLE') EXECUTE FUNCTION kp_show_lock_timeout();
SET pg_kpart.deny_partition_creation_lock_timeout = '250ms';
CREATE TABLE tws_2026 PARTITION OF tws FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');
SHOW lock_timeout;
\echo '   a lower lock_timeout already set is kept'
SET lock_timeout = '100ms';
ALTER TABLE tws ATTACH PARTITION tws_2025 FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
SHOW lock_timeout;
\echo '   a higher lock_timeout is lowered for the statement only'
SET lock_timeout = '10s';
CREATE TABLE tws_2024 PARTITION OF tws FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
SHOW lock_timeout;
RESET lock_timeout;
\echo '   restored when the DDL fails (overlapping bounds), also in a sub-transaction'
DO $$
BEGIN
  EXECUTE 'ALTER TABLE tws ATTACH PARTITION tws_2027 FOR VALUES FROM (''2026-06-01'') TO (''2027-06-01'')';
EXCEPTION WHEN invalid_object_definition THEN
  RAISE NOTICE 'attach failed, lock_timeout is now %', current_setting('lock_timeout');
END $$;
SHOW lock_timeout;
\echo '   non-partition DDL is not affected'
CREATE TABLE tws_plain (d date);
DROP EVENT TRIGGER kp_show_lock_timeout;
DROP FUNCTION kp_show_lock_timeout();
RESET pg_kpart.deny_partition_creation_lock_timeout;
\echo '   soft mode off -> EXPECT ERROR again'
ALTER TABLE tws ATTACH PARTITION tws_2027 FOR VALUES FROM ('2027-01-01') TO ('2028-01-01');
DROP TABLE tws, tws_2027, tws_plain;

\echo 'T7: current time outside the window -> EXPECT OK'
SELECT set_config('pg_kpart.deny_partition_creation',
       to_char((now() AT TIME ZONE current_setting('log_timezone')) + interval '1 hour', 'HH24:MI')
       || '-' ||
       to_char((now() AT TIME ZONE current_setting('log_timezone')) + interval '2 hour', 'HH24:MI'),
       false) IS NOT NULL AS set;
CREATE TABLE tw_2026 PARTITION OF tw FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');
ALTER TABLE tw ATTACH PARTITION tw_2025 FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
ALTER TABLE tw ATTACH PARTITION tw_2024 FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');

\echo 'T8: empty value -> no restriction'
RESET pg_kpart.deny_partition_creation;
CREATE TABLE tw_2027 PARTITION OF tw FOR VALUES FROM ('2027-01-01') TO ('2028-01-01');
SELECT count(*) AS nparts FROM pg_inherits WHERE inhparent = 'tw'::regclass;
DROP TABLE tw;

-- ========================================================================
-- COPY <partitioned table> TO, accepted by PostgreSQL from version 19. The
-- function returns the expected result with the older versions.
-- ========================================================================
CREATE TABLE cp (k int, v int) PARTITION BY RANGE (k);
CREATE TABLE cp_1 PARTITION OF cp FOR VALUES FROM (0) TO (10);
CREATE TABLE cp_2 PARTITION OF cp FOR VALUES FROM (10) TO (20) PARTITION BY RANGE (k);
CREATE TABLE cp_2a PARTITION OF cp_2 FOR VALUES FROM (10) TO (15);
CREATE TABLE cp_2b PARTITION OF cp_2 FOR VALUES FROM (15) TO (20);
CREATE TABLE cp_one (k int) PARTITION BY RANGE (k);
CREATE TABLE cp_one_1 PARTITION OF cp_one FOR VALUES FROM (0) TO (10);
CREATE FUNCTION kp_copy(target text, expected text) RETURNS text
LANGUAGE plpgsql AS $$
BEGIN
  IF current_setting('server_version_num')::int < 190000 THEN
    RETURN expected;
  END IF;
  EXECUTE format('COPY %s TO %L', target, '/dev/null');
  RETURN 'accepted';
EXCEPTION WHEN SQLSTATE 'FS001' OR insufficient_privilege THEN
  RETURN SQLERRM;
END $$;

\echo 'CP1: whole table, with and without columns    -> EXPECT the error text'
SELECT kp_copy('cp', 'query on partitioned table "cp" would scan all 3 partitions');
SELECT kp_copy('cp (v)', 'query on partitioned table "cp" would scan all 3 partitions');
\echo 'CP2: sub-partitioned table copied directly    -> EXPECT the error text'
SELECT kp_copy('cp_2', 'query on partitioned table "cp_2" would scan all 2 partitions');
\echo 'CP3: one partition, or a query with the key   -> EXPECT accepted'
SELECT kp_copy('cp_1', 'accepted');
SELECT kp_copy('cp_one', 'accepted');
SELECT kp_copy('(SELECT * FROM cp WHERE k = 1)', 'accepted');
\echo 'CP4: the settings apply                       -> EXPECT accepted'
SET pg_kpart.min_partitions = 4;
SELECT kp_copy('cp', 'accepted');
SET pg_kpart.min_partitions = 2;
SET pg_kpart.whitelisted = 'cp';
SELECT kp_copy('cp', 'accepted');
RESET pg_kpart.whitelisted;
SET pg_kpart.enabled = off;
SELECT kp_copy('cp', 'accepted');
SET pg_kpart.enabled = on;
\echo 'CP5: check_mode = planner                     -> EXPECT the error text'
SET pg_kpart.check_mode = planner;
SELECT kp_copy('cp', 'query on partitioned table "cp" would scan all 3 partitions');
RESET pg_kpart.check_mode;
\echo 'CP6: COPY FROM is not affected                -> EXPECT OK'
COPY cp FROM stdin;
1	1
12	2
\.
\echo 'CP7: missing or column privilege              -> EXPECT permission denied, then the error text'
CREATE ROLE kp_copy_user;
GRANT pg_write_server_files TO kp_copy_user;
SET ROLE kp_copy_user;
SELECT kp_copy('cp', 'permission denied for table cp');
RESET ROLE;
GRANT SELECT (v) ON cp TO kp_copy_user;
SET ROLE kp_copy_user;
SELECT kp_copy('cp (v)', 'query on partitioned table "cp" would scan all 3 partitions');
RESET ROLE;
REVOKE ALL ON cp FROM kp_copy_user;
DROP ROLE kp_copy_user;
DROP FUNCTION kp_copy(text, text);
DROP TABLE cp, cp_one;
\set VERBOSITY default
