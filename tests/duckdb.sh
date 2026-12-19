#!/bin/bash
set -u
DUCK=${1:?usage: tests/duckdb.sh <duckdb shell built with the extension>}
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
DB=$W/test.duckdb

"$DUCK" "$DB" <<'SQL' > /dev/null || { echo "FAIL setup"; exit 1; }
SELECT setseed(0.42);
CREATE TABLE r AS
  SELECT k, x, v, 'k' || k AS ks, 'item-' || x AS xs,
         k::BIGINT * 1000000007 - 4000000000000000000 AS kw, x::BIGINT * 999999937 + 3000000000000000000 AS xw,
         CASE WHEN x % 10 = 0 THEN NULL ELSE x END AS xn
  FROM (SELECT (random() * 2000)::INTEGER AS k, floor(power(random(), 3) * 600)::INTEGER AS x,
               (1 + floor(random() * 5))::DOUBLE AS v
        FROM range(60000)) g;
CREATE TABLE s AS
  SELECT (random() * 2000)::INTEGER AS k, floor(power(random(), 2) * 300)::INTEGER AS y,
         (1 + floor(random() * 3))::DOUBLE AS w
  FROM range(30000);
CREATE TABLE u AS SELECT DISTINCT k, x FROM r;
CREATE TABLE rn AS
  SELECT k, x, CASE WHEN x % 7 = 3 OR random() < 0.2 THEN NULL ELSE v END AS v,
         CASE WHEN random() < 0.2 THEN NULL ELSE v::INTEGER END AS iv
  FROM r;
SQL
"$DUCK" "$DB" -c "COPY (SELECT k, x FROM r ORDER BY x) TO '$W/r.parquet' (FORMAT parquet);" > /dev/null || { echo "FAIL setup"; exit 1; }
"$DUCK" "$DB" <<'SQL' > /dev/null || { echo "FAIL setup"; exit 1; }
CREATE TABLE rc AS SELECT k, x, v, ((k * 7 + x * 3) % 4)::INTEGER AS c FROM r;
CREATE TABLE tx AS SELECT x::INTEGER AS x, 'n' || (x % 150)::VARCHAR AS name FROM range(600) t(x);
SQL

fails=0
CK="count(*), sum(s)::HUGEINT, sum(s::HUGEINT * hash(i, j))"
check() {
  local name=$1 pre=$2 q=$3 ck=${4:-$CK} want=${5:-}
  cat > "$W/q.sql" <<SQL
$pre
SELECT 'plan';
EXPLAIN SELECT $ck FROM ($q);
SELECT 'on', $ck FROM ($q);
SET tessera_enabled = false;
SELECT 'off', $ck FROM ($q);
SQL
  "$DUCK" -readonly -csv -noheader "$DB" < "$W/q.sql" > "$W/q.out" 2>&1
  local on off plan pruned=1
  on=$(grep '^on,' "$W/q.out" | cut -d, -f2-)
  off=$(grep '^off,' "$W/q.out" | cut -d, -f2-)
  plan=$(grep -c -E "TESSERA|─ Tessera " "$W/q.out")
  [ -z "$want" ] || grep -qF "Prune: $want" "$W/q.out" || pruned=0
  if [ -n "$on" ] && [ "$on" = "$off" ] && [ "$plan" -gt 0 ] && [ "$pruned" = 1 ]; then
    echo "ok   $name"
  else
    echo "FAIL $name: tessera=($on) engine=($off) plan=$plan pruned=$pruned"
    fails=$((fails + 1))
  fi
}

SELF="FROM r a, r b WHERE a.k = b.k"
check count "" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s $SELF GROUP BY a.x, b.x"
check lt "" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s $SELF AND a.x < b.x GROUP BY a.x, b.x"
check le_sum "" "SELECT a.x AS i, b.x AS j, SUM(a.v * b.v) AS s $SELF AND a.x <= b.x GROUP BY a.x, b.x"
check gt_sum "" "SELECT a.x AS i, b.x AS j, SUM(a.v * b.v) AS s $SELF AND a.x > b.x GROUP BY a.x, b.x"
check distinct "" "SELECT i, j, 1 AS s FROM (SELECT DISTINCT a.x AS i, b.x AS j $SELF)"
check having "" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s $SELF AND a.x < b.x GROUP BY a.x, b.x HAVING COUNT(*) >= 20" "$CK" ">= 20"
check topk "" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s $SELF AND a.x < b.x GROUP BY a.x, b.x ORDER BY s DESC LIMIT 100" \
  "count(*), sum(s)::HUGEINT" "top 100"
check strings "" "SELECT a.xs AS i, b.xs AS j, COUNT(*) AS s FROM r a, r b WHERE a.ks = b.ks AND a.xs < b.xs GROUP BY a.xs, b.xs"
check wide "" "SELECT a.xw AS i, b.xw AS j, SUM(a.v * b.v) AS s FROM r a, r b WHERE a.kw = b.kw GROUP BY a.xw, b.xw"
check frontier_count "SET tessera_frontier = 512;" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s $SELF GROUP BY a.x, b.x"
check frontier_le_sum "SET tessera_frontier = 512;" \
  "SELECT a.x AS i, b.x AS j, SUM(a.v * b.v) AS s $SELF AND a.x <= b.x GROUP BY a.x, b.x"
check join_count "" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s FROM r a JOIN r b ON a.k = b.k GROUP BY a.x, b.x"
check cross_count "" "SELECT a.x AS i, b.y AS j, COUNT(*) AS s FROM r a, s b WHERE a.k = b.k GROUP BY a.x, b.y"
check cross_sum "" "SELECT a.x AS i, b.y AS j, SUM(a.v * b.w) AS s FROM r a, s b WHERE a.k = b.k GROUP BY a.x, b.y"
check ne "" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s $SELF AND a.x <> b.x GROUP BY a.x, b.x"
check avg "" "SELECT a.x AS i, b.x AS j, AVG(a.v * b.v) AS s $SELF GROUP BY a.x, b.x" "count(*), sum(hash(i, j, s))"
check three_aggs "" "SELECT a.x AS i, b.y AS j, COUNT(*) AS s, SUM(a.v * b.w) AS t, AVG(a.v * b.w) AS m
  FROM r a, s b WHERE a.k = b.k GROUP BY a.x, b.y" "count(*), sum(s)::HUGEINT, sum(hash(i, j, s, t, m))"
check count_distinct "" "SELECT a.x AS i, b.x AS j, COUNT(DISTINCT a.k) AS s $SELF AND a.x < b.x GROUP BY a.x, b.x"
check key_two_columns "" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s FROM r a, r b WHERE a.k = b.k AND a.x % 4 = b.x % 4
  GROUP BY a.x, b.x"
check key_computed "" "SELECT a.x AS i, b.y AS j, COUNT(*) AS s FROM r a, s b WHERE a.k % 500 = b.k % 500 GROUP BY a.x, b.y"
check group_computed "" "SELECT a.x % 10 AS i, b.x AS j, COUNT(*) AS s $SELF GROUP BY a.x % 10, b.x"
check group_three "" "SELECT a.x % 3 || '-' || a.x AS i, b.y AS j, COUNT(*) AS s FROM r a, s b WHERE a.k = b.k
  GROUP BY a.x % 3, a.x, b.y"
check null_groups "" "SELECT a.xn AS i, b.xn AS j, COUNT(*) AS s $SELF GROUP BY a.xn, b.xn"
check null_distinct_from "" "SELECT a.xn AS i, b.xn AS j, COUNT(*) AS s $SELF AND a.xn IS DISTINCT FROM b.xn
  GROUP BY a.xn, b.xn"
check filters "" "SELECT a.x AS i, b.y AS j, SUM(a.v * b.w) AS s FROM r a, s b WHERE a.k = b.k AND a.v > 2 AND b.w < 3
  GROUP BY a.x, b.y"

check parquet_file "" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s FROM '$W/r.parquet' a JOIN '$W/r.parquet' b ON a.k = b.k GROUP BY a.x, b.x"
check rank_per_group "" "SELECT i, j, s FROM (SELECT a.x AS i, b.x AS j, COUNT(*) AS s, RANK() OVER (PARTITION BY a.x ORDER BY COUNT(*) DESC) AS rn $SELF GROUP BY a.x, b.x) WHERE rn <= 3" "$CK" "rank <= 3"
check row_number_per_group "" "SELECT i, j, s FROM (SELECT a.x AS i, b.x AS j, COUNT(*) AS s, ROW_NUMBER() OVER (PARTITION BY a.x ORDER BY COUNT(*) DESC, b.x) AS rn $SELF GROUP BY a.x, b.x) WHERE rn <= 5" "$CK" "rank <= 5"
check cosine "" "SELECT a.x AS i, b.x AS j, SUM(a.v * b.v) / (sqrt(SUM(a.v * a.v)) * sqrt(SUM(b.v * b.v))) AS s $SELF GROUP BY a.x, b.x" \
  "count(*), sum(round(s * 1000000))::HUGEINT, sum(round(s * 1000000)::HUGEINT * hash(i, j))"
NSELF="FROM rn a, rn b WHERE a.k = b.k"
check null_sum "" "SELECT a.x AS i, b.x AS j, SUM(a.v * b.v) AS s $NSELF GROUP BY a.x, b.x" "count(s), $CK"
check null_cosine "" "SELECT a.x AS i, b.x AS j, SUM(a.v * b.v) / (sqrt(SUM(a.v * a.v)) * sqrt(SUM(b.v * b.v))) AS s $NSELF GROUP BY a.x, b.x" \
  "count(*), count(s), sum(round(s * 1000000))::HUGEINT, sum(round(s * 1000000)::HUGEINT * hash(i, j))"
check null_avg_count "" "SELECT a.x AS i, b.x AS j, AVG(a.v * b.v) AS s, COUNT(a.v) AS c $NSELF GROUP BY a.x, b.x" \
  "count(*), count(s), sum(hash(i, j, s, c))"
check null_integers "" "SELECT a.x AS i, b.x AS j, SUM(a.iv * b.iv) AS s $NSELF AND a.x < b.x GROUP BY a.x, b.x" "count(s), $CK"

LIM="SET tessera_min_expansion = 0; SET tessera_min_expansion_cross = 0; SET tessera_min_expansion_measured = 0;"
check lookup_names "$LIM" "SELECT ta.name AS i, tb.name AS j, COUNT(*) AS s FROM r a JOIN r b ON a.k = b.k
  JOIN tx ta ON a.x = ta.x JOIN tx tb ON b.x = tb.x GROUP BY ta.name, tb.name"
check chain_three "$LIM" "SELECT a.x AS i, c.y AS j, COUNT(*) AS s FROM r a JOIN r b ON a.k = b.k JOIN s c ON b.x = c.k
  GROUP BY a.x, c.y"
check left_join "$LIM" "SELECT a.x AS i, b.y AS j, COUNT(*) AS s, SUM(a.v * b.w) AS t FROM r a LEFT JOIN s b
  ON a.k = b.k AND b.y < 30 GROUP BY a.x, b.y" "count(*), count(j), sum(s)::HUGEINT, sum(s::HUGEINT * hash(i, j)), count(t), sum(t)::HUGEINT"
check min_max "$LIM" "SELECT a.x AS i, b.y AS j, MIN(a.v * b.w) AS s, MAX(a.c) AS m FROM rc a JOIN s b ON a.k = b.k
  GROUP BY a.x, b.y" "count(*), sum(s)::HUGEINT, sum(hash(i, j, s, m))"
check min_plus "$LIM" "SELECT a.x AS i, b.x AS j, COUNT(*) AS n, MIN(a.c + b.c) AS s FROM rc a JOIN rc b ON a.k = b.k
  GROUP BY a.x, b.x" "count(*), sum(s)::HUGEINT, sum(hash(i, j, n, s))"
check row_condition "$LIM" "SELECT a.x AS i, b.x AS j, COUNT(*) AS s FROM rc a JOIN rc b ON a.k = b.k AND a.c < b.c
  GROUP BY a.x, b.x"
check distinct_column "$LIM" "SELECT a.x AS i, b.x AS j, COUNT(DISTINCT a.c) AS s, SUM(DISTINCT b.c) AS t FROM rc a
  JOIN rc b ON a.k = b.k GROUP BY a.x, b.x" "count(*), sum(s)::HUGEINT, sum(hash(i, j, s, t))"
check filter_clause "$LIM" "SELECT a.x AS i, b.y AS j, COUNT(*) FILTER (WHERE a.c = 1) AS s,
  SUM(a.v * b.w) FILTER (WHERE b.y < 100) AS t FROM rc a JOIN s b ON a.k = b.k GROUP BY a.x, b.y" \
  "count(*), sum(s)::HUGEINT, sum(hash(i, j, s, t))"
check statistics "$LIM" "SELECT a.x % 10 AS i, b.x % 10 AS j, var_samp(a.c) AS s, corr(a.c, b.c) AS m FROM rc a
  JOIN rc b ON a.k = b.k GROUP BY a.x % 10, b.x % 10" \
  "count(*), count(s), sum(round(s * 1000 + 0.000123457))::HUGEINT, count(m), sum(CASE WHEN isnan(m) THEN 1 ELSE 0 END),
  sum(CASE WHEN isnan(m) THEN 0 ELSE round(m * 1000 + 0.000123457) END)::HUGEINT"
check computed_weight "$LIM" "SELECT a.x AS i, b.y AS j, SUM((a.c + 1) * b.w) AS s FROM rc a JOIN s b ON a.k = b.k
  GROUP BY a.x, b.y"
check no_group_by "$LIM" "SELECT COUNT(*) AS s, SUM(a.v * b.w) AS t FROM r a JOIN s b ON a.k = b.k" \
  "count(*), sum(s)::HUGEINT, sum(t)::HUGEINT"

sim() {
  local name=$1 measure=$2 t=$3 formula=$4
  cat > "$W/q.sql" <<SQL
SET tessera_enabled = false;
WITH c AS (SELECT a.x AS i, b.x AS j, COUNT(*)::DOUBLE AS n FROM u a, u b WHERE a.k = b.k AND a.x < b.x GROUP BY a.x, b.x),
     d AS (SELECT x, COUNT(*)::DOUBLE AS n FROM u GROUP BY x),
     ref AS (SELECT c.i, c.j, $formula AS s FROM c, d di, d dj WHERE di.x = c.i AND dj.x = c.j),
     q AS (SELECT i, j FROM ref WHERE s >= $t),
     t AS (SELECT x0, x1, s FROM tessera_sim('u', 'k', 'x', '$measure', $t))
SELECT 'res', (SELECT count(*) FROM t), (SELECT count(*) FROM q),
       (SELECT count(*) FROM (SELECT x0, x1 FROM t EXCEPT ALL SELECT i, j FROM q))
       + (SELECT count(*) FROM (SELECT i, j FROM q EXCEPT ALL SELECT x0, x1 FROM t)),
       (SELECT coalesce(max(abs(t.s - ref.s) / t.s), 0) FROM t, ref WHERE ref.i = t.x0 AND ref.j = t.x1) < 1e-12;
SQL
  local res
  res=$("$DUCK" -readonly -csv -noheader "$DB" < "$W/q.sql" 2>&1 | grep '^res,')
  IFS=, read -r _ nt nq nd vok <<< "$res"
  if [ -n "$res" ] && [ "$nt" = "$nq" ] && [ "$nd" = 0 ] && [ "$vok" = true ] && [ "$nt" -gt 0 ]; then
    echo "ok   $name"
  else
    echo "FAIL $name: $res"
    fails=$((fails + 1))
  fi
}
sim sim_jaccard jaccard 0.1 "c.n / (di.n + dj.n - c.n)"
sim sim_cosine cosine 0.2 "c.n / sqrt(di.n * dj.n)"

[ $fails = 0 ] && echo "all passed" || echo "$fails failed"
[ $fails = 0 ]
