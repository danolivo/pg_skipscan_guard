-- 200 random documents, each looked up with ORDER BY ts LIMIT 1.
create or replace function lab_batch(n int) returns interval language plpgsql as $$
declare t0 timestamptz; r record; ids uuid[];
begin
  perform setseed(0.42);
  select array_agg(md5((1 + floor(random() * 25000))::int::text)::uuid)
    into ids from generate_series(1, n);
  t0 := clock_timestamp();
  for i in 1..n loop
    -- EXECUTE plans every lookup with its own constant
    execute format('select * from t where part = 0 and doc_type = 1200
                    and doc_id = %L order by ts limit 1', ids[i]) into r;
  end loop;
  return clock_timestamp() - t0;
end $$;
set skipscan_guard.enabled = off;
select 'guard off' as mode, lab_batch(200) as elapsed;
set skipscan_guard.enabled = on;
select 'guard on' as mode, lab_batch(200) as elapsed;
