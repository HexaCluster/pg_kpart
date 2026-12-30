/*-------------------------------------------------------------------------
 *
 * pg_kpart.c
 *		Reject queries that scan every partition of a partitioned table
 *		without a usable predicate on the partition key.
 *
 * The check is done at executor startup (ExecutorStart_hook) by default, or
 * when the query is planned (planner_hook) with pg_kpart.check_mode =
 * planner. At executor startup, initial partition pruning has already been
 * done with the actual parameter values and only the surviving child plans
 * are initialized, so cached generic plans are checked at each execution.
 *
 * The executor (or plan) tree is walked and every scan of a leaf partition
 * is attributed, through the appendrel parent links kept in the
 * PlannedStmt, to the partitioned table referenced in the query it was
 * expanded from. Then, for each referenced partitioned table:
 *
 *   - If its partitions sit below an Append / MergeAppend that still has
 *     pruning to do during execution (executor mode), or that carries any
 *     run-time pruning information (planner mode), the partition key *is*
 *     being used, so the table is allowed.
 *
 *   - Otherwise, if the number of leaf partitions scanned is equal to the
 *     total number of leaf partitions of the table, then no pruning took
 *     place: the query did not restrict the partition key and would scan
 *     every partition. This is reported at the configured message level
 *     (ERROR by default).
 *
 * A predicate that only prunes *some* partitions (e.g. a range on the
 * partition key spanning a few partitions) leaves fewer leaves than the
 * total, so it is accepted. Walking the whole tree, and not only the direct
 * children of Append nodes, also catches the partitionwise join and
 * aggregation plans, where the partition scans sit below a Join or an Agg
 * child of the Append.
 *
 * The module also installs a ProcessUtility_hook that can forbid the
 * creation of new partitions (CREATE TABLE ... PARTITION OF and
 * ALTER TABLE ... ATTACH PARTITION) during the time-of-day windows set in
 * pg_kpart.deny_partition_creation.
 *
 * Authors : Gilles Darold <gilles@darold.net>
 * IA      : IA drive, code review and fixes by the author.
 * Licence : PostgreSQL
 * Copyright (c) 2026, Hexacluster Corp.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>
#include <limits.h>

#include "access/htup_details.h"
#include "access/parallel.h"
#include "access/table.h"
#include "catalog/namespace.h"
#include "catalog/partition.h"
#include "catalog/pg_class.h"
#include "commands/defrem.h"
#include "executor/execPartition.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/execnodes.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/nodes.h"
#include "nodes/parsenodes.h"
#include "nodes/pathnodes.h"
#include "nodes/pg_list.h"
#include "nodes/plannodes.h"
#include "optimizer/planner.h"
#include "parser/analyze.h"
#include "parser/parsetree.h"
#include "partitioning/partbounds.h"
#include "partitioning/partdesc.h"
#include "storage/proc.h"
#include "pgtime.h"
#include "tcop/tcopprot.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/elog.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/rls.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/varlena.h"
#include "utils/tuplestore.h"

PG_MODULE_MAGIC;

/* Custom SQLSTATE so applications can trap the condition (class "FS"). */
#define ERRCODE_PG_KPART_VIOLATION MAKE_SQLSTATE('F', 'S', '0', '0', '1')
/* Partition creation attempted during a forbidden time window. */
#define ERRCODE_PG_KPART_CREATION_DENIED MAKE_SQLSTATE('F', 'S', '0', '0', '2')

#define SECS_IN_DAY		(24 * 60 * 60)

/*
 * One time-of-day window, in seconds since midnight. The window is the
 * half-open interval [start, end). When start > end the window wraps around
 * midnight (e.g. 22:00-06:00).
 */
typedef struct KPartTimeWindow
{
	int			start;
	int			end;
} KPartTimeWindow;

/* Parsed form of pg_kpart.deny_partition_creation (GUC "extra" data). */
typedef struct KPartTimeWindows
{
	int			nwindows;
	KPartTimeWindow windows[FLEXIBLE_ARRAY_MEMBER];
} KPartTimeWindows;

/*
 * GUC "extra" data allocation. Since PG16, guc_malloc()/guc_free() are
 * exported and allocate in GUCMemoryContext, so they must be used. Before
 * PG16, guc_malloc() is static to guc.c and extra data must be allocated
 * with plain malloc(), guc.c releasing it with free().
 */
#if PG_VERSION_NUM >= 160000
#define KPART_GUC_MALLOC(sz)	guc_malloc(LOG, (sz))
#define KPART_GUC_FREE(p)		guc_free(p)
#else
static void *
kpart_guc_malloc(size_t size)
{
	void	   *p = malloc(size);

	if (p == NULL)
		ereport(LOG,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("out of memory")));
	return p;
}
#define KPART_GUC_MALLOC(sz)	kpart_guc_malloc(sz)
#define KPART_GUC_FREE(p)		free(p)
#endif

/* ---- GUC-backed configuration ---- */
static bool pg_kpart_enabled = true;
static bool pg_kpart_check_superuser = false;
static bool pg_kpart_nouser_change = false;
static int  pg_kpart_min_partitions = 2;
static double pg_kpart_max_scan_ratio = 1.0;
static bool pg_kpart_ignore_default = false;
static int  pg_kpart_message_level = ERROR;
static int  pg_kpart_explain_message_level = WARNING;
static char *pg_kpart_blacklist = NULL;
static char *pg_kpart_whitelist = NULL;
static char *pg_kpart_deny_creation = NULL;
static int	pg_kpart_deny_lock_timeout = 0;
static char *pg_kpart_exempt_roles = NULL;
static char *pg_kpart_exempt_applications = NULL;

/* When the check is done: at planning or at executor start. */
typedef enum
{
	KPART_CHECK_PLANNER,
	KPART_CHECK_EXECUTOR
} KPartCheckMode;

static int	pg_kpart_check_mode = KPART_CHECK_EXECUTOR;

static const struct config_enum_entry check_mode_options[] = {
	{"planner", KPART_CHECK_PLANNER, false},
	{"executor", KPART_CHECK_EXECUTOR, false},
	{NULL, 0, false}
};

/*
 * Planner mode only: set while an EXPLAIN without ANALYZE is processed,
 * until the planning of the explained query consumes it.
 */
static bool explain_only_pending = false;
static int	planner_depth = 0;

/*
 * Set by pg_kpart_check() while it plans the query to check, so that the
 * planner hook does not report it: the function returns the violations
 * instead. Only the planner call at check_function_depth is concerned.
 */
static bool check_function_pending = false;
static int	check_function_depth = 0;

/* Parsed windows, set by the assign hook; NULL means no restriction. */
static KPartTimeWindows *deny_creation_windows = NULL;

static const struct config_enum_entry message_level_options[] = {
	{"debug", DEBUG2, true},
	{"debug2", DEBUG2, false},
	{"debug1", DEBUG1, false},
	{"log", LOG, false},
	{"info", INFO, false},
	{"notice", NOTICE, false},
	{"warning", WARNING, false},
	{"error", ERROR, false},
	{NULL, 0, false}
};

/* Saved previous hooks (chaining). */
static planner_hook_type prev_planner_hook = NULL;
static ProcessUtility_hook_type prev_ProcessUtility_hook = NULL;
static ExecutorStart_hook_type prev_ExecutorStart_hook = NULL;

/*
 * One partitioned table as referenced in the statement (an RTE expanded by
 * the planner into its partitions), with the leaf partitions found scanned
 * below it.
 */
typedef struct KPartRoot
{
	Index		rti;			/* RT index of the referenced partitioned table */
	List	   *leaves;			/* OIDs of the distinct leaf partitions scanned */
	bool		runtime_pruned;	/* leaves are subject to run-time pruning */
} KPartRoot;

/* Walk context threaded through the recursion. */
typedef struct KPartContext
{
	List	   *rtable;			/* range table of the statement */
	Index	   *parent;			/* parent[rti]: RT index of append parent, or 0 */
	int			nrtes;			/* length of rtable */
	List	   *roots;			/* KPartRoot entries, one per referenced table */
	bool		under_runtime_pruning;	/* inside an Append doing run-time pruning */
} KPartContext;

void		_PG_init(void);
void		_PG_fini(void);

/* ---- helpers ------------------------------------------------------------ */

/*
 * Recursively collect the OIDs of the leaf partitions below relid into
 * *leaves. When skip_default is true, the default partition of every
 * partitioned table met, with all the partitions below it, is left out and
 * *skipped is set.
 */
static void
collect_leaf_partitions(Oid relid, bool skip_default, List **leaves,
						bool *skipped)
{
	Relation	rel;

	rel = table_open(relid, AccessShareLock);

	if (rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE)
	{
		PartitionDesc pd;
		int			default_index = -1;
		int			i;

#if PG_VERSION_NUM >= 140000
		pd = RelationGetPartitionDesc(rel, true);
#else
		pd = RelationGetPartitionDesc(rel);
#endif
		if (skip_default && pd->nparts > 0 &&
			partition_bound_has_default(pd->boundinfo))
			default_index = pd->boundinfo->default_index;

		for (i = 0; i < pd->nparts; i++)
		{
			if (i == default_index)
			{
				*skipped = true;
				continue;
			}
			collect_leaf_partitions(pd->oids[i], skip_default, leaves, skipped);
		}
	}
	else
		*leaves = lappend_oid(*leaves, relid);

	table_close(rel, AccessShareLock);
}

/*
 * Resolve a single (possibly schema-qualified) relation name to its OID.
 * Returns InvalidOid if the name does not resolve. Never raises: unqualified
 * names are looked up through the current search_path.
 */
static Oid
resolve_rel_name(const char *name)
{
	char	   *copy = pstrdup(name);
	char	   *dot;
	RangeVar   *rv;
	Oid			relid;

	dot = strchr(copy, '.');
	if (dot != NULL)
	{
		*dot = '\0';
		rv = makeRangeVar(copy, dot + 1, -1);
	}
	else
		rv = makeRangeVar(NULL, copy, -1);

	relid = RangeVarGetRelid(rv, NoLock, true /* missing_ok */ );

	pfree(copy);
	return relid;
}

/*
 * Parse a comma-separated list of relation names into a list of OIDs,
 * skipping blank or unresolvable entries.
 */
static List *
parse_relname_list(const char *raw)
{
	List	   *result = NIL;
	char	   *copy;
	char	   *tok;
	char	   *saveptr;

	if (raw == NULL || raw[0] == '\0')
		return NIL;

	copy = pstrdup(raw);
	for (tok = strtok_r(copy, ",", &saveptr);
		 tok != NULL;
		 tok = strtok_r(NULL, ",", &saveptr))
	{
		Oid			relid;

		/* trim leading and trailing whitespace */
		while (*tok == ' ' || *tok == '\t' || *tok == '\n' || *tok == '\r')
			tok++;
		{
			char	   *end = tok + strlen(tok);

			while (end > tok &&
				   (end[-1] == ' ' || end[-1] == '\t' ||
					end[-1] == '\n' || end[-1] == '\r'))
				*(--end) = '\0';
		}
		if (*tok == '\0')
			continue;

		relid = resolve_rel_name(tok);
		if (OidIsValid(relid))
			result = lappend_oid(result, relid);
	}
	pfree(copy);
	return result;
}

/*
 * Is root, or any of its partition ancestors, named in the comma-separated
 * list? This is what makes a listed table also cover its sub-partitions: a
 * sub-partitioned table queried directly matches if one of its ancestors is
 * listed.
 */
static bool
root_or_ancestor_listed(Oid root, const char *raw)
{
	List	   *oids = parse_relname_list(raw);
	bool		found = false;

	if (oids == NIL)
		return false;

	if (list_member_oid(oids, root))
		found = true;
	else
	{
		List	   *ancestors = get_partition_ancestors(root);
		ListCell   *lc;

		foreach(lc, ancestors)
		{
			if (list_member_oid(oids, lfirst_oid(lc)))
			{
				found = true;
				break;
			}
		}
		list_free(ancestors);
	}

	list_free(oids);
	return found;
}

/*
 * Decide whether the partitioned table "root" is subject to the check.
 *
 *   - pg_kpart.blacklisted set  -> only listed tables (and sub-partitions);
 *                                  pg_kpart.whitelisted is ignored.
 *   - else pg_kpart.whitelisted -> all tables except the listed ones.
 *   - else                      -> all partitioned tables.
 */
static bool
table_in_scope(Oid root)
{
	if (pg_kpart_blacklist != NULL && pg_kpart_blacklist[0] != '\0')
		return root_or_ancestor_listed(root, pg_kpart_blacklist);

	if (pg_kpart_whitelist != NULL && pg_kpart_whitelist[0] != '\0')
		return !root_or_ancestor_listed(root, pg_kpart_whitelist);

	return true;
}

/* If plan is a relation scan node, return its scanrelid, else 0. */
static Index
plan_scanrelid(Plan *plan)
{
	switch (nodeTag(plan))
	{
		case T_SeqScan:
		case T_SampleScan:
		case T_IndexScan:
		case T_IndexOnlyScan:
		case T_BitmapHeapScan:
		case T_TidScan:
#if PG_VERSION_NUM >= 140000
		case T_TidRangeScan:
#endif
		case T_ForeignScan:
		case T_CustomScan:
			return ((Scan *) plan)->scanrelid;
		default:
			return 0;
	}
}

/*
 * Return the RT index of the partitioned table, as referenced in the
 * statement, that the relation at rti was expanded from, or 0 if rti is not
 * a partition reached through such an expansion. The appendrel parent links
 * are climbed as long as the parent is a partitioned table, so with
 * sub-partitioning the outermost referenced partitioned table is returned:
 * the top partitioned table when it is queried, or the intermediate
 * partitioned table when a sub-partition is queried directly.
 */
static Index
kpart_top_parent(KPartContext *cxt, Index rti)
{
	Index		top = 0;

	while (rti > 0 && rti <= (Index) cxt->nrtes && cxt->parent[rti] != 0)
	{
		Index		p = cxt->parent[rti];
		RangeTblEntry *prte = rt_fetch(p, cxt->rtable);

		if (prte->rtekind != RTE_RELATION ||
			prte->relkind != RELKIND_PARTITIONED_TABLE)
			break;				/* e.g. a flattened UNION ALL subquery */
		top = p;
		rti = p;
	}
	return top;
}

/* Find or create the KPartRoot entry for RT index rti. */
static KPartRoot *
kpart_get_root(KPartContext *cxt, Index rti)
{
	ListCell   *lc;
	KPartRoot  *r;

	foreach(lc, cxt->roots)
	{
		r = (KPartRoot *) lfirst(lc);
		if (r->rti == rti)
			return r;
	}
	r = (KPartRoot *) palloc0(sizeof(KPartRoot));
	r->rti = rti;
	cxt->roots = lappend(cxt->roots, r);
	return r;
}

/*
 * Record that the relation at scanrelid is scanned. Only partitions reached
 * through the expansion of a partitioned table are of interest.
 */
static void
kpart_record_scan(KPartContext *cxt, Index scanrelid)
{
	RangeTblEntry *rte;
	Index		top;
	KPartRoot  *r;

	if (scanrelid == 0 || scanrelid > (Index) cxt->nrtes)
		return;
	rte = rt_fetch(scanrelid, cxt->rtable);
	if (rte->rtekind != RTE_RELATION || !OidIsValid(rte->relid))
		return;

	top = kpart_top_parent(cxt, scanrelid);
	if (top == 0)
		return;

	r = kpart_get_root(cxt, top);
	if (cxt->under_runtime_pruning)
		r->runtime_pruned = true;
	else
		r->leaves = list_append_unique_oid(r->leaves, rte->relid);
}

/*
 * Set up the walk context for a statement. Returns false when the statement
 * does not reference any partitioned table, in which case there is nothing
 * to check.
 */
static bool
kpart_init_context(KPartContext *cxt, PlannedStmt *pstmt)
{
	ListCell   *lc;
	bool		found = false;

	memset(cxt, 0, sizeof(KPartContext));

	/* Fast pre-check: is any partitioned table referenced at all? */
	foreach(lc, pstmt->rtable)
	{
		RangeTblEntry *rte = (RangeTblEntry *) lfirst(lc);

		if (rte->rtekind == RTE_RELATION &&
			rte->relkind == RELKIND_PARTITIONED_TABLE)
		{
			found = true;
			break;
		}
	}
	if (!found)
		return false;

	cxt->rtable = pstmt->rtable;
	cxt->nrtes = list_length(pstmt->rtable);
	cxt->parent = (Index *) palloc0((cxt->nrtes + 1) * sizeof(Index));

	/* Child -> parent links of the expanded partition hierarchies. */
	foreach(lc, pstmt->appendRelations)
	{
		AppendRelInfo *appinfo = lfirst_node(AppendRelInfo, lc);

		if (appinfo->child_relid > 0 &&
			appinfo->child_relid <= (Index) cxt->nrtes)
			cxt->parent[appinfo->child_relid] = appinfo->parent_relid;
	}

	return true;
}

/*
 * Is the number of scanned leaf partitions high enough to be reported?
 * It is when all the partitions are scanned, or when they are at least the
 * fraction pg_kpart.max_scan_ratio of the total. The small tolerance keeps
 * e.g. 7 of 25 partitions at 0.28 from being missed because 0.28 * 25 is
 * slightly above 7 in floating point.
 */
static bool
scan_ratio_reached(int scanned, int total)
{
	if (scanned >= total)
		return true;
	return ((double) scanned >= pg_kpart_max_scan_ratio * (double) total - 1e-9);
}

/*
 * Message level to use: a plain EXPLAIN (without ANALYZE) does not run the
 * query, so it is reported at pg_kpart.explain_message_level, unless
 * pg_kpart.message_level is lower.
 */
static int
kpart_elevel(bool explain_only)
{
	if (explain_only)
		return Min(pg_kpart_message_level, pg_kpart_explain_message_level);
	return pg_kpart_message_level;
}

/* A referenced partitioned table that would be reported. */
typedef struct KPartViolation
{
	Oid			root;			/* the partitioned table */
	int			scanned;		/* leaf partitions scanned */
	int			total;			/* leaf partitions counted */
	bool		default_skipped;	/* default partitions were not counted */
} KPartViolation;

/*
 * Return the list of KPartViolation for every referenced partitioned table
 * whose leaf partitions are all scanned, or at least the fraction
 * pg_kpart.max_scan_ratio of them, without run-time pruning.
 */
static List *
kpart_find_violations(KPartContext *cxt)
{
	List	   *violations = NIL;
	ListCell   *lc;

	foreach(lc, cxt->roots)
	{
		KPartRoot  *r = (KPartRoot *) lfirst(lc);
		Oid			root;
		int			scanned;
		int			total;
		List	   *all_leaves = NIL;
		bool		default_skipped = false;
		ListCell   *lc2;

		/* Run-time pruning present => the partition key is used. */
		if (r->runtime_pruned)
			continue;

		/* Nothing to prune if we only touch one (or zero) partitions. */
		scanned = list_length(r->leaves);
		if (scanned < 2)
			continue;

		root = rt_fetch(r->rti, cxt->rtable)->relid;

		/* Honour the blacklist / whitelist scoping. */
		if (!table_in_scope(root))
			continue;

		/*
		 * Leaf partitions counted, the default partitions being left out
		 * with pg_kpart.ignore_default_partition. Only the scanned leaves
		 * among them count.
		 */
		collect_leaf_partitions(root, pg_kpart_ignore_default,
								&all_leaves, &default_skipped);
		total = list_length(all_leaves);
		scanned = 0;
		foreach(lc2, r->leaves)
		{
			if (list_member_oid(all_leaves, lfirst_oid(lc2)))
				scanned++;
		}
		list_free(all_leaves);
		if (scanned < 2)
			continue;

		if (total >= pg_kpart_min_partitions &&
			scan_ratio_reached(scanned, total))
		{
			KPartViolation *v = (KPartViolation *) palloc(sizeof(KPartViolation));

			v->root = root;
			v->scanned = scanned;
			v->total = total;
			v->default_skipped = default_skipped;
			violations = lappend(violations, v);
		}
	}

	return violations;
}

/* Partition key definition, e.g. "RANGE (logdate)". */
static char *
kpart_partkeydef(Oid relid)
{
	return TextDatumGetCString(DirectFunctionCall1(pg_get_partkeydef,
												   ObjectIdGetDatum(relid)));
}

/* Emit the message for one violation at level elevel. */
static void
kpart_report_violation(KPartViolation *v, int elevel)
{
	/* e.g. "RANGE (logdate)", to tell which columns to restrict */
	char	   *keydef = kpart_partkeydef(v->root);

	if (v->scanned >= v->total && !v->default_skipped)
		ereport(elevel,
				(errcode(ERRCODE_PG_KPART_VIOLATION),
				 errmsg("query on partitioned table \"%s\" would scan all %d partitions",
						get_rel_name(v->root), v->total),
				 errdetail("No partition pruning is possible because the query does not restrict the partition key."),
				 errhint("Add a condition on the partition key %s, or set pg_kpart.enabled = off to bypass this check.",
						 keydef)));
	else if (v->scanned >= v->total)
		ereport(elevel,
				(errcode(ERRCODE_PG_KPART_VIOLATION),
				 errmsg("query on partitioned table \"%s\" would scan all %d non-default partitions",
						get_rel_name(v->root), v->total),
				 errdetail("The query does not restrict the partition key enough to prune any partition other than a default partition, which is not counted with pg_kpart.ignore_default_partition."),
				 errhint("Add a condition on the partition key %s, or set pg_kpart.enabled = off to bypass this check.",
						 keydef)));
	else
		ereport(elevel,
				(errcode(ERRCODE_PG_KPART_VIOLATION),
				 v->default_skipped ?
				 errmsg("query on partitioned table \"%s\" would scan %d of its %d non-default partitions",
						get_rel_name(v->root), v->scanned, v->total) :
				 errmsg("query on partitioned table \"%s\" would scan %d of its %d partitions",
						get_rel_name(v->root), v->scanned, v->total),
				 errdetail("The query scans at least the fraction %g of the partitions set by pg_kpart.max_scan_ratio.",
						   pg_kpart_max_scan_ratio),
				 errhint("Restrict the partition key %s further, or set pg_kpart.enabled = off to bypass this check.",
						 keydef)));
}

/* Same text as the primary message of kpart_report_violation(). */
static char *
kpart_violation_message(KPartViolation *v)
{
	if (v->scanned >= v->total)
		return psprintf(v->default_skipped ?
						"query on partitioned table \"%s\" would scan all %d non-default partitions" :
						"query on partitioned table \"%s\" would scan all %d partitions",
						get_rel_name(v->root), v->total);
	return psprintf(v->default_skipped ?
					"query on partitioned table \"%s\" would scan %d of its %d non-default partitions" :
					"query on partitioned table \"%s\" would scan %d of its %d partitions",
					get_rel_name(v->root), v->scanned, v->total);
}

/* Report every violation found in the walked statement. */
static void
kpart_report(KPartContext *cxt, int elevel)
{
	ListCell   *lc;

	foreach(lc, kpart_find_violations(cxt))
		kpart_report_violation((KPartViolation *) lfirst(lc), elevel);
}

/* Does this Append / MergeAppend plan node carry run-time pruning info? */
static bool
plan_has_runtime_pruning(Plan *plan)
{
	if (IsA(plan, Append))
#if PG_VERSION_NUM >= 180000
		return ((Append *) plan)->part_prune_index >= 0;
#else
		return ((Append *) plan)->part_prune_info != NULL;
#endif
	if (IsA(plan, MergeAppend))
#if PG_VERSION_NUM >= 180000
		return ((MergeAppend *) plan)->part_prune_index >= 0;
#else
		return ((MergeAppend *) plan)->part_prune_info != NULL;
#endif
	return false;
}

static void check_plan_list(List *plans, KPartContext *cxt);

/*
 * Recursively walk a plan subtree, recording every leaf partition scan. The
 * whole tree is walked, not only the direct children of Append nodes: with
 * partitionwise join or aggregation (or a Sort below a MergeAppend), the
 * partition scans sit below a Join, Agg, Sort, ... child of the Append.
 */
static void
check_plan(Plan *plan, KPartContext *cxt)
{
	bool		save_pruning = cxt->under_runtime_pruning;

	if (plan == NULL)
		return;

	check_stack_depth();

	kpart_record_scan(cxt, plan_scanrelid(plan));

	if (plan_has_runtime_pruning(plan))
		cxt->under_runtime_pruning = true;

	switch (nodeTag(plan))
	{
		case T_Append:
			check_plan_list(((Append *) plan)->appendplans, cxt);
			break;
		case T_MergeAppend:
			check_plan_list(((MergeAppend *) plan)->mergeplans, cxt);
			break;
		case T_SubqueryScan:
			check_plan(((SubqueryScan *) plan)->subplan, cxt);
			break;
		case T_CustomScan:
			check_plan_list(((CustomScan *) plan)->custom_plans, cxt);
			break;
		case T_BitmapAnd:
			check_plan_list(((BitmapAnd *) plan)->bitmapplans, cxt);
			break;
		case T_BitmapOr:
			check_plan_list(((BitmapOr *) plan)->bitmapplans, cxt);
			break;
		default:
			break;
	}

	/* From PG14 on a ModifyTable's source plan is reachable via lefttree. */
	check_plan(plan->lefttree, cxt);
	check_plan(plan->righttree, cxt);

	cxt->under_runtime_pruning = save_pruning;
}

static void
check_plan_list(List *plans, KPartContext *cxt)
{
	ListCell   *lc;

	foreach(lc, plans)
		check_plan((Plan *) lfirst(lc), cxt);
}

/*
 * Build the context and walk the whole PlannedStmt. Returns false when the
 * statement references no partitioned table.
 */
static bool
walk_planned_stmt(PlannedStmt *pstmt, KPartContext *cxt)
{
	if (!kpart_init_context(cxt, pstmt))
		return false;

	check_plan(pstmt->planTree, cxt);
	check_plan_list(pstmt->subplans, cxt);
	return true;
}

/* Top-level entry of the plan-time check. */
static void
check_planned_stmt(PlannedStmt *pstmt, int elevel)
{
	KPartContext cxt;

	if (walk_planned_stmt(pstmt, &cxt))
		kpart_report(&cxt, elevel);
}

/* ---- executor-time check ----------------------------------------------- */

/*
 * Does this Append / MergeAppend state still have pruning to do during
 * execution (e.g. a predicate on the partition key compared to a value only
 * known while running a nested loop)? Initial pruning, done at executor
 * startup with the values of external parameters, is already reflected in
 * the set of child plans that were initialized.
 */
static bool
planstate_has_exec_pruning(PlanState *ps)
{
	PartitionPruneState *prunestate = NULL;

	if (IsA(ps, AppendState))
		prunestate = ((AppendState *) ps)->as_prune_state;
	else if (IsA(ps, MergeAppendState))
		prunestate = ((MergeAppendState *) ps)->ms_prune_state;

	return (prunestate != NULL && prunestate->do_exec_prune);
}

/*
 * planstate_tree_walker callback: record the leaf partitions scanned. Only
 * the child plans that survived initial pruning are initialized, so they are
 * the only ones found here.
 */
static bool
check_planstate_walker(PlanState *ps, void *context)
{
	KPartContext *cxt = (KPartContext *) context;
	bool		save_pruning = cxt->under_runtime_pruning;

	if (ps == NULL)
		return false;

	check_stack_depth();

	kpart_record_scan(cxt, plan_scanrelid(ps->plan));

	if (planstate_has_exec_pruning(ps))
		cxt->under_runtime_pruning = true;

	(void) planstate_tree_walker(ps, check_planstate_walker, context);

	cxt->under_runtime_pruning = save_pruning;
	return false;
}

/* Check an initialized executor tree. */
static void
check_query_desc(QueryDesc *queryDesc, int elevel)
{
	KPartContext cxt;
	MemoryContext tmpcxt;
	MemoryContext oldcxt;

	/* Use a short-lived context: this runs at every execution. */
	tmpcxt = AllocSetContextCreate(CurrentMemoryContext,
								   "pg_kpart check",
								   ALLOCSET_SMALL_SIZES);
	oldcxt = MemoryContextSwitchTo(tmpcxt);

	if (kpart_init_context(&cxt, queryDesc->plannedstmt))
	{
		(void) check_planstate_walker(queryDesc->planstate, &cxt);
		kpart_report(&cxt, elevel);
	}

	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(tmpcxt);
}

/* ---- exemptions --------------------------------------------------------- */

/* GUC check hook for pg_kpart.exempt_roles: a list of role names. */
static bool
check_exempt_roles(char **newval, void **extra, GucSource source)
{
	char	   *rawstring;
	List	   *elemlist;
	bool		ok;

	if (*newval == NULL || (*newval)[0] == '\0')
		return true;

	rawstring = pstrdup(*newval);
	ok = SplitIdentifierString(rawstring, ',', &elemlist);
	if (!ok)
		GUC_check_errdetail("List syntax is invalid.");
	list_free(elemlist);
	pfree(rawstring);
	return ok;
}

/* GUC check hook for pg_kpart.exempt_applications. */
static bool
check_exempt_applications(char **newval, void **extra, GucSource source)
{
	char	   *rawstring;
	List	   *elemlist;
	bool		ok;

	if (*newval == NULL || (*newval)[0] == '\0')
		return true;

	rawstring = pstrdup(*newval);
	ok = SplitGUCList(rawstring, ',', &elemlist);
	if (!ok)
		GUC_check_errdetail("List syntax is invalid.");
	list_free(elemlist);
	pfree(rawstring);
	return ok;
}

/*
 * Is the current user a member, directly or through other roles, of one of
 * the roles of pg_kpart.exempt_roles? Superuser status does not count as
 * membership: a superuser is exempt only if it is really a member. Unknown
 * role names are ignored, the role may be created later.
 */
static bool
current_role_exempt(void)
{
	char	   *rawstring;
	List	   *elemlist;
	ListCell   *lc;
	bool		exempt = false;
	Oid			userid = GetUserId();

	if (pg_kpart_exempt_roles == NULL || pg_kpart_exempt_roles[0] == '\0')
		return false;

	rawstring = pstrdup(pg_kpart_exempt_roles);
	if (!SplitIdentifierString(rawstring, ',', &elemlist))
		elemlist = NIL;			/* cannot happen, checked by the GUC hook */

	foreach(lc, elemlist)
	{
		Oid			roleid = get_role_oid((char *) lfirst(lc), true);

		if (OidIsValid(roleid) && is_member_of_role_nosuper(userid, roleid))
		{
			exempt = true;
			break;
		}
	}

	list_free(elemlist);
	pfree(rawstring);
	return exempt;
}

/*
 * Does application_name match one of pg_kpart.exempt_applications? An item
 * ending with '*' matches the names starting with what precedes it;
 * otherwise the match is exact and case-sensitive.
 */
static bool
current_application_exempt(void)
{
	char	   *rawstring;
	List	   *elemlist;
	ListCell   *lc;
	bool		exempt = false;

	if (pg_kpart_exempt_applications == NULL ||
		pg_kpart_exempt_applications[0] == '\0' ||
		application_name == NULL)
		return false;

	rawstring = pstrdup(pg_kpart_exempt_applications);
	if (!SplitGUCList(rawstring, ',', &elemlist))
		elemlist = NIL;			/* cannot happen, checked by the GUC hook */

	foreach(lc, elemlist)
	{
		const char *item = (const char *) lfirst(lc);
		size_t		len = strlen(item);

		if (len > 0 && item[len - 1] == '*')
		{
			if (strncmp(application_name, item, len - 1) == 0)
			{
				exempt = true;
				break;
			}
		}
		else if (strcmp(application_name, item) == 0)
		{
			exempt = true;
			break;
		}
	}

	list_free(elemlist);
	pfree(rawstring);
	return exempt;
}

/* Should the check be applied to the current statement? */
static bool
kpart_check_wanted(KPartCheckMode mode)
{
	return (pg_kpart_enabled &&
			pg_kpart_check_mode == mode &&
			(pg_kpart_check_superuser || !superuser()) &&
			!current_application_exempt() &&
			!current_role_exempt());
}

static void
pg_kpart_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
	if (prev_ExecutorStart_hook)
		prev_ExecutorStart_hook(queryDesc, eflags);
	else
		standard_ExecutorStart(queryDesc, eflags);

	/* Parallel workers run a copy of a plan already checked by the leader. */
	if (queryDesc->planstate != NULL &&
		queryDesc->plannedstmt->commandType != CMD_UTILITY &&
		!IsParallelWorker() &&
		kpart_check_wanted(KPART_CHECK_EXECUTOR))
		check_query_desc(queryDesc,
						 kpart_elevel((eflags & EXEC_FLAG_EXPLAIN_ONLY) != 0));
}

/* ---- planner hook ------------------------------------------------------- */

static PlannedStmt *
pg_kpart_planner(Query *parse, const char *query_string, int cursorOptions,
				 ParamListInfo boundParams
#if PG_VERSION_NUM >= 190000
				 , ExplainState *es
#endif
				 )
{
	PlannedStmt *result;
	bool		explain_only = false;
	bool		from_check_function = false;

	/* Planning done by pg_kpart_check(), which reports by itself. */
	if (check_function_pending && planner_depth == check_function_depth)
	{
		from_check_function = true;
		check_function_pending = false;
	}

	/*
	 * The outermost planning done while an EXPLAIN without ANALYZE is
	 * processed is the one of the explained query; queries planned below it
	 * (e.g. SPI calls during constant folding) are really executed.
	 */
	if (planner_depth == 0 && explain_only_pending)
	{
		explain_only = true;
		explain_only_pending = false;
	}

	planner_depth++;
	PG_TRY();
	{
		if (prev_planner_hook)
			result = prev_planner_hook(parse, query_string, cursorOptions,
									   boundParams
#if PG_VERSION_NUM >= 190000
									   , es
#endif
									   );
		else
			result = standard_planner(parse, query_string, cursorOptions,
									  boundParams
#if PG_VERSION_NUM >= 190000
									  , es
#endif
									  );
	}
	PG_FINALLY();
	{
		planner_depth--;
	}
	PG_END_TRY();

	if (result != NULL &&
		!from_check_function &&
		result->commandType != CMD_UTILITY &&
		kpart_check_wanted(KPART_CHECK_PLANNER))
	{
		check_planned_stmt(result, kpart_elevel(explain_only));
	}

	return result;
}

/* ---- partition creation time windows ------------------------------------ */

/*
 * Parse a time of day "H:MM", "HH:MM" or "HH:MM:SS" at *p, advancing *p past
 * it. 24:00[:00] is accepted (end of day). Returns false on bad syntax.
 */
static bool
parse_time_of_day(const char **p, int *secs)
{
	const char *s = *p;
	int			h = 0,
				m = 0,
				sec = 0,
				nd;

	for (nd = 0; nd < 2 && isdigit((unsigned char) *s); nd++, s++)
		h = h * 10 + (*s - '0');
	if (nd == 0 || *s != ':')
		return false;
	s++;

	for (nd = 0; nd < 2 && isdigit((unsigned char) *s); nd++, s++)
		m = m * 10 + (*s - '0');
	if (nd != 2)
		return false;

	if (*s == ':')
	{
		s++;
		for (nd = 0; nd < 2 && isdigit((unsigned char) *s); nd++, s++)
			sec = sec * 10 + (*s - '0');
		if (nd != 2)
			return false;
	}

	if (h > 24 || m > 59 || sec > 59 || (h == 24 && (m != 0 || sec != 0)))
		return false;

	*secs = h * 3600 + m * 60 + sec;
	*p = s;
	return true;
}

/* Format seconds since midnight as HH:MM, or HH:MM:SS when needed. */
static void
format_time_of_day(int secs, char *buf, size_t len)
{
	if (secs % 60 != 0)
		snprintf(buf, len, "%02d:%02d:%02d",
				 secs / 3600, (secs / 60) % 60, secs % 60);
	else
		snprintf(buf, len, "%02d:%02d", secs / 3600, (secs / 60) % 60);
}

/*
 * GUC check hook for pg_kpart.deny_partition_creation.
 *
 * Accepts a comma-separated list of "HH:MM[:SS]-HH:MM[:SS]" ranges. Empty
 * items are ignored; an empty value means no restriction. The parsed windows
 * are handed to the assign hook through *extra.
 */
static bool
check_deny_creation(char **newval, void **extra, GucSource source)
{
	const char *p = *newval;
	int			maxw = 1;
	KPartTimeWindows *w;

	if (p == NULL)
		p = "";

	for (; *p; p++)
		if (*p == ',')
			maxw++;

	w = (KPartTimeWindows *) KPART_GUC_MALLOC(offsetof(KPartTimeWindows, windows) +
											  maxw * sizeof(KPartTimeWindow));
	if (w == NULL)
		return false;
	w->nwindows = 0;

	p = (*newval != NULL) ? *newval : "";
	for (;;)
	{
		int			start,
					end;

		while (isspace((unsigned char) *p))
			p++;
		if (*p == '\0')
			break;
		if (*p == ',')
		{
			p++;
			continue;
		}

		if (!parse_time_of_day(&p, &start))
			goto syntax_error;
		while (isspace((unsigned char) *p))
			p++;
		if (*p != '-')
			goto syntax_error;
		p++;
		while (isspace((unsigned char) *p))
			p++;
		if (!parse_time_of_day(&p, &end))
			goto syntax_error;
		while (isspace((unsigned char) *p))
			p++;
		if (*p != ',' && *p != '\0')
			goto syntax_error;

		if (start == SECS_IN_DAY)
		{
			GUC_check_errdetail("24:00 is only allowed as the end of a time window.");
			KPART_GUC_FREE(w);
			return false;
		}
		if (start == end)
		{
			GUC_check_errdetail("A time window must not start and end at the same time.");
			KPART_GUC_FREE(w);
			return false;
		}

		Assert(w->nwindows < maxw);
		w->windows[w->nwindows].start = start;
		w->windows[w->nwindows].end = end;
		w->nwindows++;
	}

	*extra = w;
	return true;

syntax_error:
	GUC_check_errdetail("Expected a comma-separated list of time windows "
						"in the form HH:MM[:SS]-HH:MM[:SS].");
	KPART_GUC_FREE(w);
	return false;
}

static void
assign_deny_creation(const char *newval, void *extra)
{
	KPartTimeWindows *w = (KPartTimeWindows *) extra;

	deny_creation_windows = (w != NULL && w->nwindows > 0) ? w : NULL;
}

/*
 * Is the current wall-clock time, read in the server's log_timezone, inside
 * one of the forbidden windows? log_timezone is used rather than the session
 * TimeZone because the latter can be changed by any user to dodge the rule.
 * On a match, *hit is the matching window and *now_secs the current time of
 * day in seconds.
 */
static bool
in_deny_creation_window(const KPartTimeWindow **hit, int *now_secs)
{
	struct pg_tm tm;
	fsec_t		fsec;
	int			tz;
	int			t;
	int			i;

	if (deny_creation_windows == NULL)
		return false;

	if (timestamp2tm(GetCurrentTimestamp(), &tz, &tm, &fsec, NULL,
					 log_timezone) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));

	t = tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;

	for (i = 0; i < deny_creation_windows->nwindows; i++)
	{
		const KPartTimeWindow *w = &deny_creation_windows->windows[i];
		bool		inside;

		if (w->start < w->end)
			inside = (t >= w->start && t < w->end);
		else					/* wraps around midnight */
			inside = (t >= w->start || t < w->end);

		if (inside)
		{
			*hit = w;
			*now_secs = t;
			return true;
		}
	}
	return false;
}

/* "schema.rel" or "rel", as written by the user. */
static const char *
rangevar_display_name(const RangeVar *rv)
{
	if (rv == NULL)
		return "?";
	if (rv->schemaname != NULL)
		return psprintf("%s.%s", rv->schemaname, rv->relname);
	return rv->relname;
}

/*
 * Check whether parsetree creates a new partition (CREATE [FOREIGN] TABLE
 * ... PARTITION OF, or ALTER TABLE ... ATTACH PARTITION) while the current
 * time falls inside a forbidden window. If so, raise an error, or, when
 * pg_kpart.deny_partition_creation_lock_timeout is set (soft mode), emit a
 * NOTICE and return true: the caller then bounds the lock waits of the
 * statement. Return false when the statement is not restricted.
 */
static bool
check_partition_creation(Node *parsetree)
{
	RangeVar   *part = NULL;
	RangeVar   *parent = NULL;
	bool		attach = false;
	const KPartTimeWindow *hit;
	int			now_secs;
	char		sbuf[16],
				ebuf[16],
				nbuf[16];

	switch (nodeTag(parsetree))
	{
		case T_CreateStmt:
		case T_CreateForeignTableStmt:
			{
				/* CreateForeignTableStmt embeds a CreateStmt as first field */
				CreateStmt *cs = (CreateStmt *) parsetree;

				if (cs->partbound != NULL)
				{
					part = cs->relation;
					if (cs->inhRelations != NIL)
						parent = (RangeVar *) linitial(cs->inhRelations);
				}
			}
			break;
		case T_AlterTableStmt:
			{
				AlterTableStmt *ats = (AlterTableStmt *) parsetree;
				ListCell   *lc;

				/* Skip ALTER INDEX ... ATTACH PARTITION. */
#if PG_VERSION_NUM >= 140000
				if (ats->objtype != OBJECT_TABLE)
#else
				if (ats->relkind != OBJECT_TABLE)
#endif
					break;

				foreach(lc, ats->cmds)
				{
					AlterTableCmd *cmd = (AlterTableCmd *) lfirst(lc);

					if (cmd->subtype == AT_AttachPartition)
					{
						part = ((PartitionCmd *) cmd->def)->name;
						parent = ats->relation;
						attach = true;
						break;
					}
				}
			}
			break;
		default:
			break;
	}

	if (part == NULL)
		return false;

	if (!in_deny_creation_window(&hit, &now_secs))
		return false;

	format_time_of_day(hit->start, sbuf, sizeof(sbuf));
	format_time_of_day(hit->end, ebuf, sizeof(ebuf));
	format_time_of_day(now_secs, nbuf, sizeof(nbuf));

	if (pg_kpart_deny_lock_timeout > 0)
	{
		ereport(NOTICE,
				(attach ?
				 errmsg("attaching partition \"%s\" to table \"%s\" during a restricted time window",
						rangevar_display_name(part), rangevar_display_name(parent)) :
				 errmsg("creating partition \"%s\" of table \"%s\" during a restricted time window",
						rangevar_display_name(part), rangevar_display_name(parent)),
				 errdetail("Partition creation is restricted between %s and %s by pg_kpart.deny_partition_creation; current time is %s in time zone \"%s\". Lock waits are limited to %d ms by pg_kpart.deny_partition_creation_lock_timeout.",
						   sbuf, ebuf, nbuf, pg_get_timezone_name(log_timezone),
						   pg_kpart_deny_lock_timeout)));
		return true;
	}

	ereport(ERROR,
			(errcode(ERRCODE_PG_KPART_CREATION_DENIED),
			 attach ?
			 errmsg("attaching partition \"%s\" to table \"%s\" is not allowed at this time",
					rangevar_display_name(part), rangevar_display_name(parent)) :
			 errmsg("creation of partition \"%s\" of table \"%s\" is not allowed at this time",
					rangevar_display_name(part), rangevar_display_name(parent)),
			 errdetail("Partition creation is forbidden between %s and %s by pg_kpart.deny_partition_creation; current time is %s in time zone \"%s\".",
					   sbuf, ebuf, nbuf, pg_get_timezone_name(log_timezone)),
			 errhint("Retry outside of the forbidden time window.")));
	return false;				/* keep compiler quiet */
}

/*
 * Soft mode: limit lock_timeout to pg_kpart.deny_partition_creation_lock_timeout
 * for the statement, unless a lower lock_timeout is already in effect. The
 * setting is saved in a new GUC nest level; returns that level, to be
 * passed to AtEOXact_GUC() once the statement is done, or -1 when nothing
 * was changed. On error, transaction (or subtransaction) abort restores it.
 */
static int
limit_lock_timeout(void)
{
	int			nestlevel;
	char		buf[32];

	if (LockTimeout > 0 && LockTimeout <= pg_kpart_deny_lock_timeout)
		return -1;

	nestlevel = NewGUCNestLevel();
	snprintf(buf, sizeof(buf), "%d", pg_kpart_deny_lock_timeout);
	(void) set_config_option("lock_timeout", buf,
							 PGC_USERSET, PGC_S_SESSION,
							 GUC_ACTION_SAVE, true, 0, false);
	return nestlevel;
}

/* ---- utility hook ------------------------------------------------------- */

/* Is this an EXPLAIN without the ANALYZE option? */
static bool
is_explain_only(Node *parsetree)
{
	ListCell   *lc;
	bool		analyze = false;

	if (parsetree == NULL || !IsA(parsetree, ExplainStmt))
		return false;

	foreach(lc, ((ExplainStmt *) parsetree)->options)
	{
		DefElem    *opt = (DefElem *) lfirst(lc);

		if (strcmp(opt->defname, "analyze") == 0)
			analyze = defGetBoolean(opt);
	}
	return !analyze;
}

#if PG_VERSION_NUM >= 190000
/*
 * COPY <partitioned table> TO reads all the partitions without going through
 * the planner or the executor startup. COPY (query) TO does go through them.
 */
static void
check_copy_to(Node *parsetree)
{
	CopyStmt   *stmt = (CopyStmt *) parsetree;
	KPartViolation v = {0};
	List	   *leaves = NIL;

	if (parsetree == NULL || !IsA(parsetree, CopyStmt) ||
		stmt->is_from || stmt->relation == NULL)
		return;

	/* A missing table is reported by COPY itself. */
	v.root = RangeVarGetRelid(stmt->relation, AccessShareLock, true);
	if (!OidIsValid(v.root) ||
		get_rel_relkind(v.root) != RELKIND_PARTITIONED_TABLE ||
		!table_in_scope(v.root))
		return;

	/* Without any SELECT privilege, let COPY report the missing privilege. */
	if (pg_class_aclcheck(v.root, GetUserId(), ACL_SELECT) != ACLCHECK_OK &&
		pg_attribute_aclcheck_all(v.root, GetUserId(), ACL_SELECT,
								  ACLMASK_ANY) != ACLCHECK_OK)
		return;

	/* With row-level security, COPY runs a query, which is checked. */
	if (check_enable_rls(v.root, InvalidOid, true) == RLS_ENABLED)
		return;

	collect_leaf_partitions(v.root, pg_kpart_ignore_default,
							&leaves, &v.default_skipped);
	v.scanned = v.total = list_length(leaves);

	if (v.total >= 2 && v.total >= pg_kpart_min_partitions)
		kpart_report_violation(&v, kpart_elevel(false));
}
#endif

static void
pg_kpart_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
#if PG_VERSION_NUM >= 140000
						bool readOnlyTree,
#endif
						ProcessUtilityContext context,
						ParamListInfo params,
						QueryEnvironment *queryEnv,
						DestReceiver *dest,
						QueryCompletion *qc)
{
	bool		save_pending = explain_only_pending;
	int			guc_nestlevel = -1;

	/* Never interfere with pg_upgrade restoring the schema. */
	if (deny_creation_windows != NULL && !IsBinaryUpgrade &&
		check_partition_creation(pstmt->utilityStmt))
		guc_nestlevel = limit_lock_timeout();

#if PG_VERSION_NUM >= 190000
	if (kpart_check_wanted(pg_kpart_check_mode))
		check_copy_to(pstmt->utilityStmt);
#endif

	/*
	 * In planner mode, remember that the query about to be planned is only
	 * explained. In executor mode, EXEC_FLAG_EXPLAIN_ONLY tells it.
	 */
	if (pg_kpart_check_mode == KPART_CHECK_PLANNER)
		explain_only_pending = is_explain_only(pstmt->utilityStmt);

	PG_TRY();
	{
		if (prev_ProcessUtility_hook)
			prev_ProcessUtility_hook(pstmt, queryString,
#if PG_VERSION_NUM >= 140000
									 readOnlyTree,
#endif
									 context, params, queryEnv, dest, qc);
		else
			standard_ProcessUtility(pstmt, queryString,
#if PG_VERSION_NUM >= 140000
									readOnlyTree,
#endif
									context, params, queryEnv, dest, qc);
	}
	PG_FINALLY();
	{
		explain_only_pending = save_pending;
	}
	PG_END_TRY();

	/* Restore lock_timeout changed by the soft mode. */
	if (guc_nestlevel >= 0)
		AtEOXact_GUC(true, guc_nestlevel);
}

/* ---- pg_kpart_check() --------------------------------------------------- */

PG_FUNCTION_INFO_V1(pg_kpart_check);

/*
 * Error context for pg_kpart_check(): a syntax error position refers to the
 * checked query, not to the statement calling the function (same as SPI).
 */
static void
pg_kpart_check_error_callback(void *arg)
{
	const char *query = (const char *) arg;
	int			syntaxerrposition = geterrposition();

	if (syntaxerrposition > 0)
	{
		errposition(0);
		internalerrposition(syntaxerrposition);
		internalerrquery(query);
	}
	else
		errcontext("query checked by pg_kpart_check(): \"%s\"", query);
}

/*
 * pg_kpart_check(query text)
 *
 * Plan the query, without executing it, and return one row per referenced
 * partitioned table that the check would report. Nothing is returned when
 * the query passes. Parameters ($1, ...) are allowed; their types are
 * inferred, and without values the check is the plan-time one: run-time
 * pruning on the partition key makes a table accepted. The scoping and
 * counting settings apply (blacklist / whitelist, min_partitions,
 * max_scan_ratio, ignore_default_partition), but not pg_kpart.enabled nor
 * the superuser exemption: the function always checks.
 */
Datum
pg_kpart_check(PG_FUNCTION_ARGS)
{
	char	   *query = text_to_cstring(PG_GETARG_TEXT_PP(0));
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	TupleDesc	tupdesc;
	Tuplestorestate *tupstore;
	MemoryContext oldcxt;
	List	   *raw_parsetree_list;
	List	   *querytrees;
	Oid		   *paramTypes = NULL;
	int			numParams = 0;
	ListCell   *lc;
	ErrorContextCallback errcallback;

	/* Materialize-mode set-returning function. */
	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that cannot accept a set")));
	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not allowed in this context")));
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	oldcxt = MemoryContextSwitchTo(rsinfo->econtext->ecxt_per_query_memory);
	tupdesc = CreateTupleDescCopy(tupdesc);
	tupstore = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;
	MemoryContextSwitchTo(oldcxt);

	errcallback.callback = pg_kpart_check_error_callback;
	errcallback.arg = (void *) query;
	errcallback.previous = error_context_stack;
	error_context_stack = &errcallback;

	raw_parsetree_list = pg_parse_query(query);
	if (list_length(raw_parsetree_list) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("pg_kpart_check() expects exactly one SQL statement")));

#if PG_VERSION_NUM >= 150000
	querytrees = pg_analyze_and_rewrite_varparams(linitial_node(RawStmt, raw_parsetree_list),
												  query, &paramTypes, &numParams,
												  NULL);
#else
	querytrees = pg_rewrite_query(parse_analyze_varparams(linitial_node(RawStmt, raw_parsetree_list),
														  query, &paramTypes, &numParams));
#endif

	foreach(lc, querytrees)
	{
		Query	   *q = lfirst_node(Query, lc);
		PlannedStmt *pstmt;
		KPartContext cxt;
		ListCell   *lc2;

		if (q->commandType == CMD_UTILITY)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("pg_kpart_check() only checks SELECT, INSERT, UPDATE, DELETE and MERGE statements")));

		/* Plan through the planner hooks, but without reporting. */
		check_function_pending = true;
		check_function_depth = planner_depth;
		PG_TRY();
		{
			pstmt = pg_plan_query(q, query, CURSOR_OPT_PARALLEL_OK, NULL
#if PG_VERSION_NUM >= 190000
								  , NULL
#endif
				);
		}
		PG_FINALLY();
		{
			check_function_pending = false;
		}
		PG_END_TRY();

		/*
		 * The query is not executed, but tell nothing about tables the
		 * caller is not allowed to access, as EXPLAIN does.
		 */
#if PG_VERSION_NUM >= 160000
		(void) ExecCheckPermissions(pstmt->rtable, pstmt->permInfos, true);
#else
		(void) ExecCheckRTPerms(pstmt->rtable, true);
#endif

		if (!walk_planned_stmt(pstmt, &cxt))
			continue;

		foreach(lc2, kpart_find_violations(&cxt))
		{
			KPartViolation *v = (KPartViolation *) lfirst(lc2);
			Datum		values[6];
			bool		nulls[6] = {false, false, false, false, false, false};

			values[0] = ObjectIdGetDatum(v->root);
			values[1] = Int32GetDatum(v->scanned);
			values[2] = Int32GetDatum(v->total);
			values[3] = BoolGetDatum(v->default_skipped);
			values[4] = CStringGetTextDatum(kpart_partkeydef(v->root));
			values[5] = CStringGetTextDatum(kpart_violation_message(v));
			tuplestore_putvalues(tupstore, tupdesc, values, nulls);
		}
	}

	error_context_stack = errcallback.previous;

	return (Datum) 0;
}

/* ---- module init / fini ------------------------------------------------- */

void
_PG_init(void)
{
	GucContext context = PGC_USERSET;

	DefineCustomBoolVariable("pg_kpart.check_superuser",
							 "Apply the check to superusers as well.",
							 NULL,
							 &pg_kpart_check_superuser,
							 false,
							 PGC_SUSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("pg_kpart.nouser_change",
							 "Disallow non superusers to change the settings of the pg_kpart extension.",
							 NULL,
							 &pg_kpart_nouser_change,
							 false,
							 PGC_SUSET,
							 0,
							 NULL, NULL, NULL);

	if (pg_kpart_nouser_change)
		context = PGC_SUSET;

	DefineCustomBoolVariable("pg_kpart.enabled",
							 "Enable enforcement of partition-key usage.",
							 NULL,
							 &pg_kpart_enabled,
							 true,
							 context,
							 0,
							 NULL, NULL, NULL);
	DefineCustomIntVariable("pg_kpart.min_partitions",
							"Minimum number of leaf partitions before the check applies.",
							NULL,
							&pg_kpart_min_partitions,
							2, 1, INT_MAX,
							context,
							0,
							NULL, NULL, NULL);

	DefineCustomRealVariable("pg_kpart.max_scan_ratio",
							 "Fraction of the leaf partitions from which a scan is reported.",
							 "A query scanning at least this fraction of the leaf "
							 "partitions of a partitioned table is reported, as if "
							 "it scanned all of them. 1 means that only full scans "
							 "are reported.",
							 &pg_kpart_max_scan_ratio,
							 1.0, 0.0, 1.0,
							 context,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("pg_kpart.ignore_default_partition",
							 "Do not count the default partitions.",
							 "When on, the default partitions, with all the "
							 "partitions below them, are left out of both the "
							 "number of partitions scanned and the total number of "
							 "partitions of the table.",
							 &pg_kpart_ignore_default,
							 false,
							 context,
							 0,
							 NULL, NULL, NULL);

	DefineCustomEnumVariable("pg_kpart.message_level",
							 "Message level emitted when a full partition scan is detected.",
							 NULL,
							 &pg_kpart_message_level,
							 ERROR,
							 message_level_options,
							 context,
							 0,
							 NULL, NULL, NULL);

	DefineCustomEnumVariable("pg_kpart.check_mode",
							 "When the partition-key check is done.",
							 "planner: when the query is planned; executor: at "
							 "executor startup, after initial partition pruning, "
							 "so at each execution of a cached plan.",
							 &pg_kpart_check_mode,
							 KPART_CHECK_EXECUTOR,
							 check_mode_options,
							 context,
							 0,
							 NULL, NULL, NULL);

	DefineCustomEnumVariable("pg_kpart.explain_message_level",
							 "Message level emitted for a plain EXPLAIN of a full partition scan.",
							 "Used for EXPLAIN without ANALYZE, which does not run "
							 "the query, when lower than pg_kpart.message_level, so "
							 "that the plan can still be displayed.",
							 &pg_kpart_explain_message_level,
							 WARNING,
							 message_level_options,
							 context,
							 0,
							 NULL, NULL, NULL);

	DefineCustomStringVariable("pg_kpart.blacklisted",
							   "Comma-separated partitioned tables the check "
							   "applies to (sub-partitions included).",
							   "When set, the check is applied only to these tables; "
							   "pg_kpart.whitelisted is ignored. Empty means all "
							   "partitioned tables.",
							   &pg_kpart_blacklist,
							   "",
							   context,
							   GUC_LIST_INPUT,
							   NULL, NULL, NULL);

	DefineCustomStringVariable("pg_kpart.whitelisted",
							   "Comma-separated partitioned tables exempt from the "
							   "check (sub-partitions included).",
							   "Ignored when pg_kpart.blacklisted is set.",
							   &pg_kpart_whitelist,
							   "",
							   context,
							   GUC_LIST_INPUT,
							   NULL, NULL, NULL);

	DefineCustomStringVariable("pg_kpart.exempt_roles",
							   "Comma-separated roles whose members are exempt from the check.",
							   "Membership is checked for the current user, directly or "
							   "through other roles; superuser status alone does not "
							   "exempt. Unknown roles are ignored.",
							   &pg_kpart_exempt_roles,
							   "",
							   context,
							   GUC_LIST_INPUT,
							   check_exempt_roles, NULL, NULL);

	DefineCustomStringVariable("pg_kpart.exempt_applications",
							   "Comma-separated application_name values exempt from the check.",
							   "An item ending with * matches the names starting with "
							   "what precedes it; otherwise the match is exact and "
							   "case-sensitive.",
							   &pg_kpart_exempt_applications,
							   "",
							   context,
							   GUC_LIST_INPUT,
							   check_exempt_applications, NULL, NULL);

	DefineCustomStringVariable("pg_kpart.deny_partition_creation",
							   "Comma-separated time-of-day windows during which "
							   "partition creation is forbidden.",
							   "Each window is HH:MM[:SS]-HH:MM[:SS], start included, "
							   "end excluded, evaluated in log_timezone; a window may "
							   "wrap around midnight (e.g. 22:00-06:00). Applies to "
							   "CREATE TABLE ... PARTITION OF and ALTER TABLE ... "
							   "ATTACH PARTITION, for all roles. Empty means no "
							   "restriction.",
							   &pg_kpart_deny_creation,
							   "",
							   context,
							   GUC_LIST_INPUT,
							   check_deny_creation,
							   assign_deny_creation,
							   NULL);

	DefineCustomIntVariable("pg_kpart.deny_partition_creation_lock_timeout",
							"Soft mode for pg_kpart.deny_partition_creation: limit "
							"lock waits instead of rejecting.",
							"When greater than 0, a partition creation inside a "
							"forbidden window is allowed with a NOTICE, and "
							"lock_timeout is limited to this value for the "
							"statement. 0 rejects the statement.",
							&pg_kpart_deny_lock_timeout,
							0, 0, INT_MAX,
							context,
							GUC_UNIT_MS,
							NULL, NULL, NULL);

#if PG_VERSION_NUM >= 150000
	MarkGUCPrefixReserved("pg_kpart");
#else
	EmitWarningsOnPlaceholders("pg_kpart");
#endif

	prev_planner_hook = planner_hook;
	planner_hook = pg_kpart_planner;

	prev_ProcessUtility_hook = ProcessUtility_hook;
	ProcessUtility_hook = pg_kpart_ProcessUtility;

	prev_ExecutorStart_hook = ExecutorStart_hook;
	ExecutorStart_hook = pg_kpart_ExecutorStart;
}

void
_PG_fini(void)
{
	planner_hook = prev_planner_hook;
	ProcessUtility_hook = prev_ProcessUtility_hook;
	ExecutorStart_hook = prev_ExecutorStart_hook;
}

