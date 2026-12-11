/*-------------------------------------------------------------------------
 *
 * pg_skipscan_guard.c
 *		Correct the cost of a btree skip scan that filters on columns after
 *		the skipped one: raise its startup cost, so that a consumer that
 *		stops at the first match does not make it look free (rule 1), and
 *		cap its total cost by the cost of scanning the range its equality
 *		prefix selects (rule 2, see prefix_range_cost()).
 *
 * Background.  In PostgreSQL 18 a btree index scan can skip a leading index
 * column that has no qual ("skip array") and still apply quals on the columns
 * after it.  Both rules below apply to an index path whose leading columns
 * 0..m-1 are fixed by equality, whose column m has no qual, and which has a
 * qual on some later column.
 *
 * Rule 1, first match.  Several consumers stop at the first match and charge
 * only part of a path's run cost:
 *
 *	- ORDER BY ... LIMIT, through the fraction of output rows it needs;
 *	- the inner side of a semi, anti or inner-unique nested loop (EXISTS,
 *	  IN, NOT EXISTS), through 2 / (expected matches + 1);
 *	- cursors and other fractional paths.
 *
 * All of them assume that matching rows are spread evenly over the scan, and
 * all of them charge the startup cost in full.  When the suffix quals
 * determine the skipped column (a document determines its period), every
 * match sits in one group of the skipped column, and the scan has to visit,
 * on average, half of the groups before the first match.  Consumers that read
 * every row are not affected: they pay the total cost anyway.  We estimate
 *
 *		X_pref = ndistinct(x_0 .. x_{m-1})			  exponential backoff
 *		X_full = ndistinct(X_pref, x_m)				  exponential backoff
 *		S	   = X_full / X_pref					  groups of x_m per prefix
 *		D	   = first_match_fraction * S			  descents before a match
 *
 * and require the index startup cost to be at least the cost of D descents
 * plus the leaf pages they touch (first_match_cost()).
 *
 * Rule 2, range cap.  btcostestimate() charges a skip scan for one descent
 * per distinct value of the skipped column in the whole table.  When the
 * equality prefix selects a small group, which holds only a few of those
 * values, the estimate can exceed the cost of reading that group by orders of
 * magnitude, and a nested loop over the index loses to a scan of millions of
 * rows.  Yet the scan never has to read more than that range: when skipping
 * does not pay, nbtree moves along the leaf level instead of descending.  So
 * the cost of the same index scan with the prefix quals only, plus one
 * operator charge per suffix qual for every entry of the range, caps the
 * total cost of the skip scan (prefix_range_cost()).  btcostestimate() falls
 * back to range-scan costing by itself only when the descents exceed the
 * number of index pages, so large indexes are the ones that need the cap.
 *
 * Combined: the total is lowered to the cap; the startup is raised to the
 * first-match cost, but not above the cap; the total never falls below the
 * startup.
 *
 * Exponential backoff: sort the per-column ndistinct values in descending
 * order and combine them as d1 * d2^(1/2) * d3^(1/4) * ..., clamped to the
 * number of rows.  Extended statistics are not used yet.
 *
 * The module installs get_relation_info_hook and replaces the cost estimator
 * of btree indexes with a wrapper around btcostestimate().  This happens
 * before any path is built, so add_path() compares the corrected costs.
 *
 * Copyright (c) 2026, Andrei Lepikhov
 * Distributed under the PostgreSQL License, see LICENSE.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/stratnum.h"
#include "catalog/pg_am_d.h"
#include "fmgr.h"
#include "nodes/makefuncs.h"
#include "nodes/pathnodes.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/plancat.h"
#include "parser/parsetree.h"
#include "utils/guc.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/selfuncs.h"
#include "utils/spccache.h"

PG_MODULE_MAGIC_EXT(.name = "pg_skipscan_guard",.version = "0.1");

/* Same value as in selfuncs.c, where it is not exported. */
#define GUARD_PAGE_CPU_MULTIPLIER 50.0

static bool guard_enabled = true;
static double guard_first_match_fraction = 0.5;
static bool guard_report = false;
static bool guard_range_cap = true;

static get_relation_info_hook_type prev_get_relation_info_hook = NULL;

void		_PG_init(void);

static void guard_get_relation_info(PlannerInfo *root, Oid relationObjectId,
									bool inhparent, RelOptInfo *rel);
static void guard_btcostestimate(PlannerInfo *root, IndexPath *path,
								 double loop_count, Cost *indexStartupCost,
								 Cost *indexTotalCost,
								 Selectivity *indexSelectivity,
								 double *indexCorrelation, double *indexPages);


/*
 * Does this index clause fix its column with an equality operator?
 */
static bool
clause_is_equality(IndexOptInfo *index, IndexClause *iclause)
{
	ListCell   *lc;

	foreach(lc, iclause->indexquals)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		Expr	   *clause = rinfo->clause;

		if (IsA(clause, OpExpr) &&
			get_op_opfamily_strategy(((OpExpr *) clause)->opno,
									 index->opfamily[iclause->indexcol]) ==
			BTEqualStrategyNumber)
			return true;
	}
	return false;
}

/*
 * Find the skipped column of the pattern described in the file header.
 *
 * Returns the zero-based column number, or -1 if the path does not match:
 * some leading column is not fixed by equality, there is no column without
 * quals, no qual follows that column, or a row comparison spans columns.
 */
static int
find_skipped_column(IndexOptInfo *index, IndexPath *path)
{
	bool	   *has_qual;
	bool	   *has_eq;
	int			ncols = index->nkeycolumns;
	int			skipcol = -1;
	ListCell   *lc;

	has_qual = palloc0_array(bool, ncols);
	has_eq = palloc0_array(bool, ncols);

	foreach(lc, path->indexclauses)
	{
		IndexClause *iclause = lfirst_node(IndexClause, lc);

		if (iclause->indexcols != NIL)
			goto nomatch;		/* row comparison */
		has_qual[iclause->indexcol] = true;
		if (clause_is_equality(index, iclause))
			has_eq[iclause->indexcol] = true;
	}

	for (int col = 0; col < ncols; col++)
	{
		if (!has_qual[col])
		{
			skipcol = col;
			break;
		}
		if (!has_eq[col])
			goto nomatch;		/* range on a leading column: not handled */
	}
	if (skipcol < 0)
		goto nomatch;

	for (int col = skipcol + 1; col < ncols; col++)
	{
		if (has_qual[col])
		{
			pfree(has_qual);
			pfree(has_eq);
			return skipcol;
		}
	}

nomatch:
	pfree(has_qual);
	pfree(has_eq);
	return -1;
}

/*
 * ndistinct of a plain index column, from the table's statistics.
 *
 * Returns false for expression columns and for columns without statistics.
 */
static bool
index_column_ndistinct(PlannerInfo *root, IndexOptInfo *index, int indexcol,
					   double *ndistinct)
{
	AttrNumber	attno = index->indexkeys[indexcol];
	RangeTblEntry *rte;
	Oid			vartype;
	int32		vartypmod;
	Oid			varcollid;
	Var		   *var;
	VariableStatData vardata;
	bool		isdefault;

	if (attno <= 0)
		return false;			/* expression or system column */

	rte = planner_rt_fetch(index->rel->relid, root);
	get_atttypetypmodcoll(rte->relid, attno, &vartype, &vartypmod, &varcollid);
	var = makeVar(index->rel->relid, attno, vartype, vartypmod, varcollid, 0);

	examine_variable(root, (Node *) var, 0, &vardata);
	*ndistinct = get_variable_numdistinct(&vardata, &isdefault);
	ReleaseVariableStats(vardata);

	return !isdefault;
}

static int
cmp_double_desc(const void *a, const void *b)
{
	double		da = *(const double *) a;
	double		db = *(const double *) b;

	return (da < db) - (da > db);
}

/*
 * Combine per-column ndistinct values by exponential backoff:
 * d1 * d2^(1/2) * d3^(1/4) * ..., with d1 >= d2 >= ..., clamped to
 * [1, maxrows].  The array is sorted in place.
 */
static double
ndistinct_backoff(double *nd, int n, double maxrows)
{
	double		result = 1.0;
	double		exponent = 1.0;

	qsort(nd, n, sizeof(double), cmp_double_desc);
	for (int i = 0; i < n; i++)
	{
		result *= pow(Max(nd[i], 1.0), exponent);
		exponent /= 2.0;
	}

	if (maxrows >= 1.0)
		result = Min(result, maxrows);
	return Max(result, 1.0);
}

/*
 * Cost estimator for btree indexes: btcostestimate() plus the startup guard.
 */
/*
 * Rule 2: an upper bound for the total cost of a skip scan.
 *
 * Whatever the skip array does, the scan never has to read more of the index
 * than the range that the equality prefix selects: when skipping does not
 * pay, nbtree moves along the leaf level instead of descending.  So the cost
 * of the same index scan with the prefix quals only, plus the evaluation of
 * the suffix quals on every entry of that range, bounds the skip scan from
 * above.
 *
 * btcostestimate() multiplies the number of descents by the table-wide
 * ndistinct of the skipped column.  When the prefix selects a small group,
 * which holds only a few values of that column, the estimate can exceed this
 * bound by orders of magnitude, and a nested loop over the index loses to a
 * scan of millions of rows.
 */
static Cost
prefix_range_cost(PlannerInfo *root, IndexPath *path, double loop_count,
				  int skipcol)
{
	IndexOptInfo *index = path->indexinfo;
	IndexPath	prefix = *path;
	List	   *prefix_clauses = NIL;
	int			nsuffix = 0;
	ListCell   *lc;
	Cost		startup;
	Cost		total;
	Selectivity sel;
	double		corr;
	double		pages;
	double		tuples;

	foreach(lc, path->indexclauses)
	{
		IndexClause *iclause = lfirst_node(IndexClause, lc);

		if (iclause->indexcol < skipcol)
			prefix_clauses = lappend(prefix_clauses, iclause);
		else
			nsuffix += list_length(iclause->indexquals);
	}
	prefix.indexclauses = prefix_clauses;

	btcostestimate(root, &prefix, loop_count, &startup, &total, &sel, &corr,
				   &pages);
	list_free(prefix_clauses);

	tuples = clamp_row_est(sel * index->rel->tuples);
	return total + tuples * nsuffix * cpu_operator_cost;
}

/*
 * Rule 1: the cost of the descents before the first match, or -1 if the
 * rule does not apply.  See the file header.
 */
static Cost
first_match_cost(PlannerInfo *root, IndexOptInfo *index, int skipcol,
				 double *x_pref_out, double *nd_skip_out, double *groups_out)
{
	double	   *nd;
	double		x_pref;
	double		x_full;
	double		pair[2];
	double		nd_skip;
	double		maxrows;
	double		groups;
	double		descents;
	double		leaf_pages;
	double		group_tuples;
	double		pages;
	double		descent_cpu;
	double		cpu;
	double		spc_random_page_cost;
	double		spc_seq_page_cost;

	/* skipcol + 1 values: prefix columns, then the skipped column */
	nd = palloc_array(double, skipcol + 1);
	for (int col = 0; col <= skipcol; col++)
	{
		if (!index_column_ndistinct(root, index, col, &nd[col]))
		{
			if (guard_report)
				elog(NOTICE, "skipscan_guard: index \"%s\": no ndistinct for column %d, first-match rule not applied",
					 get_rel_name(index->indexoid), col + 1);
			pfree(nd);
			return -1;
		}
	}

	maxrows = index->rel->tuples > 0 ? index->rel->tuples : index->tuples;

	nd_skip = nd[skipcol];
	pair[1] = nd_skip;
	x_pref = (skipcol > 0) ? ndistinct_backoff(nd, skipcol, maxrows) : 1.0;
	pair[0] = x_pref;
	x_full = ndistinct_backoff(pair, 2, maxrows);
	pfree(nd);

	groups = x_full / x_pref;	/* S */
	*x_pref_out = x_pref;
	*nd_skip_out = nd_skip;
	*groups_out = groups;

	descents = guard_first_match_fraction * groups;		/* D */
	if (descents <= 1.0)
		return -1;				/* btcostestimate already charged one */

	/*
	 * Each descent costs what btcostestimate charges for one: about log2(N)
	 * comparisons plus a per-page CPU charge for the tree height and the
	 * leaf.  It also reads a leaf page.
	 *
	 * When several groups share a leaf page, the scan moves along the leaf
	 * level instead of descending, so neither term can exceed what reading
	 * the same fraction of the prefix group costs: its leaf pages, and one
	 * index tuple charge per entry.
	 */
	descent_cpu = ceil(log(index->tuples) / log(2.0)) * cpu_operator_cost +
		(Max(index->tree_height, 0) + 1) * GUARD_PAGE_CPU_MULTIPLIER *
		cpu_operator_cost;
	leaf_pages = Max(index->pages / x_pref, 1.0);
	group_tuples = index->tuples / x_pref;

	pages = Min(descents, guard_first_match_fraction * leaf_pages);
	pages = Max(pages, 1.0);
	cpu = Min(descents * descent_cpu,
			  descent_cpu +
			  guard_first_match_fraction * group_tuples * cpu_index_tuple_cost);

	get_tablespace_page_costs(index->reltablespace,
							  &spc_random_page_cost, &spc_seq_page_cost);

	return cpu + pages * spc_random_page_cost;
}

/*
 * Cost estimator for btree indexes: btcostestimate() plus both rules.
 */
static void
guard_btcostestimate(PlannerInfo *root, IndexPath *path, double loop_count,
					 Cost *indexStartupCost, Cost *indexTotalCost,
					 Selectivity *indexSelectivity, double *indexCorrelation,
					 double *indexPages)
{
	IndexOptInfo *index = path->indexinfo;
	int			skipcol;
	Cost		old_startup;
	Cost		old_total;
	Cost		cap = -1;
	Cost		guard = -1;
	Cost		startup;
	Cost		total;
	double		x_pref = 0;
	double		nd_skip = 0;
	double		groups = 0;

	btcostestimate(root, path, loop_count, indexStartupCost, indexTotalCost,
				   indexSelectivity, indexCorrelation, indexPages);

	/*
	 * No check of pathkeys here: a parameterized inner path of a semi join
	 * usually has none, yet the join stops at its first match just as LIMIT
	 * does.  A consumer that reads every row pays the total cost, which the
	 * first-match rule does not lower.
	 */
	if (!guard_enabled)
		return;
	if (index->tuples < 2 || index->pages < 1)
		return;

	skipcol = find_skipped_column(index, path);
	if (skipcol < 0)
		return;

	old_startup = *indexStartupCost;
	old_total = *indexTotalCost;

	if (guard_range_cap)
		cap = prefix_range_cost(root, path, loop_count, skipcol);
	if (guard_first_match_fraction > 0)
		guard = first_match_cost(root, index, skipcol,
								 &x_pref, &nd_skip, &groups);

	/*
	 * Combine: the bound lowers the total; the first-match charge raises the
	 * startup, but never above the bound, because reading the whole prefix
	 * range always finds the first match if there is one.  The total never
	 * falls below the startup.
	 */
	total = old_total;
	startup = old_startup;
	if (cap >= 0 && cap < total)
		total = cap;
	if (guard > startup)
		startup = guard;
	if (cap >= 0 && startup > cap)
		startup = Max(cap, old_startup);
	if (total < startup)
		total = startup;

	*indexStartupCost = startup;
	*indexTotalCost = total;

	if (guard_report)
		elog(NOTICE, "skipscan_guard: index \"%s\" skips column %d: X_pref=%.0f ndistinct=%.0f S=%.1f first-match=%.2f range-cap=%.2f startup %.2f -> %.2f total %.2f -> %.2f",
			 get_rel_name(index->indexoid), skipcol + 1, x_pref, nd_skip,
			 groups, guard, cap,
			 old_startup, startup, old_total, total);
}

/*
 * Replace the cost estimator of the relation's btree indexes.
 *
 * Only indexes that still use the stock btcostestimate are touched, so
 * another module that has installed its own estimator keeps it.
 */
static void
guard_get_relation_info(PlannerInfo *root, Oid relationObjectId,
						bool inhparent, RelOptInfo *rel)
{
	ListCell   *lc;

	if (prev_get_relation_info_hook)
		prev_get_relation_info_hook(root, relationObjectId, inhparent, rel);

	if (!guard_enabled)
		return;

	foreach(lc, rel->indexlist)
	{
		IndexOptInfo *index = lfirst_node(IndexOptInfo, lc);

		if (index->relam == BTREE_AM_OID &&
			index->amcostestimate == btcostestimate)
			index->amcostestimate = guard_btcostestimate;
	}
}

void
_PG_init(void)
{
	DefineCustomBoolVariable("skipscan_guard.enabled",
							 "Charge the expected descents before the first match to the startup cost of a btree skip scan.",
							 NULL,
							 &guard_enabled,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomRealVariable("skipscan_guard.first_match_fraction",
							 "Fraction of the skipped column's groups scanned before the first match.",
							 "0.5 assumes the matches sit in one group at a uniformly random position.",
							 &guard_first_match_fraction,
							 0.5,
							 0.0,
							 1.0,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("skipscan_guard.range_cap",
							 "Cap the total cost of a btree skip scan by the cost of scanning the range its equality prefix selects.",
							 NULL,
							 &guard_range_cap,
							 true,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("skipscan_guard.report",
							 "Report every cost adjustment as a NOTICE.",
							 NULL,
							 &guard_report,
							 false,
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	MarkGUCPrefixReserved("skipscan_guard");

	prev_get_relation_info_hook = get_relation_info_hook;
	get_relation_info_hook = guard_get_relation_info;
}
