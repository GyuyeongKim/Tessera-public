SET client_min_messages = warning;
LOAD 'tessera_pg';
CREATE EXTENSION IF NOT EXISTS tessera_pg;
SET tessera.threads = 4;
SET tessera.min_expansion = 0;
SET tessera.min_expansion_cross = 0;
CREATE FUNCTION uses_tessera(q text) RETURNS bool LANGUAGE plpgsql AS $$
DECLARE l text;
BEGIN
  FOR l IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
    IF l LIKE '%Custom Scan (Tessera)%' THEN RETURN true; END IF;
  END LOOP;
  RETURN false;
END $$;

CREATE TABLE t (k int4 NOT NULL, x int4 NOT NULL, v int4 NOT NULL);
INSERT INTO t SELECT i % 50, (i * 7) % 13, i % 5 + 1 FROM generate_series(0, 1999) i;
ANALYZE t;

SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x');
SET tessera.enabled = off;
SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x');
SET tessera.enabled = on;

CREATE TABLE big (k int8 NOT NULL, x int8 NOT NULL, v int8 NOT NULL);
INSERT INTO big VALUES (1, 1, 134217729), (1, 2, 3), (2, 1, 1), (2, 2, 1);
INSERT INTO big SELECT 3 + i, 3, 1 FROM generate_series(0, 39) i;
SELECT a.x, b.x, sum(a.v * b.v) FROM big a JOIN big b ON a.k = b.k GROUP BY a.x, b.x ORDER BY 1, 2;
SELECT a.x, b.x, sum(a.v * b.v) FROM big a JOIN big b ON a.k = b.k AND a.x < b.x GROUP BY a.x, b.x ORDER BY 1, 2;

CREATE TABLE ov (k int4 NOT NULL, x int4 NOT NULL, v int4 NOT NULL);
INSERT INTO ov SELECT i % 10, i % 7, 50000 FROM generate_series(0, 999) i;
SELECT a.x, b.x, sum(a.v * b.v) FROM ov a JOIN ov b ON a.k = b.k GROUP BY a.x, b.x;

CREATE TABLE s (k text NOT NULL, x text COLLATE "C" NOT NULL, v int8 NOT NULL);
INSERT INTO s SELECT (i % 97)::text, 'item' || ((i * 31) % 23), (i * 7907) % 2001 - 1000 FROM generate_series(0, 2999) i;
CREATE TABLE r (k int8 NOT NULL, x int8 NOT NULL, v int8 NOT NULL);
INSERT INTO r SELECT i % 50, i % 9, i::int8 * 1000003 - 2500000000 FROM generate_series(0, 2999) i;
CREATE TABLE r2 (k int8 NOT NULL, y int8 NOT NULL, w int8 NOT NULL);
INSERT INTO r2 SELECT i % 50, i % 11, 3000000000 - i::int8 * 999983 FROM generate_series(0, 1999) i;
ANALYZE s; ANALYZE r; ANALYZE r2;
CREATE FUNCTION queries() RETURNS TABLE (q text, i text, j text, s numeric) LANGUAGE sql AS $$
  SELECT 'full', a.x::text, b.x::text, count(*)::numeric FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'lt', a.x::text, b.x::text, count(*) FROM t a JOIN t b ON a.k = b.k AND a.x < b.x GROUP BY a.x, b.x
  UNION ALL SELECT 'le', a.x::text, b.x::text, count(*) FROM t a JOIN t b ON a.k = b.k AND a.x <= b.x GROUP BY a.x, b.x
  UNION ALL SELECT 'gt', a.x::text, b.x::text, count(*) FROM t a JOIN t b ON a.k = b.k AND a.x > b.x GROUP BY a.x, b.x
  UNION ALL SELECT 'sum', a.x::text, b.x::text, sum(a.v * b.v) FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'str', a.x, b.x, sum(a.v * b.v) FROM s a JOIN s b ON a.k = b.k AND a.x < b.x GROUP BY a.x, b.x
  UNION ALL SELECT 'cross', a.x::text, b.y::text, sum(a.v * b.w) FROM r a JOIN r2 b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'having', a.x, b.x, sum(a.v * b.v) FROM s a JOIN s b ON a.k = b.k AND a.x < b.x GROUP BY a.x, b.x
    HAVING sum(a.v * b.v) >= 1000000
$$;
CREATE TABLE with_hook AS SELECT * FROM queries();
SET tessera.enabled = off;
CREATE TABLE without_hook AS SELECT * FROM queries();
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM with_hook EXCEPT ALL SELECT * FROM without_hook)
  UNION ALL (SELECT * FROM without_hook EXCEPT ALL SELECT * FROM with_hook)) d;
SELECT q, count(*) FROM with_hook GROUP BY q ORDER BY q;

CREATE TABLE nv (k int4 NOT NULL, x int4, v int4 NOT NULL);
INSERT INTO nv SELECT i % 10, CASE WHEN i % 13 = 0 THEN NULL ELSE i % 7 END, 3 FROM generate_series(0, 299) i;
ALTER TABLE nv ADD CONSTRAINT nv_x_nn NOT NULL x NOT VALID;
SELECT uses_tessera('SELECT a.x, b.x, sum(a.v * b.v) FROM nv a JOIN nv b ON a.k = b.k GROUP BY a.x, b.x');
CREATE SCHEMA u;
CREATE FUNCTION u.mul(int4, int4) RETURNS int4 AS 'BEGIN RETURN $1 + $2; END' LANGUAGE plpgsql IMMUTABLE;
CREATE OPERATOR u.* (LEFTARG = int4, RIGHTARG = int4, FUNCTION = u.mul);
SET search_path = u, pg_catalog, public;
SELECT public.uses_tessera('SELECT a.x, b.x, sum(a.v * b.v) FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x');
CREATE OR REPLACE FUNCTION u.mul(int4, int4) RETURNS int4 AS 'SELECT $1 + $2' LANGUAGE sql IMMUTABLE;
SELECT public.uses_tessera('SELECT a.x, b.x, sum(a.v * b.v) FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x');
CREATE TABLE public.inlined_on AS SELECT a.x AS i, b.x AS j, sum(a.v * b.v) AS s FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x;
SET tessera.enabled = off;
CREATE TABLE public.inlined_off AS SELECT a.x AS i, b.x AS j, sum(a.v * b.v) AS s FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x;
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM public.inlined_on EXCEPT ALL SELECT * FROM public.inlined_off)
  UNION ALL (SELECT * FROM public.inlined_off EXCEPT ALL SELECT * FROM public.inlined_on)) d;
SELECT count(*) > 0 AS has_rows FROM public.inlined_on;
RESET search_path;
SELECT uses_tessera('SELECT a.x, b.x, sum(a.v * b.v) FROM t a JOIN t b ON a.k = b.k GROUP BY a.x, b.x');

SELECT x0, x1, round(s::numeric, 6) FROM tessera_sim('t', 'k', 'x', 'jaccard', 0.0) ORDER BY 1, 2 LIMIT 3;
SELECT count(*) FROM tessera_sim('t', 'k', 'x', 'cosine', 0.5, mode => 'full');

CREATE TABLE f (k int4 NOT NULL, x int4 NOT NULL, k2 int4 NOT NULL, c int4 NOT NULL, v int4 NOT NULL, dt date NOT NULL,
  pr numeric(9, 2) NOT NULL);
INSERT INTO f SELECT i % 60, (i * 7) % 17, i % 3, i % 4, i % 5 + 1, DATE '2024-01-01' + (i * 7) % 17, (i % 5) * 1.25
  FROM generate_series(0, 2999) i;
CREATE TABLE fp (k int4 NOT NULL, x int4 NOT NULL) PARTITION BY RANGE (k);
CREATE TABLE fp0 PARTITION OF fp FOR VALUES FROM (0) TO (30);
CREATE TABLE fp1 PARTITION OF fp FOR VALUES FROM (30) TO (60);
INSERT INTO fp SELECT k, x FROM f;
CREATE TABLE fn AS SELECT k, x, c, k2, v, CASE WHEN x % 5 = 0 THEN NULL ELSE x END AS nx FROM f;
ANALYZE f; ANALYZE fp; ANALYZE fn;
CREATE FUNCTION queries27() RETURNS TABLE (q text, i text, j text, s numeric) LANGUAGE sql AS $$
  SELECT 'ne', a.x::text, b.x::text, count(*)::numeric FROM f a JOIN f b ON a.k = b.k AND a.x <> b.x GROUP BY a.x, b.x
  UNION ALL SELECT 'distinct', a.x::text, b.x::text, count(DISTINCT a.k) FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL (SELECT 'offset', a.x::text, b.x::text, count(*) FROM f a JOIN f b ON a.k = b.k AND a.x < b.x
    GROUP BY a.x, b.x ORDER BY count(*) DESC, 2, 3 LIMIT 5 OFFSET 3)
  UNION ALL SELECT 'having', a.x::text, b.x::text, count(*) FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x
    HAVING count(*) BETWEEN 300 AND 900
  UNION ALL SELECT 'one_side', a.x::text, b.x::text, count(*) FROM f a JOIN f b ON a.k = b.k WHERE a.c = 1 GROUP BY a.x, b.x
  UNION ALL SELECT 'key2', a.x::text, b.x::text, sum(a.v * b.v) FROM f a JOIN f b ON a.k = b.k AND a.k2 = b.k2
    GROUP BY a.x, b.x
  UNION ALL SELECT 'group3', a.c || '|' || a.x, b.x::text, count(*) FROM f a JOIN f b ON a.k = b.k AND a.x < b.x
    GROUP BY a.c, a.x, b.x
  UNION ALL SELECT 'sum_one', a.x::text, b.x::text, sum(a.v) FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'date', a.dt::text, b.dt::text, count(*) FROM f a JOIN f b ON a.k = b.k AND a.dt < b.dt
    GROUP BY a.dt, b.dt
  UNION ALL SELECT 'two', a.x::text, b.x::text || '|' || sum(a.v * b.v), count(*) FROM f a JOIN f b ON a.k = b.k
    GROUP BY a.x, b.x
  UNION ALL SELECT 'avg', a.x::text, b.x::text, avg(a.v * b.v) FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'avg_three', a.x::text, b.x::text || '|' || count(*) || '|' || sum(a.v * b.v), avg(a.v * b.v)
    FROM f a JOIN f b ON a.k = b.k AND a.x < b.x GROUP BY a.x, b.x
  UNION ALL SELECT 'decimal', a.x::text, b.x::text, sum(a.pr * b.pr) FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'avg_dec', a.x::text, b.x::text || '|' || sum(a.pr), avg(a.pr) FROM f a JOIN f b ON a.k = b.k
    WHERE a.c = 1 GROUP BY a.x, b.x
  UNION ALL SELECT 'null', a.nx::text, b.x::text, count(*) FROM fn a JOIN fn b ON a.k = b.k GROUP BY a.nx, b.x
  UNION ALL SELECT 'null_lt', a.nx::text, b.nx::text, sum(a.v * b.v) FROM fn a JOIN fn b ON a.k = b.k AND a.nx < b.nx
    GROUP BY a.nx, b.nx
  UNION ALL SELECT 'null_distinct', a.nx::text, b.nx::text, count(*) FROM fn a JOIN fn b
    ON a.k = b.k AND a.nx IS DISTINCT FROM b.nx GROUP BY a.nx, b.nx
  UNION ALL SELECT 'key_expr', a.x::text, b.x::text, count(*) FROM f a JOIN f b ON a.k % 20 = b.k % 20 GROUP BY a.x, b.x
  UNION ALL SELECT 'subquery', a.x::text, b.x::text, count(*) FROM (SELECT k, x FROM f WHERE c = 1 OFFSET 0) a JOIN f b
    ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'expr_mod', (a.x % 4)::text, b.x::text, count(*) FROM fn a JOIN fn b ON a.k = b.k
    GROUP BY a.x % 4, b.x
  UNION ALL SELECT 'expr_concat', a.c || '-' || a.k2, (b.x / 3)::text, count(*) FROM fn a JOIN fn b ON a.k = b.k
    GROUP BY a.c || '-' || a.k2, b.x / 3
  UNION ALL SELECT 'distinct_pairs', i::text, j::text, 1 FROM (SELECT DISTINCT a.x AS i, b.x AS j FROM f a JOIN f b
    ON a.k = b.k) d
  UNION ALL SELECT 'window', i::text, j::text, c FROM (SELECT a.x AS i, b.x AS j, count(*) AS c, row_number() OVER
    (PARTITION BY a.x ORDER BY count(*) DESC, b.x) AS rn FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x) w WHERE rn <= 2
  UNION ALL SELECT 'partitioned', a.x::text, b.x::text, count(*) FROM fp a JOIN fp b ON a.k = b.k GROUP BY a.x, b.x
$$;
CREATE TABLE with_hook27 AS SELECT * FROM queries27();
SET tessera.enabled = off;
CREATE TABLE without_hook27 AS SELECT * FROM queries27();
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM with_hook27 EXCEPT ALL SELECT * FROM without_hook27)
  UNION ALL (SELECT * FROM without_hook27 EXCEPT ALL SELECT * FROM with_hook27)) d;
SELECT q, count(*) FROM with_hook27 GROUP BY q ORDER BY q;
SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM f a JOIN f b ON a.k = b.k AND a.x <> b.x GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM f a JOIN f b ON a.k = b.k AND a.k2 = b.k2 GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.c, a.x, b.x, count(*) FROM f a JOIN f b ON a.k = b.k GROUP BY a.c, a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, count(*), sum(a.v * b.v) FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM fp a JOIN fp b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, avg(a.v * b.v) FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, sum(a.pr * b.pr) FROM f a JOIN f b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.nx, b.x, count(*) FROM fn a JOIN fn b ON a.k = b.k GROUP BY a.nx, b.x');
SELECT uses_tessera('SELECT a.x % 4, b.x, count(*) FROM fn a JOIN fn b ON a.k = b.k GROUP BY a.x % 4, b.x');
SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM (SELECT k, x FROM f WHERE c = 1 OFFSET 0) a JOIN f b ON a.k = b.k GROUP BY a.x, b.x');
DROP TABLE f, fp, fn, with_hook27, without_hook27;
DROP FUNCTION queries27();

SET tessera.force = on;
CREATE TABLE g (k int4 NOT NULL, x int4 NOT NULL, c int4 NOT NULL, d int4 NOT NULL, v float8 NOT NULL, nx int4,
  dt date NOT NULL, nts timestamp, sv text COLLATE "C" NOT NULL, nsv varchar, pr numeric(9, 2) NOT NULL,
  npr numeric(4, 3));
INSERT INTO g SELECT i % 59, (i * 7) % 17, i % 4, (i / 3) % 5, i % 5 + 1,
  CASE WHEN (i * 7) % 17 % 5 = 0 THEN NULL ELSE (i * 7) % 17 END, DATE '2024-01-01' + (i * 11) % 23,
  CASE WHEN (i * 7) % 17 % 5 = 0 THEN NULL ELSE TIMESTAMP '2024-01-01 00:00:00' + make_interval(secs => (i * 13) % 1000) END,
  (ARRAY['', 'a', 'ab', 'B', 'zz', 'k10', 'k9', '~'])[1 + (i * 3) % 8],
  CASE WHEN (i * 7) % 17 % 5 = 0 THEN NULL ELSE (ARRAY['z', 'Z', '', 'aa', 'a b'])[1 + i % 5] END,
  ((i * 37) % 2001 - 1000) / 100.0,
  CASE WHEN (i * 7) % 17 % 5 = 0 THEN NULL WHEN i % 97 = 0 THEN 'NaN'::numeric ELSE ((i * 13) % 19 - 9) * 0.125 END
  FROM generate_series(0, 2999) i;
CREATE TABLE h (k int4 NOT NULL, y int4 NOT NULL, w float8 NOT NULL);
INSERT INTO h SELECT (i * 11) % 75, (i * 5) % 13, i % 3 + 1 FROM generate_series(0, 1999) i;
CREATE TABLE gx (x int4 PRIMARY KEY, name text COLLATE "C" NOT NULL);
INSERT INTO gx SELECT x, 'n' || x % 6 FROM generate_series(0, 16) x;
ANALYZE g; ANALYZE h; ANALYZE gx;
CREATE FUNCTION queries29() RETURNS TABLE (q text, i text, j text, s text) LANGUAGE sql AS $$
  SELECT 'lookup', ta.name, tb.name, count(*)::text FROM g a JOIN g b ON a.k = b.k JOIN gx ta ON a.x = ta.x
    JOIN gx tb ON b.x = tb.x GROUP BY ta.name, tb.name
  UNION ALL SELECT 'lookup_sum', ta.name, b.y::text, sum(a.v * b.w)::text FROM g a JOIN h b ON a.k = b.k
    JOIN gx ta ON a.x = ta.x GROUP BY ta.name, b.y
  UNION ALL SELECT 'minmax', a.x::text, b.y::text, count(*) || '|' || min(a.v) || '|' || max(b.w) FROM g a JOIN h b
    ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'min_null', a.x::text, b.x::text, coalesce(min(a.nx)::text, 'null') FROM g a JOIN g b ON a.k = b.k
    GROUP BY a.x, b.x
  UNION ALL SELECT 'max_prod', a.x::text, b.y::text, max(a.v * b.w)::text FROM g a JOIN h b ON a.k = b.k WHERE a.x < b.y
    GROUP BY a.x, b.y
  UNION ALL SELECT 'minmax_date', a.x::text, b.x::text, min(a.dt) || '|' || max(b.dt) FROM g a JOIN g b ON a.k = b.k
    GROUP BY a.x, b.x
  UNION ALL SELECT 'max_ts_null', a.x::text, b.y::text, coalesce(max(a.nts)::text, 'null') FROM g a JOIN h b ON a.k = b.k
    GROUP BY a.x, b.y
  UNION ALL SELECT 'minmax_text', a.x::text, b.x::text, min(a.sv) || '|' || max(b.sv) || '|' || max(a.sv) FROM g a
    JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'max_text_null', a.x::text, b.y::text, coalesce(max(a.nsv), 'null') || '|' || coalesce(min(a.nsv), 'null')
    FROM g a JOIN h b ON a.k = b.k AND a.c < b.y GROUP BY a.x, b.y
  UNION ALL SELECT 'left_text', a.c::text, coalesce(b.c::text, 'null'), coalesce(min(b.sv), 'null') || '|' ||
    coalesce(max(a.nsv), 'null') || '|' || count(*) FROM g a LEFT JOIN g b ON a.k = b.x GROUP BY a.c, b.c
  UNION ALL SELECT 'left', a.c::text, coalesce(b.k::text, 'null'), count(*) || '|' || count(b.w) || '|' ||
    coalesce(sum(a.v * b.w)::text, 'null') FROM g a LEFT JOIN h b ON a.x = b.y GROUP BY a.c, b.k
  UNION ALL SELECT 'right', a.c::text, coalesce(b.k::text, 'null'), count(*)::text FROM h b RIGHT JOIN g a
    ON a.x = b.y AND b.w < 3 GROUP BY a.c, b.k
  UNION ALL SELECT 'left_minmax', a.c::text, coalesce(b.k::text, 'null'), coalesce(min(b.w)::text, 'null') || '|' ||
    max(a.d) || '|' || sum(a.c) FROM g a LEFT JOIN h b ON a.x = b.y GROUP BY a.c, b.k
  UNION ALL SELECT 'left_date', a.c::text, coalesce(b.c::text, 'null'), coalesce(min(b.dt)::text, 'null') || '|' ||
    max(a.dt) || '|' || count(*) FROM g a LEFT JOIN g b ON a.k = b.x GROUP BY a.c, b.c
  UNION ALL SELECT 'cond_lt', a.x::text, b.x::text, count(*)::text FROM g a JOIN g b ON a.k = b.k AND a.c < b.c
    GROUP BY a.x, b.x
  UNION ALL SELECT 'cond_ne_sum', a.x::text, b.y::text, count(*) || '|' || sum(a.v * b.w) FROM g a JOIN h b
    ON a.k = b.k AND a.d <> b.y GROUP BY a.x, b.y
  UNION ALL SELECT 'cond_null', a.x::text, b.y::text, count(*)::text FROM g a JOIN h b ON a.k = b.k AND a.nx < b.y
    GROUP BY a.x, b.y
  UNION ALL SELECT 'cond_left', a.d::text, coalesce(b.k::text, 'null'), count(*) || '|' || coalesce(sum(b.w)::text, 'null')
    FROM g a LEFT JOIN h b ON a.x = b.y AND a.c > b.k GROUP BY a.d, b.k
  UNION ALL SELECT 'plus', a.x::text, b.x::text, count(*) || '|' || min(a.c + b.c) || '|' || max(a.c - b.c) || '|' ||
    sum(a.c + b.d) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'plus_dbl', a.x::text, b.y::text, sum(a.v - b.w) || '|' || max(b.w - a.v) || '|' || min(a.v + b.w)
    FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'distinct_col', a.x::text, b.x::text, count(*) || '|' || count(DISTINCT a.c) || '|' ||
    count(DISTINCT b.d) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'distinct_null', a.d::text, b.y::text, count(DISTINCT a.nx)::text FROM g a JOIN h b
    ON a.k = b.k AND a.c < b.y GROUP BY a.d, b.y
  UNION ALL SELECT 'distinct_type', a.x::text, b.x::text, count(DISTINCT a.sv) || '|' || count(DISTINCT b.dt) || '|' ||
    count(DISTINCT a.nsv) || '|' || count(DISTINCT b.nts) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'distinct_left', a.c::text, coalesce(b.k::text, 'null'), count(*) || '|' || count(DISTINCT b.y) || '|' ||
    count(DISTINCT a.d) FROM g a LEFT JOIN h b ON a.x = b.y GROUP BY a.c, b.k
  UNION ALL SELECT 'minmax_num', a.x::text, b.x::text, min(a.pr) || '|' || max(b.pr) || '|' || max(a.pr) FROM g a
    JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'numeric_nan', a.x::text, b.y::text, coalesce(max(a.npr)::text, 'null') || '|' ||
    coalesce(min(a.npr)::text, 'null') || '|' || count(DISTINCT a.npr) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'left_numeric', a.c::text, coalesce(b.c::text, 'null'), coalesce(min(b.pr)::text, 'null') || '|' ||
    coalesce(max(a.npr)::text, 'null') || '|' || count(DISTINCT b.pr) FROM g a LEFT JOIN g b ON a.k = b.x
    GROUP BY a.c, b.c
$$;
CREATE TABLE with_hook29 AS SELECT * FROM queries29();
SET tessera.enabled = off;
CREATE TABLE without_hook29 AS SELECT * FROM queries29();
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM with_hook29 EXCEPT ALL SELECT * FROM without_hook29)
  UNION ALL (SELECT * FROM without_hook29 EXCEPT ALL SELECT * FROM with_hook29)) d;
SELECT q, count(*) > 0 AS has_rows FROM with_hook29 GROUP BY q ORDER BY q COLLATE "C";
SELECT q, count(*) > 0 AS null_groups FROM with_hook29 WHERE j = 'null' GROUP BY q ORDER BY q COLLATE "C";
SELECT count(*) > 0 AS nan_cells FROM with_hook29 WHERE q = 'numeric_nan' AND s LIKE 'NaN|%';
SELECT uses_tessera('SELECT ta.name, tb.name, count(*) FROM g a JOIN g b ON a.k = b.k JOIN gx ta ON a.x = ta.x JOIN gx tb ON b.x = tb.x GROUP BY ta.name, tb.name');
SELECT uses_tessera('SELECT a.x, b.y, count(*), min(a.v), max(b.w) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y');
SELECT uses_tessera('SELECT a.x, b.x, min(a.dt), max(b.dt) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, min(a.sv), max(b.nsv) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.c, b.k, count(*), sum(a.v * b.w) FROM g a LEFT JOIN h b ON a.x = b.y GROUP BY a.c, b.k');
SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM g a JOIN g b ON a.k = b.k AND a.c < b.c GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, min(a.c + b.c), sum(a.c + b.d) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, count(*), count(DISTINCT a.c), count(DISTINCT b.d) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, count(DISTINCT a.sv), count(DISTINCT b.dt) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x');
SELECT uses_tessera('SELECT a.x, b.x, min(a.pr), max(b.npr), count(DISTINCT a.pr) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x');
CREATE FUNCTION queries292() RETURNS TABLE (q text, i text, j text, s text) LANGUAGE sql AS $$
  SELECT 'case_int', a.x::text, b.y::text, sum(CASE WHEN a.c = 1 THEN a.d ELSE 0 END)::text FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'case_in', a.x::text, b.y::text, sum(CASE WHEN a.c IN (1, 2) THEN a.v ELSE 0 END)::text FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'coalesce', a.x::text, b.y::text, sum(coalesce(a.nx, 0))::text || '|' || count(*) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'case_null_test', a.x::text, b.x::text, sum(CASE WHEN a.nx IS NULL THEN 0 ELSE a.d END)::text
    FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'avg_case', a.x::text, b.y::text, avg(CASE WHEN a.c = 1 THEN a.v ELSE 0 END)::text FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'second', a.x::text, b.y::text, sum(CASE WHEN b.y < 6 THEN b.w ELSE 0 END)::text FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'count_if', a.x::text, b.y::text,
    sum(CASE WHEN a.c = 1 THEN 1 ELSE 0 END)::text || '|' || count(CASE WHEN a.c = 1 THEN 1 ELSE 0 END) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'case_nullable', a.x::text, b.y::text, coalesce(sum(CASE WHEN a.c = 1 THEN a.nx END)::text, 'null') FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'arith', a.x::text, b.y::text, sum(a.c * a.d)::text FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'distinct_expr', a.x::text, b.y::text, count(DISTINCT a.c + a.d)::text FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'distinct_float', a.x::text, b.y::text, count(DISTINCT a.v) || '|' || count(DISTINCT b.w)
    FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'cond_two', a.x::text, b.y::text, count(*) || '|' || sum(a.v * b.w) FROM g a JOIN h b
    ON a.k = b.k AND a.c < b.y AND a.v >= b.w GROUP BY a.x, b.y
  UNION ALL SELECT 'cond_two_left', a.x::text, coalesce(b.x::text, 'null'), count(*) || '|' || count(b.nx) FROM g a
    LEFT JOIN g b ON a.k = b.k AND a.c <= b.c AND a.dt > b.dt GROUP BY a.x, b.x
  UNION ALL SELECT 'group_plus', (a.x + 1)::text, b.y::text, count(*)::text FROM g a JOIN h b ON a.k = b.k GROUP BY a.x + 1, b.y
  UNION ALL SELECT 'os_inner', a.x::text, '-', count(*) || '|' || sum(a.v * b.w) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x
  UNION ALL SELECT 'os_inner_y', b.y::text, '-', count(*) || '|' || max(a.c) FROM g a JOIN h b ON a.k = b.k GROUP BY b.y
  UNION ALL SELECT 'os_left_kept', a.x::text, '-', count(*) || '|' || count(b.w) || '|' || coalesce(sum(b.w)::text, 'null')
    FROM g a LEFT JOIN h b ON a.k = b.k AND b.y < 4 GROUP BY a.x
  UNION ALL SELECT 'os_left_padded', coalesce(b.y::text, 'null'), '-', count(*) || '|' || sum(a.v) FROM g a
    LEFT JOIN h b ON a.k = b.k AND b.y < 4 GROUP BY b.y
  UNION ALL SELECT 'sc_inner', '-', '-', count(*) || '|' || sum(a.v * b.w) || '|' || max(a.c) FROM g a JOIN h b ON a.k = b.k
  UNION ALL SELECT 'sc_left', '-', '-', count(*) || '|' || count(b.w) || '|' || coalesce(sum(b.w)::text, 'null')
    FROM g a LEFT JOIN h b ON a.k = b.k AND b.y < 4
  UNION ALL SELECT 'sc_empty', '-', '-', count(*) || '|' || coalesce(sum(a.v * b.w)::text, 'null') || '|' ||
    coalesce(max(a.c)::text, 'null') FROM g a JOIN h b ON a.k = b.k WHERE a.k < 0
  UNION ALL SELECT 'sc_left_empty', '-', '-', count(*) || '|' || count(b.w) FROM g a LEFT JOIN h b ON a.k = b.k WHERE a.k < 0
  UNION ALL SELECT 'sc_having', '-', '-', count(*)::text FROM g a JOIN h b ON a.k = b.k HAVING count(*) > 1000000
  UNION ALL SELECT 'os_dist', a.x::text, '-', count(DISTINCT b.y)::text FROM g a JOIN h b ON a.k = b.k GROUP BY a.x
  UNION ALL SELECT 'sc_dist', '-', '-', count(DISTINCT b.y) || '|' || count(*) FROM g a JOIN h b ON a.k = b.k
  UNION ALL SELECT 'text_upper', a.x::text, b.y::text, max(upper(a.sv)) || '|' || min(lower(a.sv) || a.x::text)
    FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'text_upper_null', a.x::text, b.y::text, coalesce(max(upper(a.nsv)), 'null') FROM g a JOIN h b
    ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'dist_text_expr', a.x::text, '-', count(DISTINCT upper(a.sv)) || '|' || count(DISTINCT b.y::text)
    FROM g a JOIN h b ON a.k = b.k GROUP BY a.x
  UNION ALL SELECT 'comb_widen', a.x::text, b.y::text, max(a.c + b.y::int8) || '|' || min(a.d - b.y::int8) FROM g a
    JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'comb_dbl_int', a.x::text, b.y::text, min(a.v + b.y) || '|' || sum(b.w - a.c) || '|' || avg(a.v + b.y)
    FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'avg_minmax', a.x::text, b.y::text, max(a.c) || '|' || avg(a.v * b.w) FROM g a JOIN h b ON a.k = b.k
    GROUP BY a.x, b.y
  UNION ALL SELECT 'avg_left', a.x::text, coalesce(b.y::text, 'null'), coalesce(avg(a.v * b.w)::text, 'null') FROM g a
    LEFT JOIN h b ON a.k = b.k AND b.y < 4 GROUP BY a.x, b.y
  UNION ALL SELECT 'lookup_minmax', ta.name, b.y::text, max(a.c) || '|' || min(b.w) FROM g a JOIN h b ON a.k = b.k
    JOIN gx ta ON a.x = ta.x GROUP BY ta.name, b.y
  UNION ALL SELECT 'lookup_cond', ta.name, tb.name, count(*)::text FROM g a JOIN g b ON a.k = b.k AND a.c < b.c
    JOIN gx ta ON a.x = ta.x JOIN gx tb ON b.x = tb.x GROUP BY ta.name, tb.name
  UNION ALL SELECT 'lookup_distinct', ta.name, b.y::text, count(DISTINCT a.c)::text FROM g a JOIN h b ON a.k = b.k
    JOIN gx ta ON a.x = ta.x GROUP BY ta.name, b.y
  UNION ALL SELECT 'left_kept', a.x::text, coalesce(b.y::text, 'null'),
    coalesce(sum(CASE WHEN a.c = 1 THEN a.d ELSE 0 END)::text, 'null') FROM g a LEFT JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'left_other', a.x::text, coalesce(b.y::text, 'null'), coalesce(sum(coalesce(b.w, 0))::text, 'null')
    FROM g a LEFT JOIN h b ON a.k = b.k AND b.y < 4 GROUP BY a.x, b.y
$$;
CREATE TABLE with_hook292 AS SELECT * FROM queries292();
SET tessera.enabled = off;
CREATE TABLE without_hook292 AS SELECT * FROM queries292();
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM with_hook292 EXCEPT ALL SELECT * FROM without_hook292)
  UNION ALL (SELECT * FROM without_hook292 EXCEPT ALL SELECT * FROM with_hook292)) d;
SELECT q, count(*) > 0 AS has_rows FROM with_hook292 GROUP BY q ORDER BY q COLLATE "C";
SELECT uses_tessera('SELECT a.x, b.y, sum(CASE WHEN a.c = 1 THEN a.d ELSE 0 END) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y');
SELECT uses_tessera('SELECT a.x, b.y, sum(CASE WHEN a.c IN (1, 2) THEN a.v ELSE 0 END) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y');
SELECT uses_tessera('SELECT a.x, b.y, sum(coalesce(a.nx, 0)), count(*) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y');
SELECT uses_tessera('SELECT a.x, b.y, avg(CASE WHEN a.c = 1 THEN a.v ELSE 0 END) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y');
SELECT uses_tessera('SELECT a.x, b.y, sum(CASE WHEN b.y < 6 THEN b.w ELSE 0 END) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y');
SELECT uses_tessera('SELECT a.x, b.y, count(CASE WHEN a.c = 1 THEN 1 ELSE 0 END) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y');
SELECT uses_tessera('SELECT a.x, b.y, sum(a.c * a.d) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS arithmetic_marked;
SELECT uses_tessera('SELECT a.x, b.y, count(DISTINCT a.c + a.d) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS distinct_expr;
SELECT uses_tessera('SELECT a.x, b.y, count(DISTINCT a.v), count(DISTINCT b.w) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS distinct_float;
SELECT uses_tessera('SELECT a.x + 1, b.y, count(*) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x + 1, b.y') AS group_plus;
SELECT uses_tessera('SELECT ta.name, b.y, max(a.c), min(b.w) FROM g a JOIN h b ON a.k = b.k JOIN gx ta ON a.x = ta.x GROUP BY ta.name, b.y') AS lookup_minmax;
SELECT uses_tessera('SELECT ta.name, tb.name, count(*) FROM g a JOIN g b ON a.k = b.k AND a.c < b.c JOIN gx ta ON a.x = ta.x JOIN gx tb ON b.x = tb.x GROUP BY ta.name, tb.name') AS lookup_cond;
SELECT uses_tessera('SELECT ta.name, b.y, count(DISTINCT a.c) FROM g a JOIN h b ON a.k = b.k JOIN gx ta ON a.x = ta.x GROUP BY ta.name, b.y') AS lookup_distinct;
SELECT uses_tessera('SELECT a.x, b.y, count(*), sum(a.v * b.w) FROM g a JOIN h b ON a.k = b.k AND a.c < b.y AND a.v >= b.w GROUP BY a.x, b.y') AS cond_two;
SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM g a LEFT JOIN g b ON a.k = b.k AND a.c <= b.c AND a.dt > b.dt GROUP BY a.x, b.x') AS cond_two_left;
SELECT uses_tessera('SELECT a.x, b.y, max(a.c), avg(a.v * b.w) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS avg_minmax;
SELECT uses_tessera('SELECT a.x, b.y, avg(a.v * b.w) FROM g a LEFT JOIN h b ON a.k = b.k AND b.y < 4 GROUP BY a.x, b.y') AS avg_left;
SELECT uses_tessera('SELECT a.x, count(*), sum(a.v * b.w) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x') AS os_inner;
SELECT uses_tessera('SELECT b.y, count(*), max(a.c) FROM g a JOIN h b ON a.k = b.k GROUP BY b.y') AS os_inner_y;
SELECT uses_tessera('SELECT a.x, count(*), count(b.w), sum(b.w) FROM g a LEFT JOIN h b ON a.k = b.k AND b.y < 4 GROUP BY a.x') AS os_left_kept;
SELECT uses_tessera('SELECT b.y, count(*), sum(a.v) FROM g a LEFT JOIN h b ON a.k = b.k AND b.y < 4 GROUP BY b.y') AS os_left_padded;
SELECT uses_tessera('SELECT count(*), sum(a.v * b.w), max(a.c) FROM g a JOIN h b ON a.k = b.k') AS sc_inner;
SELECT uses_tessera('SELECT count(*), count(b.w), sum(b.w) FROM g a LEFT JOIN h b ON a.k = b.k AND b.y < 4') AS sc_left;
SELECT uses_tessera('SELECT count(*), sum(a.v * b.w) FROM g a JOIN h b ON a.k = b.k WHERE a.k < 0') AS sc_empty;
SELECT uses_tessera('SELECT a.x, count(DISTINCT b.y) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x') AS os_dist;
SELECT uses_tessera('SELECT a.x, b.y, max(upper(a.sv)), min(lower(a.sv) || a.x::text) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS text_upper;
SELECT uses_tessera('SELECT a.x, count(DISTINCT upper(a.sv)), count(DISTINCT b.y::text) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x') AS dist_text_expr;
SELECT uses_tessera('SELECT a.x, b.y, max(a.c + b.y::int8), min(a.d - b.y::int8) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS comb_widen;
SELECT uses_tessera('SELECT a.x, b.y, min(a.v + b.y), sum(b.w - a.c), avg(a.v + b.y) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS comb_dbl_int;
CREATE TABLE ovr (k int4 NOT NULL, k2 int4 NOT NULL, x int4 NOT NULL, c int4 NOT NULL, f float8 NOT NULL);
INSERT INTO ovr SELECT CASE WHEN i % 100 = 99 THEN 80 ELSE i % 59 END, i % 59, i % 17,
  CASE WHEN i % 100 = 99 THEN 2000000000 ELSE i % 4 END, CASE WHEN i % 100 = 99 THEN 0 ELSE 2 ^ (i % 3) END
  FROM generate_series(0, 999) i;
ANALYZE ovr;
SELECT uses_tessera('SELECT a.x, b.y, sum(a.c * 2), sum(a.x / a.f) FROM ovr a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS unjoined;
CREATE TABLE ovr_on AS SELECT a.x, b.y, sum(a.c * 2) AS s, sum(a.x / a.f) AS t FROM ovr a JOIN h b ON a.k = b.k GROUP BY a.x, b.y;
SET tessera.enabled = off;
CREATE TABLE ovr_off AS SELECT a.x, b.y, sum(a.c * 2) AS s, sum(a.x / a.f) AS t FROM ovr a JOIN h b ON a.k = b.k GROUP BY a.x, b.y;
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM ovr_on EXCEPT ALL SELECT * FROM ovr_off)
  UNION ALL (SELECT * FROM ovr_off EXCEPT ALL SELECT * FROM ovr_on)) d;
SELECT uses_tessera('SELECT a.x, b.y, sum(a.c * 2) FROM ovr a JOIN h b ON a.k2 = b.k GROUP BY a.x, b.y') AS joined;
SELECT a.x, b.y, sum(a.c * 2) FROM ovr a JOIN h b ON a.k2 = b.k GROUP BY a.x, b.y;
SELECT a.x, b.y, sum(a.x / a.f) FROM ovr a JOIN h b ON a.k2 = b.k GROUP BY a.x, b.y;
SELECT uses_tessera('SELECT a.c * 2, b.y, count(*) FROM ovr a JOIN h b ON a.k = b.k GROUP BY a.c * 2, b.y') AS group_unjoined;
CREATE TABLE ovg_on AS SELECT a.c * 2 AS g, b.y, count(*) AS n FROM ovr a JOIN h b ON a.k = b.k GROUP BY a.c * 2, b.y;
SET tessera.enabled = off;
CREATE TABLE ovg_off AS SELECT a.c * 2 AS g, b.y, count(*) AS n FROM ovr a JOIN h b ON a.k = b.k GROUP BY a.c * 2, b.y;
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM ovg_on EXCEPT ALL SELECT * FROM ovg_off)
  UNION ALL (SELECT * FROM ovg_off EXCEPT ALL SELECT * FROM ovg_on)) d;
SELECT uses_tessera('SELECT a.c * 2, b.y, count(*) FROM ovr a JOIN h b ON a.k2 = b.k GROUP BY a.c * 2, b.y') AS group_joined;
SELECT a.c * 2, b.y, count(*) FROM ovr a JOIN h b ON a.k2 = b.k GROUP BY a.c * 2, b.y;
SELECT uses_tessera('SELECT a.c + 2000000000, b.y, count(*) FROM ovr a LEFT JOIN h b ON a.k = b.k GROUP BY a.c + 2000000000, b.y') AS group_kept;
SELECT a.c + 2000000000, b.y, count(*) FROM ovr a LEFT JOIN h b ON a.k = b.k GROUP BY a.c + 2000000000, b.y;
DROP TABLE ovr, ovr_on, ovr_off, ovg_on, ovg_off;
CREATE TABLE fz (k int4 NOT NULL, x int4 NOT NULL, f float8);
INSERT INTO fz SELECT i % 300, i % 13, CASE i % 6 WHEN 0 THEN '-0'::float8 WHEN 1 THEN 0 WHEN 2 THEN 'NaN'::float8
  WHEN 3 THEN NULL ELSE (i * 7) % 5 END FROM generate_series(0, 5999) i;
ANALYZE fz;
SELECT uses_tessera('SELECT a.x, b.x, count(*) FROM fz a JOIN fz b ON a.k = b.k AND a.f < b.f GROUP BY a.x, b.x') AS float_cond;
CREATE TABLE fz_on AS SELECT a.x, b.x AS y, count(*) AS n, count(DISTINCT a.f) AS d FROM fz a JOIN fz b ON a.k = b.k AND a.f <= b.f GROUP BY a.x, b.x
  UNION ALL SELECT a.x, b.x, count(*), count(DISTINCT b.f) FROM fz a JOIN fz b ON a.k = b.k AND a.f <> b.f GROUP BY a.x, b.x
  UNION ALL SELECT a.x, b.x, count(*), count(b.f) FROM fz a LEFT JOIN fz b ON a.k = b.k AND a.f > b.f GROUP BY a.x, b.x;
SET tessera.enabled = off;
CREATE TABLE fz_off AS SELECT a.x, b.x AS y, count(*) AS n, count(DISTINCT a.f) AS d FROM fz a JOIN fz b ON a.k = b.k AND a.f <= b.f GROUP BY a.x, b.x
  UNION ALL SELECT a.x, b.x, count(*), count(DISTINCT b.f) FROM fz a JOIN fz b ON a.k = b.k AND a.f <> b.f GROUP BY a.x, b.x
  UNION ALL SELECT a.x, b.x, count(*), count(b.f) FROM fz a LEFT JOIN fz b ON a.k = b.k AND a.f > b.f GROUP BY a.x, b.x;
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM fz_on EXCEPT ALL SELECT * FROM fz_off)
  UNION ALL (SELECT * FROM fz_off EXCEPT ALL SELECT * FROM fz_on)) d;
DROP TABLE fz, fz_on, fz_off;
CREATE TABLE fa (k int4 NOT NULL, k2 int4 NOT NULL, x int4 NOT NULL, v float8 NOT NULL);
INSERT INTO fa SELECT CASE WHEN i % 100 = 99 THEN 80 ELSE i % 59 END, i % 59, i % 17,
  CASE WHEN i % 200 = 99 THEN 1e200 WHEN i % 100 = 99 THEN -1e200 ELSE 2 ^ (i % 3) END FROM generate_series(0, 999) i;
ANALYZE fa;
SELECT uses_tessera('SELECT a.x, b.y, max(a.v), avg(a.v * b.w) FROM fa a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS avg_unjoined;
CREATE TABLE fa_on AS SELECT a.x, b.y, max(a.v) AS m, avg(a.v * b.w) AS s FROM fa a JOIN h b ON a.k = b.k GROUP BY a.x, b.y;
SET tessera.enabled = off;
CREATE TABLE fa_off AS SELECT a.x, b.y, max(a.v) AS m, avg(a.v * b.w) AS s FROM fa a JOIN h b ON a.k = b.k GROUP BY a.x, b.y;
SET tessera.enabled = on;
SELECT count(*) AS differing_rows FROM ((SELECT * FROM fa_on EXCEPT ALL SELECT * FROM fa_off)
  UNION ALL (SELECT * FROM fa_off EXCEPT ALL SELECT * FROM fa_on)) d;
SELECT uses_tessera('SELECT a.x, b.y, max(a.v), avg(a.v * b.w) FROM fa a JOIN h b ON a.k2 = b.k GROUP BY a.x, b.y') AS avg_joined;
SELECT a.x, b.y, max(a.v), avg(a.v * b.w) FROM fa a JOIN h b ON a.k2 = b.k GROUP BY a.x, b.y;
SET tessera.enabled = off;
SELECT a.x, b.y, max(a.v), avg(a.v * b.w) FROM fa a JOIN h b ON a.k2 = b.k GROUP BY a.x, b.y;
SET tessera.enabled = on;
DROP TABLE fa, fa_on, fa_off;
SELECT uses_tessera('SELECT a.x, b.y, sum(coalesce(b.w, 0)) FROM g a LEFT JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS null_extended;
SELECT uses_tessera('SELECT a.x, coalesce(b.y, -1), count(*) FROM g a LEFT JOIN h b ON a.k = b.k GROUP BY a.x, coalesce(b.y, -1)') AS padded_group;
CREATE FUNCTION queries293() RETURNS TABLE (q text, i text, j text, s text) LANGUAGE sql AS $$
  SELECT 'num_sum', a.x::text, b.x::text, sum(a.pr * b.pr) || '|' || max(a.c) || '|' || sum(b.pr) FROM g a JOIN g b
    ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'num_nan', a.x::text, b.y::text, coalesce(sum(a.npr)::text, 'null') || '|' || count(*) FROM g a
    JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'num_nan_pair', a.x::text, b.x::text, coalesce(sum(a.npr * b.pr)::text, 'null') || '|' || min(b.c)
    FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'num_left', a.c::text, coalesce(b.c::text, 'null'), coalesce(sum(a.pr * b.npr)::text, 'null') || '|' ||
    coalesce(sum(a.npr)::text, 'null') || '|' || count(*) FROM g a LEFT JOIN g b ON a.k = b.x GROUP BY a.c, b.c
  UNION ALL SELECT 'num_cond', a.x::text, b.x::text, coalesce(sum(a.pr * b.npr)::text, 'null') FROM g a JOIN g b
    ON a.k = b.k AND a.c < b.c GROUP BY a.x, b.x
  UNION ALL SELECT 'num_avg', a.x::text, b.x::text, avg(a.pr * b.pr) || '|' || avg(b.pr) || '|' || max(a.c) FROM g a
    JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'num_avg_nan', a.x::text, b.y::text, coalesce(avg(a.npr)::text, 'null') || '|' || count(*) FROM g a
    JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'num_avg_left', a.c::text, coalesce(b.c::text, 'null'), coalesce(avg(a.pr * b.npr)::text, 'null') || '|' ||
    coalesce(avg(b.npr)::text, 'null') || '|' || count(*) FROM g a LEFT JOIN g b ON a.k = b.x GROUP BY a.c, b.c
$$;
CREATE TABLE with_hook293 AS SELECT * FROM queries293();
SET tessera.enabled = off;
CREATE TABLE without_hook293 AS SELECT * FROM queries293();
SET tessera.enabled = on;
SELECT count(*) AS numeric_sums_differing FROM ((SELECT * FROM with_hook293 EXCEPT ALL SELECT * FROM without_hook293)
  UNION ALL (SELECT * FROM without_hook293 EXCEPT ALL SELECT * FROM with_hook293)) d;
SELECT count(*) > 0 AS numeric_nan_sums FROM with_hook293 WHERE s LIKE 'NaN|%';
SELECT uses_tessera('SELECT a.x, b.x, sum(a.pr * b.pr), max(a.c) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x') AS numeric_sum;
SELECT uses_tessera('SELECT a.x, b.y, sum(a.npr), count(*) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS numeric_sum_nan;
SELECT uses_tessera('SELECT a.c, b.c, sum(a.pr * b.npr), count(*) FROM g a LEFT JOIN g b ON a.k = b.x GROUP BY a.c, b.c') AS numeric_sum_left;
SELECT uses_tessera('SELECT a.x, b.x, avg(a.pr * b.pr), avg(b.pr), max(a.c) FROM g a JOIN g b ON a.k = b.k GROUP BY a.x, b.x') AS numeric_avg;
CREATE FUNCTION queries294() RETURNS TABLE (q text, i text, j text, s text) LANGUAGE sql AS $$
  SELECT 'flt_cnt', a.x::text, b.y::text, count(*) FILTER (WHERE a.c = 1) || '|' ||
    coalesce((sum(a.v * b.w) FILTER (WHERE b.y < 6))::text, 'null') FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'flt_avg', a.x::text, b.y::text, coalesce((avg(a.v) FILTER (WHERE a.c > 1))::text, 'null') || '|' ||
    coalesce((sum(a.c) FILTER (WHERE b.y < 7))::text, 'null') FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'flt_mm', a.x::text, b.y::text, coalesce((min(a.c) FILTER (WHERE b.y > 3))::text, 'null') || '|' ||
    coalesce((max(b.w) FILTER (WHERE a.c = 0))::text, 'null') FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'flt_num', a.x::text, b.y::text, coalesce((sum(a.pr) FILTER (WHERE b.y = 2))::text, 'null') || '|' ||
    coalesce((avg(a.npr) FILTER (WHERE a.c <> 3))::text, 'null') FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'flt_left', a.c::text, coalesce(b.c::text, 'null'), count(*) FILTER (WHERE a.x < 9) || '|' ||
    coalesce((sum(a.v * b.v) FILTER (WHERE a.d = 1))::text, 'null') || '|' || count(*) FROM g a LEFT JOIN g b ON a.k = b.x
    GROUP BY a.c, b.c
  UNION ALL SELECT 'flt_int', a.x::text, b.x::text, coalesce((sum(a.c * b.d) FILTER (WHERE a.d = 2))::text, 'null') FROM g a
    JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'flt_padded', a.c::text, coalesce(b.c::text, 'null'), coalesce((sum(a.v) FILTER (WHERE b.v IS NULL))::text, 'null')
    FROM g a LEFT JOIN g b ON a.k = b.x GROUP BY a.c, b.c
$$;
CREATE TABLE with_hook294 AS SELECT * FROM queries294();
SET tessera.enabled = off;
CREATE TABLE without_hook294 AS SELECT * FROM queries294();
SET tessera.enabled = on;
SELECT count(*) AS filter_sums_differing FROM ((SELECT * FROM with_hook294 EXCEPT ALL SELECT * FROM without_hook294)
  UNION ALL (SELECT * FROM without_hook294 EXCEPT ALL SELECT * FROM with_hook294)) d;
SELECT uses_tessera('SELECT a.x, b.y, count(*) FILTER (WHERE a.c = 1), sum(a.v * b.w) FILTER (WHERE b.y < 6) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS filter_sums;
SELECT uses_tessera('SELECT a.x, b.y, sum(a.pr) FILTER (WHERE b.y = 2), avg(a.npr) FILTER (WHERE a.c <> 3) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS filter_numeric;
SELECT uses_tessera('SELECT a.c, b.c, sum(a.v) FILTER (WHERE b.v IS NULL) FROM g a LEFT JOIN g b ON a.k = b.x GROUP BY a.c, b.c') AS filter_padded;
DROP TABLE with_hook294, without_hook294;
DROP FUNCTION queries294();
CREATE FUNCTION queries295() RETURNS TABLE (q text, i text, j text, s text) LANGUAGE sql AS $$
  SELECT 'sd_int', a.x::text, b.y::text, sum(DISTINCT a.c) || '|' || sum(DISTINCT b.y) || '|' || count(DISTINCT a.c) || '|' ||
    coalesce(sum(DISTINCT a.nx)::text, 'null') FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'sd_left', a.x::text, coalesce(b.y::text, 'null'), coalesce(sum(DISTINCT b.k)::text, 'null') || '|' || count(*)
    FROM g a LEFT JOIN h b ON a.k = b.k AND b.y < 4 GROUP BY a.x, b.y
  UNION ALL SELECT 'sd_int8', a.x::text, b.x::text, sum(DISTINCT a.k::int8) || '|' || sum(a.c * b.d) FROM g a
    JOIN g b ON a.k = b.k GROUP BY a.x, b.x
  UNION ALL SELECT 'rf_dist', a.c::text, b.c::text, count(*) || '|' || sum(a.v * b.v) FROM g a JOIN g b ON a.k = b.k
    AND a.nx IS DISTINCT FROM b.nx GROUP BY a.c, b.c
  UNION ALL SELECT 'rf_dist_left', a.c::text, coalesce(b.c::text, 'null'), count(*) || '|' || count(b.v) FROM g a LEFT JOIN g b
    ON a.k = b.k AND a.nx IS DISTINCT FROM b.d GROUP BY a.c, b.c
$$;
CREATE TABLE with_hook295 AS SELECT * FROM queries295();
SET tessera.enabled = off;
CREATE TABLE without_hook295 AS SELECT * FROM queries295();
SET tessera.enabled = on;
SELECT count(*) AS distinct_sums_differing FROM ((SELECT * FROM with_hook295 EXCEPT ALL SELECT * FROM without_hook295)
  UNION ALL (SELECT * FROM without_hook295 EXCEPT ALL SELECT * FROM with_hook295)) d;
SELECT uses_tessera('SELECT a.x, b.y, sum(DISTINCT a.c), sum(DISTINCT b.y) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS distinct_sums;
SELECT uses_tessera('SELECT a.x, b.y, sum(DISTINCT a.pr) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS distinct_sum_numeric;
SELECT uses_tessera('SELECT a.c, b.c, count(*) FROM g a JOIN g b ON a.k = b.k AND a.nx IS DISTINCT FROM b.nx GROUP BY a.c, b.c') AS pair_distinct;
DROP TABLE with_hook295, without_hook295;
DROP FUNCTION queries295();
CREATE FUNCTION queries312() RETURNS TABLE (q text, i text, j text, s text) LANGUAGE sql AS $$
  SELECT 'st_var', a.x::text, b.y::text, coalesce(var_pop(a.c)::text, 'null') || '|' || coalesce(var_samp(b.y)::text, 'null') ||
    '|' || coalesce(stddev_pop(a.d)::text, 'null') || '|' || coalesce(stddev(a.nx)::text, 'null') FROM g a JOIN h b ON a.k = b.k
    GROUP BY a.x, b.y
  UNION ALL SELECT 'st_cov', a.x::text, b.y::text, coalesce(round(covar_pop(a.c, b.y)::numeric, 9)::text, 'null') || '|' ||
    coalesce(round(covar_samp(a.nx, b.k)::numeric, 9)::text, 'null') || '|' || coalesce(round(corr(a.c, b.y)::numeric, 9)::text, 'null') ||
    '|' || coalesce(round(corr(a.c, a.d)::numeric, 9)::text, 'null') FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y
  UNION ALL SELECT 'st_left', a.c::text, coalesce(b.c::text, 'null'), coalesce(variance(b.d)::text, 'null') || '|' ||
    coalesce(round(corr(a.d, b.d)::numeric, 9)::text, 'null') || '|' || count(*) FROM g a LEFT JOIN g b ON a.k = b.x GROUP BY a.c, b.c
$$;
CREATE TABLE with_hook312 AS SELECT * FROM queries312();
SET tessera.enabled = off;
CREATE TABLE without_hook312 AS SELECT * FROM queries312();
SET tessera.enabled = on;
SELECT count(*) AS stat_sums_differing FROM ((SELECT * FROM with_hook312 EXCEPT ALL SELECT * FROM without_hook312)
  UNION ALL (SELECT * FROM without_hook312 EXCEPT ALL SELECT * FROM with_hook312)) d;
SELECT uses_tessera('SELECT a.x, b.y, var_pop(a.c), corr(a.c, b.y) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS stat_sums;
SELECT uses_tessera('SELECT a.x, b.y, var_pop(a.v) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS stat_double;
DROP TABLE with_hook312, without_hook312;
CREATE TABLE with_star AS SELECT a.x, b.y, count(*) FILTER (WHERE a.c = 1) AS n, count(*) AS m FROM g a JOIN h b ON a.k = b.k
  GROUP BY a.x, b.y;
SET tessera.enabled = off;
CREATE TABLE without_star AS SELECT a.x, b.y, count(*) FILTER (WHERE a.c = 1) AS n, count(*) AS m FROM g a JOIN h b ON a.k = b.k
  GROUP BY a.x, b.y;
SET tessera.enabled = on;
SELECT count(*) AS star_filter_differing FROM ((SELECT * FROM with_star EXCEPT ALL SELECT * FROM without_star)
  UNION ALL (SELECT * FROM without_star EXCEPT ALL SELECT * FROM with_star)) d;
SELECT uses_tessera('SELECT a.x, b.y, count(*) FILTER (WHERE a.c = 1), count(*) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS star_filter;
SELECT uses_tessera('SELECT ''flt_cnt'', a.x::text, b.y::text, count(*) FILTER (WHERE a.c = 1) || ''|'' || count(*) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y') AS star_filter_text;
DROP TABLE with_star, without_star;
PREPARE star_p AS SELECT a.x, b.y, count(*) FILTER (WHERE a.c = 1), count(*) FROM g a JOIN h b ON a.k = b.k GROUP BY a.x, b.y;
SELECT uses_tessera('EXECUTE star_p') AS prepared_on;
SET tessera.enabled = off;
SELECT uses_tessera('EXECUTE star_p') AS prepared_off;
SET tessera.enabled = on;
SELECT uses_tessera('EXECUTE star_p') AS prepared_on_again;
DEALLOCATE star_p;
DROP FUNCTION queries312();
DROP TABLE with_hook293, without_hook293;
DROP FUNCTION queries293();
DROP TABLE with_hook292, without_hook292;
DROP FUNCTION queries292();
DROP TABLE g, h, gx, with_hook29, without_hook29;
DROP FUNCTION queries29();
RESET tessera.force;

DROP SCHEMA u CASCADE;
DROP TABLE t, big, ov, s, r, r2, with_hook, without_hook, nv, inlined_on, inlined_off;
DROP FUNCTION queries(), uses_tessera(text);
