LOAD 'pg_skipscan_guard';

-- 2 000 documents with 50 lines each.  A document determines its timestamp.
CREATE TABLE reg AS
SELECT 0 AS part,
       timestamp '2024-01-01' + d * interval '17 min' AS ts,
       1200 AS doc_type,
       md5(d::text)::uuid AS doc_id,
       l AS line
FROM generate_series(1, 2000) d, generate_series(1, 50) l;
CREATE INDEX reg_ts_doc ON reg (part, ts, doc_type, doc_id, line);
CREATE INDEX reg_doc    ON reg (part, doc_type, doc_id, line);
-- Fix the statistics that the cost model depends on
ALTER TABLE reg ALTER COLUMN ts SET (n_distinct = 2000);
ALTER TABLE reg ALTER COLUMN doc_id SET (n_distinct = 2000);
VACUUM ANALYZE reg;
SET max_parallel_workers_per_gather = 0;

-- One document under ORDER BY ts LIMIT 1.
-- Without the guard the planner takes the skip scan over reg_ts_doc.
SET skipscan_guard.enabled = off;
EXPLAIN (COSTS OFF)
SELECT * FROM reg
WHERE part = 0 AND doc_type = 1200 AND doc_id = md5('1500')::uuid
ORDER BY ts LIMIT 1;

-- With the guard it reads the document by reg_doc and sorts 50 rows.
SET skipscan_guard.enabled = on;
EXPLAIN (COSTS OFF)
SELECT * FROM reg
WHERE part = 0 AND doc_type = 1200 AND doc_id = md5('1500')::uuid
ORDER BY ts LIMIT 1;

-- Same answer either way
SELECT ts, line FROM reg
WHERE part = 0 AND doc_type = 1200 AND doc_id = md5('1500')::uuid
ORDER BY ts, line LIMIT 1;

-- A suffix qual that matches in every ts group: the skip scan stays.
EXPLAIN (COSTS OFF)
SELECT * FROM reg
WHERE part = 0 AND doc_type = 1200 AND line = 7
ORDER BY ts LIMIT 1;

-- The guard reports only when it applies.
SET skipscan_guard.report = on;

-- count(*) reads every row: the guard reports, but the plan cannot change.
EXPLAIN (COSTS OFF)
SELECT count(*) FROM reg
WHERE part = 0 AND doc_type = 1200 AND doc_id = md5('1500')::uuid;

-- A range on the leading column is outside the model.
EXPLAIN (COSTS OFF)
SELECT * FROM reg
WHERE part >= 0 AND doc_type = 1200 AND doc_id = md5('1500')::uuid
ORDER BY ts LIMIT 1;

-- A fraction of zero switches the charge off.
SET skipscan_guard.first_match_fraction = 0;
SET skipscan_guard.report = off;
EXPLAIN (COSTS OFF)
SELECT * FROM reg
WHERE part = 0 AND doc_type = 1200 AND doc_id = md5('1500')::uuid
ORDER BY ts LIMIT 1;
RESET skipscan_guard.first_match_fraction;

-- Out-of-range fraction is rejected
SET skipscan_guard.first_match_fraction = 1.5;

-- EXISTS: the inner side of a semi join stops at the first match, and the
-- nested loop charges only 2 / (matches + 1) of the inner run cost.  The
-- inner path has no pathkeys, yet the guard must apply.  Leave only the
-- (part, ts, ...) index, so the alternative is a hashed seq scan.
DROP INDEX reg_doc;
CREATE TABLE docs AS
SELECT md5((d * 97)::text)::uuid AS doc_id FROM generate_series(1, 20) d;
VACUUM ANALYZE docs;

SET skipscan_guard.enabled = off;
EXPLAIN (COSTS OFF)
SELECT count(*) FROM docs
WHERE EXISTS (SELECT 1 FROM reg
              WHERE part = 0 AND doc_type = 1200 AND reg.doc_id = docs.doc_id);

SET skipscan_guard.enabled = on;
EXPLAIN (COSTS OFF)
SELECT count(*) FROM docs
WHERE EXISTS (SELECT 1 FROM reg
              WHERE part = 0 AND doc_type = 1200 AND reg.doc_id = docs.doc_id);

-- Same answer either way
SELECT count(*) FROM docs
WHERE EXISTS (SELECT 1 FROM reg
              WHERE part = 0 AND doc_type = 1200 AND reg.doc_id = docs.doc_id);

DROP TABLE docs;
DROP TABLE reg;

-- Rule 2, range cap.  A register with 50 000 small dimension groups of 10
-- rows, 1 000 periods overall but only a few per group, and an index whose
-- dimension prefix is followed by the period and then the record type.  PG18
-- turns the OR on rtype into "= ANY" and makes it a skip-scan key behind the
-- period.  btcostestimate then charges every probe for about
-- ndistinct(period) * 2 descents, and the nested loop over the index loses
-- to a scan of all rows of the two record types.
CREATE TABLE reg2 AS
SELECT 0 AS part, d AS dim,
       timestamp '2020-01-01' + ((d::bigint * 7919 + l * 104729) % 1000) * interval '6 hours' AS period,
       (ARRAY[1,2,3,3,4,5,6,7,5,8])[1 + (d + l) % 10] AS rtype,
       (d * 13 + l) % 100000 AS rid, l AS line
FROM generate_series(1, 50000) d, generate_series(1, 10) l;
CREATE INDEX reg2_dim ON reg2 (part, dim, period, rtype, rid, line);
CREATE INDEX reg2_rec ON reg2 (part, rtype, rid, line);
ALTER TABLE reg2 ALTER COLUMN period SET (n_distinct = 1000);
ALTER TABLE reg2 ALTER COLUMN dim SET (n_distinct = 50000);
CREATE TABLE dims AS SELECT (g * 2087) % 50000 + 1 AS dim FROM generate_series(1, 141) g;
VACUUM ANALYZE reg2, dims;

SET skipscan_guard.enabled = off;
EXPLAIN (COSTS OFF)
SELECT count(*) FROM reg2
WHERE part = 0 AND (rtype = 3 OR rtype = 5)
  AND EXISTS (SELECT 1 FROM dims WHERE dims.dim = reg2.dim);

-- The first-match rule alone does not help: the total is too high.
SET skipscan_guard.enabled = on;
SET skipscan_guard.range_cap = off;
EXPLAIN (COSTS OFF)
SELECT count(*) FROM reg2
WHERE part = 0 AND (rtype = 3 OR rtype = 5)
  AND EXISTS (SELECT 1 FROM dims WHERE dims.dim = reg2.dim);

-- The cap brings each probe down to the cost of reading its group.
SET skipscan_guard.range_cap = on;
EXPLAIN (COSTS OFF)
SELECT count(*) FROM reg2
WHERE part = 0 AND (rtype = 3 OR rtype = 5)
  AND EXISTS (SELECT 1 FROM dims WHERE dims.dim = reg2.dim);

-- Same answer either way
SELECT count(*) FROM reg2
WHERE part = 0 AND (rtype = 3 OR rtype = 5)
  AND EXISTS (SELECT 1 FROM dims WHERE dims.dim = reg2.dim);

DROP TABLE dims;
DROP TABLE reg2;
