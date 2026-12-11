-- Synthetic register: 25 000 documents, 400 lines each, 10 M rows.
-- Every document has its own timestamp, so the document determines ts.
-- line numbers repeat in every document, so line = k matches in every ts group.
drop table if exists t;
create table t as
select 0 as part,
       timestamp '2024-01-01' + d * interval '17 min' as ts,
       1200 as doc_type,
       md5(d::text)::uuid as doc_id,
       l as line
from generate_series(1, 25000) d, generate_series(1, 400) l;

create index t_ts_doc on t (part, ts, doc_type, doc_id, line);
create index t_doc    on t (part, doc_type, doc_id, line);
vacuum analyze t;
