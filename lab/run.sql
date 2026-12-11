\pset pager off
select attname, n_distinct from pg_stats where tablename = 't' and attname in ('part','ts','doc_type','doc_id') order by 1;
select relname, relpages from pg_class where relname in ('t_ts_doc','t_doc');

-- Q1: one document. Its rows sit in one ts group.
\echo === Q1 guard off
set skipscan_guard.enabled = off;
explain (analyze, buffers off, timing off, summary on)
select * from t where part = 0 and doc_type = 1200 and doc_id = md5('24000')::uuid order by ts limit 1;
\echo === Q1 guard on
set skipscan_guard.enabled = on;
set skipscan_guard.report = on;
explain (analyze, buffers off, timing off, summary on)
select * from t where part = 0 and doc_type = 1200 and doc_id = md5('24000')::uuid order by ts limit 1;

-- Q2: one line number. Every ts group has a match.
\echo === Q2 guard off
set skipscan_guard.enabled = off;
explain (analyze, buffers off, timing off, summary on)
select * from t where part = 0 and doc_type = 1200 and line = 7 order by ts limit 1;
\echo === Q2 guard on
set skipscan_guard.enabled = on;
explain (analyze, buffers off, timing off, summary on)
select * from t where part = 0 and doc_type = 1200 and line = 7 order by ts limit 1;
