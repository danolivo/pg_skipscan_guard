# pg_skipscan_guard

A PostgreSQL 18 module that corrects two errors in how the planner costs a
btree skip scan:

1. **First match.** `ORDER BY ... LIMIT`, `EXISTS` and other consumers that
   stop at the first match make a skip scan look almost free when its matches
   sit in one group of the skipped column.
2. **Range cap.** The number of descents is taken from the table-wide
   ndistinct of the skipped column, even when the equality prefix selects a
   small group that holds only a few of its values. A skip scan can then cost
   hundreds of times more than reading that group, and a nested loop over the
   index loses to a scan of millions of rows.

## The problem

PostgreSQL 18 can scan a btree index while skipping a leading column that has
no qual, and still apply quals on the columns after it. Take an index
`(part, ts, doc_type, doc_id, line)` and the query

```sql
SELECT * FROM t
WHERE part = 0 AND doc_type = 1200 AND doc_id = $1
ORDER BY ts LIMIT 1;
```

The scan keeps the index order, so it needs no sort, and under `LIMIT 1` the
planner charges it only for the expected share of its output: one row of 400,
about 1/401 of the run cost. That share assumes the 400 matching rows are
spread evenly over the scan.

They are not. A document has one timestamp, so all its rows sit in a single
`ts` group. Before reaching it, the scan descends once into every earlier
group. With 25 000 groups that means, on average, 12 500 descents for one row.
Meanwhile, an index on `(part, doc_type, doc_id, line)` would read the 400 rows
directly and sort them in microseconds; the planner rejects it because a
blocking sort gains nothing from `LIMIT`.

This pattern is common in accounting schemas, where a register row carries
both the document that produced it and that document's period.

`LIMIT` is not the only consumer that charges a path for a fraction of its
run. A semi, anti or inner-unique nested loop (`EXISTS`, `IN`, `NOT EXISTS`)
charges its inner side `2 / (expected matches + 1)` of the run cost per
probe, cursors and fractional subqueries do the same, and all of them charge
the startup cost in full. The same even-spread assumption breaks in the same
way, so the module works on the startup cost, which every such consumer
pays. Consumers that read every row pay the total cost and are unaffected.

## Rule 1: first match

For an index path that

* fixes columns `x1 .. x(m-1)` with equality,
* has no qual on column `xm`,
* and has a qual on some column after `xm`,

the module estimates

```
X_pref = ndistinct(x1 .. x(m-1))       exponential backoff over the columns
X_full = ndistinct(X_pref, xm)          exponential backoff over two values
S      = X_full / X_pref                groups of xm within one prefix group
D      = first_match_fraction * S       descents before the first match
```

and requires the index startup cost to be at least the cost of `D` descents.
Each descent costs what `btcostestimate()` charges for one (log2 N comparisons
plus a per-page CPU charge) and reads a leaf page. When several groups share a
leaf page, the charge is capped by the cost of reading the same fraction of the
prefix group: its leaf pages and one tuple charge per entry. The total cost
only changes if it would fall below the new startup cost.

Exponential backoff sorts the per-column ndistinct values in descending order
and combines them as `d1 * d2^(1/2) * d3^(1/4) * ...`, clamped to the row
count. Extended statistics are not used yet.

`first_match_fraction = 0.5` means "the matches sit in one group at a uniformly
random position". It is the expected cost under full dependence between the
suffix quals and `xm`. When the suffix quals match in almost every group, the
rule is pessimistic: the skip scan then needs one descent, yet it is charged
for `S/2`. It still wins whenever every alternative costs more than that,
which is the usual case, because those alternatives have to read and sort all
matching rows.

## Rule 2: range cap

Whatever the skip array does, the scan never has to read more of the index
than the range its equality prefix selects: when skipping does not pay,
nbtree moves along the leaf level instead of descending. The module therefore
costs the same index scan a second time with the prefix quals only, adds one
operator charge per suffix qual for every entry of that range, and uses the
result as an upper bound for the total cost of the skip scan. The startup cost
from rule 1 is capped by the same bound.

The problem this fixes looks like this. A register has an index on
`(part, dimension, period, record_type, record_id, line)` and the query asks
for the rows of two record types whose dimension is in a small temporary
table:

```sql
SELECT ... FROM register r
WHERE part = 0 AND (record_type = 3 OR record_type = 5)
  AND EXISTS (SELECT 1 FROM dims d WHERE d.dimension = r.dimension);
```

PostgreSQL 18 turns the `OR` into `record_type = ANY('{3,5}')`, which becomes
a skip-scan key behind `period`. Each probe of a nested loop is then charged
for about `ndistinct(period) * 2` descents, although one dimension holds a
handful of rows and periods. `btcostestimate()` falls back to range-scan
costing only when the descents exceed the number of index pages, so large
indexes are the ones hit.

In a synthetic register of 3 million rows (300 000 dimensions of 10 rows,
5 004 periods) every probe is charged 3 194, as if it descended about 10 000
times, while the executor descends once: 141 index searches for 141 probes.
The planner picks a hash semi join over a bitmap scan of 1.2 million rows,
320 ms, instead of the nested loop, 1.7 ms. With the cap a probe costs 4.62
and the nested loop wins. The regression test reproduces the same shape on
500 000 rows.

Full plans, before and after, and the script that builds the data:
[wiki: Range cap example](https://github.com/danolivo/pg_skipscan_guard/wiki/Range-cap-example).

## How it hooks in

`get_relation_info_hook` replaces the cost estimator of each btree index with
a wrapper around `btcostestimate()`. `cost_index()` calls the estimator through
that pointer, so the corrected numbers reach `add_path()` before any path is
compared or discarded. Indexes whose estimator another module has already
replaced are left alone.

## Usage

```sql
LOAD 'pg_skipscan_guard';                 -- or shared_preload_libraries
SET skipscan_guard.report = on;           -- NOTICE on every adjustment
```

| Parameter | Default | Meaning |
|---|---|---|
| `skipscan_guard.enabled` | `on` | Apply both rules |
| `skipscan_guard.range_cap` | `on` | Apply rule 2 |
| `skipscan_guard.first_match_fraction` | `0.5` | Share of `S` scanned before the first match, 0..1; 0 switches rule 1 off |
| `skipscan_guard.report` | `off` | Report each adjustment as a NOTICE |

## Build

```sh
make PG_CONFIG=/path/to/pg_config
make PG_CONFIG=/path/to/pg_config install
make PG_CONFIG=/path/to/pg_config installcheck
```

Requires PostgreSQL 18.

## Lab

`lab/` holds a 10-million-row synthetic table (25 000 documents, 400 lines
each) and two queries. Results on REL_18_STABLE (18.7, assert-enabled `-O1`
build, data in memory, no parallel workers):

| query | guard | plan | estimate | index searches | time |
|---|---|---|--:|--:|--:|
| one document, `ORDER BY ts LIMIT 1` | off | skip scan on `t_ts_doc` | 240.89 | 24 000 | 125 ms |
| | on | `t_doc` + top-N sort | 727.50 | 1 | 2.4 ms |
| `line = 7`, `ORDER BY ts LIMIT 1` | off | skip scan on `t_ts_doc` | 14.06 | 1 | 0.05 ms |
| | on | skip scan on `t_ts_doc` | 56 967.86 | 1 | 0.02 ms |

200 random documents looked up one by one: 11.9 s without the guard,
0.16 s with it.

The second query shows the cost of the rule: the estimate is far too high,
yet the skip scan survives because every alternative is worse.

The regression test has an `EXISTS` case: 20 documents probed against a
100 000-row register that has only the `(part, ts, ...)` index. Without the
guard the planner takes a nested-loop semi join with the skip scan inside,
about 370 index pages per probe, 62–70 ms; with it, a hashed sequential scan,
20 ms.

## Limitations

* Only the first skipped column is modelled. Further skipped columns between
  it and the last qual make the real cost higher.
* A range on a leading column, or a skipped column that carries only an
  inequality, is not handled.
* Expression index columns, and columns without statistics, are left alone.
* `ndistinct` comes from `ANALYZE`, which tends to underestimate columns with
  many distinct values. An underestimated `S` weakens the guard in proportion.
* Exponential backoff assumes the prefix and `xm` are correlated. With
  `ndistinct(xm) > X_pref` it gives `S = ndistinct(xm) / sqrt(X_pref)`, which
  is larger than the independence estimate `ndistinct(xm) / X_pref`.
* The same problem exists for a plain index scan with a filter that
  correlates with the index order. That case is not covered yet.

## Licence

PostgreSQL Licence, see `LICENSE`.
