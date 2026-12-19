#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tessera_c.h"

static int fails = 0;
static volatile double zero_double = 0.0;
#define CHECK(c, ...)                                   \
  do {                                                  \
    if (!(c)) {                                         \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      fprintf(stderr, __VA_ARGS__);                     \
      fprintf(stderr, "\n");                            \
      fails++;                                          \
      return;                                           \
    }                                                   \
  } while (0)

static uint64_t rng = 88172645463325252ull;
static uint64_t next_u64(void) {
  rng ^= rng << 13;
  rng ^= rng >> 7;
  rng ^= rng << 17;
  return rng;
}

typedef struct {
  int64_t x0, x1;
  double v;
} Row;

static int value_kind = 0, wide_runs = 0;
static double draw_value(int m) {
  if (value_kind == 1) return 256 + (double)(next_u64() % 3840);
  if (value_kind == 2) return 65536 + (double)(next_u64() % 1000);
  return 1 + (double)(next_u64() % m);
}

static int cmp_row(const void *a, const void *b) {
  const Row *p = a, *q = b;
  if (p->x0 != q->x0) return p->x0 < q->x0 ? -1 : 1;
  if (p->x1 != q->x1) return p->x1 < q->x1 ? -1 : 1;
  return 0;
}

static int expect_general(const int64_t *k, const int64_t *x, const double *v, size_t n) {
  if (!v) return 0;
  for (size_t a = 0; a < n; a++) {
    double s = 0;
    for (size_t b = 0; b < n; b++)
      if (k[b] == k[a] && x[b] == x[a]) s += v[b];
    if (s < 1 || s > 65535 || s != (double)(int64_t)s) return 1;
  }
  return 0;
}

static size_t brute(const int64_t *k, const int64_t *x, const double *v, size_t n, int mode, double minv, Row **out) {
  size_t cap = n * n + 1, m = 0;
  Row *r = malloc(sizeof(Row) * cap);
  for (size_t a = 0; a < n; a++)
    for (size_t b = 0; b < n; b++) {
      if (k[a] != k[b]) continue;
      if (mode == 1 && !(x[a] < x[b])) continue;
      if (mode == 2 && !(x[a] <= x[b])) continue;
      if (mode == 3 && x[a] == x[b]) continue;
      r[m].x0 = x[a];
      r[m].x1 = x[b];
      r[m].v = v ? v[a] * v[b] : 1;
      m++;
    }
  qsort(r, m, sizeof(Row), cmp_row);
  size_t w = 0;
  for (size_t i = 0; i < m; i++) {
    if (w && r[w - 1].x0 == r[i].x0 && r[w - 1].x1 == r[i].x1) r[w - 1].v += r[i].v;
    else r[w++] = r[i];
  }
  size_t f = 0;
  for (size_t i = 0; i < w; i++)
    if (r[i].v >= minv) r[f++] = r[i];
  *out = r;
  return f;
}

static size_t collect(tessera_query_c *q, int batch, double minv, Row **out) {
  size_t cap = 1024, m = 0;
  Row *r = malloc(sizeof(Row) * cap);
  int64_t x0[7], x1[7], vi[7];
  double vd[7];
  for (;;) {
    size_t got;
    if (batch) {
      got = tessera_c_next_batch(q, x0, x1, vi, vd, 7);
    } else {
      int gen;
      got = tessera_c_next(q, &x0[0], &x1[0], &vi[0], &vd[0], &gen);
      if (got && !gen) vd[0] = (double)vi[0];
    }
    if (!got) break;
    for (size_t i = 0; i < got; i++) {
      if (vd[i] < minv) continue;
      if (m == cap) r = realloc(r, sizeof(Row) * (cap *= 2));
      r[m].x0 = x0[i];
      r[m].x1 = x1[i];
      r[m].v = vd[i];
      m++;
    }
  }
  qsort(r, m, sizeof(Row), cmp_row);
  *out = r;
  return m;
}

static int same(const Row *a, size_t na, const Row *b, size_t nb) {
  if (na != nb) return 0;
  for (size_t i = 0; i < na; i++)
    if (a[i].x0 != b[i].x0 || a[i].x1 != b[i].x1 || a[i].v != b[i].v) return 0;
  return 1;
}

static void test_wide(int mode, int with_v, int batch, size_t budget, double minv) {
  enum { N = 600 };
  int64_t kv[40], xv[30], k[N], x[N];
  double v[N];
  for (int i = 0; i < 40; i++) kv[i] = (int64_t)next_u64();
  for (int i = 0; i < 30; i++) xv[i] = (int64_t)next_u64();
  xv[0] = INT64_MIN;
  xv[1] = INT64_MAX;
  kv[0] = INT64_MAX;
  for (int i = 0; i < N; i++) {
    k[i] = kv[next_u64() % 40];
    x[i] = xv[(next_u64() % 30) * (next_u64() % 30) / 29];
    v[i] = draw_value(5);
  }
  tessera_query_c *q = tessera_c_new(with_v);
  CHECK(q && tessera_c_add(q, k, x, with_v ? v : NULL, N) == TESSERA_C_OK, "add");
  tessera_c_set_memory(q, budget, NULL);
  char err[256];
  int rc = tessera_c_run(q, mode, 1, (uint64_t)minv, -1, 4, -1, 0, err, sizeof err);
  CHECK(rc == TESSERA_C_OK, "run: %s", err);
  const int want_general = expect_general(k, x, with_v ? v : NULL, N);
  CHECK(tessera_c_general(q) == want_general, "wide keys value kind %d v %d: general %d, expected %d", value_kind, with_v,
        tessera_c_general(q), want_general);
  if (with_v && value_kind == 1 && !want_general) wide_runs++;
  Row *a, *b;
  size_t na = collect(q, batch, minv, &a), nb = brute(k, x, with_v ? v : NULL, N, mode, minv, &b);
  CHECK(same(a, na, b, nb), "wide keys mode %d v %d batch %d budget %zu value kind %d: %zu rows vs brute force %zu", mode,
        with_v, batch, budget, value_kind, na, nb);
  free(a);
  free(b);
  tessera_c_free(q);
}

static int str_rank(char pool[][8], int ns, const char *s) {
  int below = 0;
  for (int j = 0; j < ns; j++) {
    int dup = 0;
    for (int m = 0; m < j; m++) dup |= strcmp(pool[m], pool[j]) == 0;
    if (!dup) below += strcmp(pool[j], s) < 0;
  }
  return below;
}

static void test_strings(int mode, int with_v) {
  enum { N = 500, NS = 25 };
  char pool[NS][8];
  for (int i = 0; i < NS; i++) {
    int len = 1 + (int)(next_u64() % 6);
    for (int c = 0; c < len; c++) pool[i][c] = "ab\xc3\xa9z"[next_u64() % 5];
    pool[i][len] = 0;
  }
  tessera_dict_c *dk = tessera_dict_new(), *dx = tessera_dict_new();
  int64_t k[N], x[N], bk[N], bx[N];
  double v[N];
  for (int i = 0; i < N; i++) {
    const char *ks = pool[next_u64() % NS], *xs = pool[(next_u64() % NS) * (next_u64() % NS) / (NS - 1)];
    v[i] = 1 + (double)(next_u64() % 3);
    k[i] = tessera_dict_code(dk, ks, strlen(ks));
    x[i] = tessera_dict_code(dx, xs, strlen(xs));
    bk[i] = str_rank(pool, NS, ks);
    bx[i] = str_rank(pool, NS, xs);
  }
  tessera_query_c *q = tessera_c_new(with_v);
  CHECK(q && tessera_c_add(q, k, x, with_v ? v : NULL, N) == TESSERA_C_OK, "add");
  tessera_c_set_xdict(q, dx);
  char err[256];
  CHECK(tessera_c_run(q, mode, 1, 0, -1, 4, -1, 0, err, sizeof err) == TESSERA_C_OK, "run: %s", err);
  Row *a, *b;
  size_t na = collect(q, 0, 0, &a), nb = brute(bk, bx, with_v ? v : NULL, N, mode, 0, &b);
  for (size_t i = 0; i < na; i++) {
    size_t l0, l1;
    const char *s0 = tessera_c_xstr(q, a[i].x0, &l0), *s1 = tessera_c_xstr(q, a[i].x1, &l1);
    CHECK(s0 && s1 && l0 < 8 && l1 < 8, "xstr");
    char t0[8], t1[8];
    memcpy(t0, s0, l0);
    t0[l0] = 0;
    memcpy(t1, s1, l1);
    t1[l1] = 0;
    a[i].x0 = str_rank(pool, NS, t0);
    a[i].x1 = str_rank(pool, NS, t1);
  }
  qsort(a, na, sizeof(Row), cmp_row);
  CHECK(same(a, na, b, nb), "string keys mode %d v %d: %zu rows vs brute force %zu", mode, with_v, na, nb);
  free(a);
  free(b);
  tessera_c_free(q);
  tessera_dict_free(dk);
  tessera_dict_free(dx);
}

typedef struct {
  int64_t k, x;
  double v;
} KRow;
static int cmp_krow(const void *a, const void *b) {
  const KRow *p = a, *q = b;
  return p->k < q->k ? -1 : p->k > q->k;
}
static size_t brute_cross(const int64_t *rk, const int64_t *rx, const double *rv, size_t nr, const int64_t *sk,
                          const int64_t *sy, const double *sw, size_t ns, double minv, Row **out) {
  KRow *a = malloc(sizeof(KRow) * nr), *b = malloc(sizeof(KRow) * ns);
  for (size_t i = 0; i < nr; i++) a[i] = (KRow){rk[i], rx[i], rv ? rv[i] : 1};
  for (size_t i = 0; i < ns; i++) b[i] = (KRow){sk[i], sy[i], sw ? sw[i] : 1};
  qsort(a, nr, sizeof(KRow), cmp_krow);
  qsort(b, ns, sizeof(KRow), cmp_krow);
  size_t cap = 1024, m = 0;
  Row *r = malloc(sizeof(Row) * cap);
  for (size_t i = 0, j = 0; i < nr && j < ns;) {
    if (a[i].k < b[j].k) { i++; continue; }
    if (a[i].k > b[j].k) { j++; continue; }
    size_t i1 = i, j1 = j;
    while (i1 < nr && a[i1].k == a[i].k) i1++;
    while (j1 < ns && b[j1].k == b[j].k) j1++;
    for (size_t p = i; p < i1; p++)
      for (size_t q = j; q < j1; q++) {
        if (m == cap) r = realloc(r, sizeof(Row) * (cap *= 2));
        r[m++] = (Row){a[p].x, b[q].x, a[p].v * b[q].v};
      }
    i = i1;
    j = j1;
  }
  qsort(r, m, sizeof(Row), cmp_row);
  size_t w = 0;
  for (size_t i = 0; i < m; i++) {
    if (w && r[w - 1].x0 == r[i].x0 && r[w - 1].x1 == r[i].x1) r[w - 1].v += r[i].v;
    else r[w++] = r[i];
  }
  size_t f = 0;
  for (size_t i = 0; i < w; i++)
    if (r[i].v >= minv) r[f++] = r[i];
  free(a);
  free(b);
  *out = r;
  return f;
}

static void test_cross(int with_v, int batch, size_t budget, double minv, int64_t frontier, int nr, int ns, int nk,
                       int nx, int ny) {
  int64_t *rk = malloc(8 * nr), *rx = malloc(8 * nr), *sk = malloc(8 * ns), *sy = malloc(8 * ns);
  double *rv = malloc(8 * nr), *sw = malloc(8 * ns);
  const int64_t kmul = 1000000007, xoff = INT64_MIN + 12345, ymul = -999999937;
  for (int i = 0; i < nr; i++) {
    rk[i] = (int64_t)(next_u64() % nk) * kmul;
    rx[i] = xoff + (int64_t)((next_u64() % nx) * (next_u64() % nx) / nx);
    rv[i] = draw_value(4);
  }
  for (int i = 0; i < ns; i++) {
    sk[i] = (int64_t)(next_u64() % nk) * kmul;
    sy[i] = (int64_t)((next_u64() % ny) * (next_u64() % ny) / ny) * ymul;
    sw[i] = draw_value(3);
  }
  tessera_query_c *q = tessera_c_new_cross(with_v);
  CHECK(q && tessera_c_add(q, rk, rx, with_v ? rv : NULL, nr) == TESSERA_C_OK &&
            tessera_c_add_y(q, sk, sy, with_v ? sw : NULL, ns) == TESSERA_C_OK, "cross add");
  tessera_c_set_memory(q, budget, NULL);
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, (uint64_t)minv, -1, 4, frontier, 0, err, sizeof err) == TESSERA_C_OK, "cross run: %s", err);
  const int want_general = with_v && (expect_general(rk, rx, rv, nr) || expect_general(sk, sy, sw, ns));
  CHECK(tessera_c_general(q) == want_general, "cross value kind %d v %d: general %d, expected %d", value_kind, with_v,
        tessera_c_general(q), want_general);
  if (with_v && value_kind == 1 && !want_general) wide_runs++;
  Row *a, *b;
  size_t na = collect(q, batch, minv, &a);
  size_t nb = brute_cross(rk, rx, with_v ? rv : NULL, nr, sk, sy, with_v ? sw : NULL, ns, minv, &b);
  CHECK(same(a, na, b, nb), "cross v %d batch %d budget %zu having %g frontier %lld value kind %d: %zu rows vs brute force %zu",
        with_v, batch, budget, minv, (long long)frontier, value_kind, na, nb);
  free(a);
  free(b);
  tessera_c_free(q);
  free(rk); free(rx); free(sk); free(sy); free(rv); free(sw);
}

static void test_cross_strings(int with_v) {
  enum { N = 3000, NS = 40 };
  char pool[NS][8];
  for (int i = 0; i < NS; i++) {
    int len = 1 + (int)(next_u64() % 6);
    for (int c = 0; c < len; c++) pool[i][c] = "ab\xc3\xa9z"[next_u64() % 5];
    pool[i][len] = 0;
  }
  tessera_dict_c *dk = tessera_dict_new(), *dx = tessera_dict_new(), *dy = tessera_dict_new();
  int64_t rk[N], rx[N], sk[N], sy[N], brk[N], brx[N], bsk[N], bsy[N];
  double rv[N], sw[N];
  for (int i = 0; i < N; i++) {
    const char *a = pool[next_u64() % NS], *b = pool[next_u64() % NS], *c = pool[next_u64() % NS], *d = pool[next_u64() % NS];
    rk[i] = tessera_dict_code(dk, a, strlen(a));
    rx[i] = tessera_dict_code(dx, b, strlen(b));
    sk[i] = tessera_dict_code(dk, c, strlen(c));
    sy[i] = tessera_dict_code(dy, d, strlen(d));
    brk[i] = str_rank(pool, NS, a);
    brx[i] = str_rank(pool, NS, b);
    bsk[i] = str_rank(pool, NS, c);
    bsy[i] = str_rank(pool, NS, d);
    rv[i] = 1 + (double)(next_u64() % 3);
    sw[i] = 0.5 * (double)(next_u64() % 5);
  }
  tessera_query_c *q = tessera_c_new_cross(with_v);
  CHECK(q && tessera_c_add(q, rk, rx, with_v ? rv : NULL, N) == 0 && tessera_c_add_y(q, sk, sy, with_v ? sw : NULL, N) == 0,
        "add");
  tessera_c_set_xdict(q, dx);
  tessera_c_set_ydict(q, dy);
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, 0, -1, 4, -1, 0, err, sizeof err) == TESSERA_C_OK, "run: %s", err);
  Row *a, *b;
  size_t na = collect(q, 1, -1e300, &a), nb = brute_cross(brk, brx, with_v ? rv : NULL, N, bsk, bsy, with_v ? sw : NULL, N, -1e300, &b);
  for (size_t i = 0; i < na; i++) {
    size_t l0, l1;
    const char *s0 = tessera_c_xstr(q, a[i].x0, &l0), *s1 = tessera_c_ystr(q, a[i].x1, &l1);
    CHECK(s0 && s1 && l0 < 8 && l1 < 8, "xstr / ystr");
    char t0[8], t1[8];
    memcpy(t0, s0, l0);
    t0[l0] = 0;
    memcpy(t1, s1, l1);
    t1[l1] = 0;
    a[i].x0 = str_rank(pool, NS, t0);
    a[i].x1 = str_rank(pool, NS, t1);
  }
  qsort(a, na, sizeof(Row), cmp_row);
  CHECK(same(a, na, b, nb), "cross strings v %d: %zu rows vs brute force %zu", with_v, na, nb);
  free(a);
  free(b);
  tessera_c_free(q);
  tessera_dict_free(dk);
  tessera_dict_free(dx);
  tessera_dict_free(dy);
}

static double sim_of(int m, double c, double ni, double nj) {
  switch (m) {
    case 1: return c / __builtin_sqrt(ni * nj);
    case 2: return c / (ni + nj - c);
    case 3: return 2 * c / (ni + nj);
    default: return c / (ni < nj ? ni : nj);
  }
}

static void test_similarity(int measure, double t, int mode, int with_v, int dups, int64_t frontier) {
  enum { N = 30000, NK = 600, NX = 400 };
  static int64_t k[N], x[N];
  static double v[N];
  for (int i = 0; i < N; i++) {
    k[i] = (int64_t)(next_u64() % NK);
    x[i] = (int64_t)((next_u64() % NX) * (next_u64() % NX) / NX);
    v[i] = with_v ? 1 + (double)(next_u64() % 3) : 1;
  }
  int n = N;
  if (!dups) {
    KRow *p = malloc(sizeof(KRow) * N);
    for (int i = 0; i < N; i++) p[i] = (KRow){k[i] * 1000003 + x[i], i, 0};
    qsort(p, N, sizeof(KRow), cmp_krow);
    n = 0;
    for (int i = 0; i < N; i++)
      if (i == 0 || p[i].k != p[i - 1].k) { k[n] = k[p[i].x]; x[n] = x[p[i].x]; v[n] = 1; n++; }
    free(p);
  }
  Row *b;
  size_t nb = brute(k, x, with_v ? v : NULL, n, 0, -1e300, &b);
  size_t nx = 0;
  int64_t *ix = malloc(sizeof(int64_t) * nb);
  double *sz = malloc(sizeof(double) * nb);
  for (size_t i = 0; i < nb; i++)
    if (b[i].x0 == b[i].x1) { ix[nx] = b[i].x0; sz[nx++] = b[i].v; }
  size_t m = 0;
  for (size_t i = 0; i < nb; i++) {
    if (mode == 1 && b[i].x0 >= b[i].x1) continue;
    if (mode == 2 && b[i].x0 > b[i].x1) continue;
    if (mode == 3 && b[i].x0 == b[i].x1) continue;
    double ni = 0, nj = 0;
    for (size_t q = 0; q < nx; q++) {
      if (ix[q] == b[i].x0) ni = sz[q];
      if (ix[q] == b[i].x1) nj = sz[q];
    }
    const double s = sim_of(measure, b[i].v, ni, nj);
    if (s >= t) b[m++] = (Row){b[i].x0, b[i].x1, s};
  }
  tessera_query_c *q = tessera_c_new(with_v);
  CHECK(q && tessera_c_add(q, k, x, with_v ? v : NULL, n) == 0, "add");
  tessera_c_set_similarity(q, measure, t);
  char err[256];
  CHECK(tessera_c_run(q, mode, 1, 0, -1, 4, frontier, 0, err, sizeof err) == TESSERA_C_OK, "run: %s", err);
  CHECK(tessera_c_general(q) == 1, "similarity values are doubles");
  Row *a;
  size_t na = collect(q, 1, -1e300, &a);
  CHECK(same(a, na, b, m), "similarity m %d t %g mode %d v %d dups %d frontier %lld: %zu rows vs brute force %zu", measure,
        t, mode, with_v, dups, (long long)frontier, na, m);
  free(a);
  free(b);
  free(ix);
  free(sz);
  tessera_c_free(q);
}

static void test_similarity_nested(int measure, double t, int mode, int64_t frontier) {
  enum { NK = 2000, NP = 30, NC = 19, CAP = NP * (NC + 1) * 200 };
  int64_t *k = malloc(sizeof(int64_t) * CAP), *x = malloc(sizeof(int64_t) * CAP);
  int n = 0;
  int *rows = malloc(sizeof(int) * NK);
  for (int p = 0; p < NP; p++) {
    const int sp = 20 + (int)(next_u64() % 180);
    for (int i = 0; i < NK; i++) rows[i] = i;
    for (int i = 0; i < sp; i++) {
      const int j = i + (int)(next_u64() % (NK - i));
      const int tmp = rows[i]; rows[i] = rows[j]; rows[j] = tmp;
      k[n] = rows[i]; x[n] = p * 100; n++;
    }
    for (int c = 1; c <= NC; c++) {
      const int sc = (sp * c + 19) / 20;
      for (int i = 0; i < sc; i++) {
        const int j = i + (int)(next_u64() % (sp - i));
        const int tmp = rows[i]; rows[i] = rows[j]; rows[j] = tmp;
        k[n] = rows[i]; x[n] = p * 100 + c; n++;
      }
    }
  }
  free(rows);
  Row *b;
  size_t nb = brute_cross(k, x, NULL, n, k, x, NULL, n, -1e300, &b);
  size_t nx = 0;
  int64_t *ix = malloc(sizeof(int64_t) * nb);
  double *sz = malloc(sizeof(double) * nb);
  for (size_t i = 0; i < nb; i++)
    if (b[i].x0 == b[i].x1) { ix[nx] = b[i].x0; sz[nx++] = b[i].v; }
  size_t m = 0;
  for (size_t i = 0; i < nb; i++) {
    if (mode == 1 && b[i].x0 >= b[i].x1) continue;
    if (mode == 2 && b[i].x0 > b[i].x1) continue;
    if (mode == 3 && b[i].x0 == b[i].x1) continue;
    double ni = 0, nj = 0;
    for (size_t q = 0; q < nx; q++) {
      if (ix[q] == b[i].x0) ni = sz[q];
      if (ix[q] == b[i].x1) nj = sz[q];
    }
    const double s = sim_of(measure, b[i].v, ni, nj);
    if (s >= t) b[m++] = (Row){b[i].x0, b[i].x1, s};
  }
  tessera_query_c *q = tessera_c_new(0);
  CHECK(q && tessera_c_add(q, k, x, NULL, n) == 0, "add");
  tessera_c_set_similarity(q, measure, t);
  char err[256];
  CHECK(tessera_c_run(q, mode, 1, 0, -1, 4, frontier, 0, err, sizeof err) == TESSERA_C_OK, "run: %s", err);
  Row *a;
  size_t na = collect(q, 1, -1e300, &a);
  CHECK(same(a, na, b, m), "nested similarity m %d t %g mode %d frontier %lld: %zu rows vs brute force %zu", measure, t,
        mode, (long long)frontier, na, m);
  free(a); free(b); free(ix); free(sz); free(k); free(x);
  tessera_c_free(q);
}

static void test_bag(int mode, double minv) {
  enum { N = 2000 };
  int64_t k[N], x[N];
  for (int i = 0; i < N; i++) {
    if (i < 1500) {
      k[i] = (int64_t)(next_u64() % 2);
      x[i] = (int64_t)(next_u64() % 2);
    } else {
      k[i] = (int64_t)(next_u64() % 50);
      x[i] = 2 + (int64_t)(next_u64() % 40);
    }
  }
  tessera_query_c *q = tessera_c_new(0);
  CHECK(q && tessera_c_add(q, k, x, NULL, N) == TESSERA_C_OK, "bag add");
  char err[256];
  CHECK(tessera_c_run(q, mode, 1, (uint64_t)(minv > 0 ? minv : 0), -1, 4, -1, 0, err, sizeof err) == TESSERA_C_OK,
        "bag run: %s", err);
  CHECK(tessera_c_general(q) == 0, "bag counts are integers");
  Row *a, *b;
  size_t na = collect(q, 1, minv, &a), nb = brute(k, x, NULL, N, mode, minv, &b);
  CHECK(same(a, na, b, nb), "bag mode %d having %g: %zu rows vs brute force %zu", mode, minv, na, nb);
  free(a);
  free(b);
  tessera_c_free(q);
}

static void test_distinct_keys(int mode, int cross, double minv) {
  enum { N = 3000 };
  static int64_t k[N], x[N], dk[N], dx[N];
  static double v[N];
  size_t nd = 0;
  for (int i = 0; i < N; i++) {
    k[i] = (int64_t)(next_u64() % (i < 2000 ? 3 : 60));
    x[i] = i < 2000 ? (int64_t)(next_u64() % 3) : 3 + (int64_t)(next_u64() % 50);
    v[i] = 1;
    int seen = 0;
    for (size_t j = 0; j < nd && !seen; j++) seen = dk[j] == k[i] && dx[j] == x[i];
    if (!seen) {
      dk[nd] = k[i];
      dx[nd] = x[i];
      nd++;
    }
  }
  tessera_query_c *q = cross ? tessera_c_new_cross(0) : tessera_c_new(0);
  CHECK(q && tessera_c_add(q, k, x, NULL, N) == TESSERA_C_OK, "distinct add");
  if (cross) CHECK(tessera_c_add_y(q, k, x, NULL, N) == TESSERA_C_OK, "distinct add_y");
  tessera_c_set_distinct_keys(q, 1);
  char err[256];
  CHECK(tessera_c_run(q, mode, 1, (uint64_t)(minv > 0 ? minv : 0), -1, 4, -1, 0, err, sizeof err) == TESSERA_C_OK,
        "distinct run: %s", err);
  Row *a, *b;
  size_t na = collect(q, 1, minv, &a), nb = brute(dk, dx, NULL, nd, cross ? 0 : mode, minv, &b);
  CHECK(same(a, na, b, nb), "distinct keys mode %d cross %d having %g: %zu rows vs brute force %zu", mode, cross, minv, na,
        nb);
  free(a);
  free(b);
  tessera_c_free(q);
  q = tessera_c_new(1);
  tessera_c_add(q, k, x, v, N);
  tessera_c_set_distinct_keys(q, 1);
  CHECK(tessera_c_run(q, mode, 1, 0, -1, 4, -1, 0, err, sizeof err) == TESSERA_C_ERROR, "distinct keys with values ran");
  tessera_c_free(q);
}

static void test_two(int mode, int cross, int frac, double minc) {
  enum { N = 2500 };
  static int64_t k[N], x[N];
  static double v[N];
  for (int i = 0; i < N; i++) {
    k[i] = (int64_t)(next_u64() % 300);
    x[i] = (int64_t)((next_u64() % 60) * (next_u64() % 60) / 59);
    v[i] = frac ? 0.25 * (double)(1 + next_u64() % 9) - 1.0 : (double)(1 + next_u64() % 5);
  }
  tessera_query_c *q = cross ? tessera_c_new_cross(1) : tessera_c_new(1);
  CHECK(q && tessera_c_add(q, k, x, v, N) == TESSERA_C_OK, "two add");
  if (cross) CHECK(tessera_c_add_y(q, k, x, v, N) == TESSERA_C_OK, "two add_y");
  tessera_c_set_two(q, 1);
  char err[256];
  CHECK(tessera_c_run(q, mode, 1, (uint64_t)(minc > 0 ? minc : 0), -1, 4, -1, 0, err, sizeof err) == TESSERA_C_OK,
        "two run: %s", err);
  Row *bc, *bs;
  const int bm = cross ? 0 : mode;
  size_t nc = brute(k, x, NULL, N, bm, minc, &bc), ns = brute(k, x, v, N, bm, -1e300, &bs);
  size_t m = 0, bad = 0;
  int64_t x0[5], x1[5], cnt[5], hi[5];
  uint64_t lo[5];
  double vd[5];
  for (;;) {
    size_t got = tessera_c_next_batch2(q, x0, x1, cnt, hi, lo, vd, 5);
    if (!got) break;
    for (size_t i = 0; i < got; i++) {
      if ((double)cnt[i] < minc) continue;
      size_t a = 0, b = nc;
      while (a < b) {
        size_t c = (a + b) / 2;
        if (bc[c].x0 < x0[i] || (bc[c].x0 == x0[i] && bc[c].x1 < x1[i])) a = c + 1;
        else b = c;
      }
      size_t sa = 0, sb = ns;
      while (sa < sb) {
        size_t c = (sa + sb) / 2;
        if (bs[c].x0 < x0[i] || (bs[c].x0 == x0[i] && bs[c].x1 < x1[i])) sa = c + 1;
        else sb = c;
      }
      if (a == nc || bc[a].x0 != x0[i] || bc[a].x1 != x1[i] || bc[a].v != (double)cnt[i] || sa == ns ||
          bs[sa].x0 != x0[i] || bs[sa].x1 != x1[i] || fabs(bs[sa].v - vd[i]) > 1e-9 * (1 + fabs(vd[i])) ||
          (!frac && (hi[i] != 0 || (double)lo[i] != bs[sa].v)))
        bad++;
      m++;
    }
  }
  CHECK(tessera_c_general2(q) == frac, "two: general2 %d for frac %d", tessera_c_general2(q), frac);
  CHECK(bad == 0 && m == nc, "two mode %d cross %d frac %d having %g: %zu rows (brute force %zu), %zu wrong", mode, cross,
        frac, minc, m, nc, bad);
  free(bc);
  free(bs);
  tessera_c_free(q);
}

static void test_dict_order(void) {
  enum { N = 3000, NS = 12 };
  const char *pool[NS] = {"a", "B", "apple", "Apple", "b", "banana", "z", "Zed", "zz", "m", "M", "mango"};
  int64_t k[N], x[N];
  tessera_dict_c *d1 = tessera_dict_new(), *d2 = tessera_dict_new();
  int64_t x2[N];
  for (int i = 0; i < N; i++) {
    const char *t = pool[(next_u64() % NS) * (next_u64() % NS) / (NS - 1)];
    k[i] = (int64_t)(next_u64() % 400);
    x[i] = tessera_dict_code(d1, t, strlen(t));
    x2[i] = tessera_dict_code(d2, t, strlen(t));
  }
  const size_t n = tessera_dict_size(d1);
  int64_t rank[NS];
  for (size_t c = 0; c < n; c++) {
    size_t lc, lo;
    const char *sc = tessera_dict_str(d1, (int64_t)c, &lc);
    rank[c] = 0;
    for (size_t o = 0; o < n; o++) {
      const char *so = tessera_dict_str(d1, (int64_t)o, &lo);
      const int m = memcmp(so, sc, lo < lc ? lo : lc);
      rank[c] += m > 0 || (m == 0 && lo > lc);
    }
  }
  int64_t bad_rank[NS];
  memcpy(bad_rank, rank, sizeof rank);
  bad_rank[0] = bad_rank[1];
  CHECK(tessera_dict_set_order(d1, bad_rank, n) == -1, "dict order: a non-permutation accepted");
  CHECK(tessera_dict_set_order(d1, rank, n) == 0, "dict order: set_order failed");
  tessera_query_c *q1 = tessera_c_new(0), *q2 = tessera_c_new(0);
  CHECK(q1 && q2 && tessera_c_add(q1, k, x, NULL, N) == 0 && tessera_c_add(q2, k, x2, NULL, N) == 0, "dict order add");
  tessera_c_set_xdict(q1, d1);
  tessera_c_set_xdict(q2, d2);
  char err[256];
  CHECK(tessera_c_run(q1, 1, 1, 0, -1, 4, -1, 0, err, sizeof err) == 0 && tessera_c_run(q2, 1, 1, 0, -1, 4, -1, 0, err, sizeof err) == 0,
        "dict order run: %s", err);
  int64_t a0, a1, vi;
  double vd;
  int gen;
  long n1 = 0, n2 = 0, sum1 = 0, sum2 = 0, wrong = 0;
  while (tessera_c_next(q1, &a0, &a1, &vi, &vd, &gen)) {
    size_t l0, l1;
    const char *s0 = tessera_c_xstr(q1, a0, &l0), *s1 = tessera_c_xstr(q1, a1, &l1);
    const int m = memcmp(s0, s1, l0 < l1 ? l0 : l1);
    wrong += !(m > 0 || (m == 0 && l0 > l1));
    n1++;
    sum1 += vi;
  }
  while (tessera_c_next(q2, &a0, &a1, &vi, &vd, &gen)) {
    n2++;
    sum2 += vi;
  }
  CHECK(wrong == 0 && n1 == n2 && sum1 == sum2 && n1 > 0, "dict order: %ld wrong orientations, rows %ld vs %ld, sums %ld vs %ld",
        wrong, n1, n2, sum1, sum2);
  tessera_c_free(q1);
  tessera_c_free(q2);
  tessera_dict_free(d1);
  tessera_dict_free(d2);
}

static int polls = 0, stop_at = 0;
static int stop_cb(void *ctx) {
  (void)ctx;
  return ++polls >= stop_at;
}

static void test_cancel(int at) {
  enum { N = 20000 };
  int64_t *k = malloc(sizeof(int64_t) * N), *x = malloc(sizeof(int64_t) * N);
  for (int i = 0; i < N; i++) {
    k[i] = i / 20;
    x[i] = (int64_t)(next_u64() % 3000);
  }
  tessera_query_c *q = tessera_c_new(0);
  tessera_c_add(q, k, x, NULL, N);
  polls = 0;
  stop_at = at;
  tessera_c_set_stop(q, stop_cb, NULL);
  char err[256];
  int rc = tessera_c_run(q, 0, 1, 0, -1, 4, -1, 0, err, sizeof err);
  CHECK(rc == TESSERA_C_CANCELLED, "stop at poll %d: expected TESSERA_C_CANCELLED, got %d (%s)", at, rc, err);
  int64_t a, b, vi;
  double vd;
  int g;
  CHECK(tessera_c_next(q, &a, &b, &vi, &vd, &g) == 0, "rows after a cancelled run");
  tessera_c_free(q);
  q = tessera_c_new(0);
  tessera_c_add(q, k, x, NULL, N);
  CHECK(tessera_c_run(q, 0, 1, 0, -1, 4, -1, 0, err, sizeof err) == TESSERA_C_OK, "rerun: %s", err);
  CHECK(tessera_c_next(q, &a, &b, &vi, &vd, &g) == 1, "rerun rows");
  tessera_c_free(q);
  free(k);
  free(x);
}

static int filter_none(void *ctx, int64_t a, int64_t b) {
  (void)ctx; (void)a; (void)b;
  return 0;
}

static int run_float(tessera_query_c *q, int mode, int64_t topk) {
  char err[256];
  const int rc = tessera_c_run(q, mode, 1, 0, topk, 2, -1, 0, err, sizeof err);
  if (rc != TESSERA_C_OK) {
    fprintf(stderr, "FAIL: float values: run failed: %s\n", err);
    fails++;
  }
  return tessera_c_float_errors(q);
}

static size_t rows_of(tessera_query_c *q, int64_t *a, int64_t *b, double *v, size_t cap) {
  int64_t vi[64];
  double vd[64];
  size_t n = tessera_c_next_batch(q, a, b, vi, vd, cap < 64 ? cap : 64);
  for (size_t i = 0; i < n; i++) v[i] = tessera_c_general(q) ? vd[i] : (double)vi[i];
  return n;
}

static double cell_of(const int64_t *a, const int64_t *b, const double *v, size_t n, int64_t x, int64_t y) {
  for (size_t i = 0; i < n; i++)
    if (a[i] == x && b[i] == y) return v[i];
  return -12345;
}

static void test_float_values(void) {
  int64_t a[64], b[64];
  double v[64];
  const double inf = 1.0 / zero_double;
  {
    int64_t rk[] = {1, 2, 3}, rx[] = {1, 2, 3}, sk[] = {1, 2, 3}, sy[] = {1, 1, 1};
    double rv[] = {5, -1e308, 1}, sv[] = {5, 10, 1};
    tessera_query_c *q = tessera_c_new_cross(1);
    tessera_c_add(q, rk, rx, rv, 3);
    tessera_c_add_y(q, sk, sy, sv, 3);
    tessera_c_set_float_errors(q, 1);
    CHECK(run_float(q, 0, 1) == 1, "float values: the low cell's overflow is not reported");
    tessera_c_free(q);
    q = tessera_c_new_cross(1);
    tessera_c_add(q, rk, rx, rv, 3);
    tessera_c_add_y(q, sk, sy, sv, 3);
    CHECK(run_float(q, 0, 1) == 0, "float values: errors reported without being asked for");
    tessera_c_free(q);
  }
  {
    int64_t rk[] = {1, 2}, rx[] = {1, 1}, sk[] = {1, 2}, sy[] = {1, 2};
    double rv[] = {1e-200, 1}, sv[] = {1e-200, 1};
    for (int drop = 0; drop < 2; drop++) {
      tessera_query_c *q = tessera_c_new_cross(1);
      tessera_c_add(q, rk, rx, rv, 2);
      tessera_c_add_y(q, sk, sy, sv, 2);
      tessera_c_set_float_errors(q, 1);
      if (drop) tessera_c_set_pair_filter(q, filter_none, NULL, 64);
      const int e = run_float(q, 0, -1);
      CHECK(e == (drop ? 0 : 2), "float values: underflow reported as %d with the filter %d", e, drop);
      tessera_c_free(q);
    }
  }
  {
    int64_t rk[] = {1, 2, 3}, rx[] = {1, 1, 2}, sk[] = {1, 2, 3}, sy[] = {1, 1, 1};
    double rv[] = {1.3e154, 1.3e154, inf}, sv[] = {1.3e154, 1.3e154, 1};
    for (int drop = 0; drop < 2; drop++) {
      tessera_query_c *q = tessera_c_new_cross(1);
      tessera_c_add(q, rk, rx, rv, 3);
      tessera_c_add_y(q, sk, sy, sv, 3);
      tessera_c_set_float_errors(q, 1);
      if (drop) tessera_c_set_pair_filter(q, filter_none, NULL, 64);
      const int e = run_float(q, 0, -1);
      CHECK(e == (drop ? 0 : 1), "float values: a partial sum's overflow reported as %d with the filter %d", e, drop);
      tessera_c_free(q);
    }
  }
  {
    int64_t rk[] = {1, 2}, rx[] = {1, 1}, sk[] = {1, 2}, sy[] = {1, 1};
    double rv[] = {2e77, -2e77}, same[] = {2e77, 2e77}, sv[] = {2e77, 2e77};
    for (int accum = 0; accum < 2; accum++) {
      for (int equal = 0; equal < 2; equal++) {
        tessera_query_c *q = tessera_c_new_cross(1);
        tessera_c_add(q, rk, rx, equal ? same : rv, 2);
        tessera_c_add_y(q, sk, sy, sv, 2);
        tessera_c_set_float_errors(q, 1);
        tessera_c_set_float_accum(q, accum);
        const int e = run_float(q, 0, -1);
        CHECK(e == (accum && !equal ? 1 : 0), "float values: accumulating %d, equal products %d, reported %d", accum, equal, e);
        if (e == 0) {
          const size_t n = rows_of(q, a, b, v, 64);
          CHECK(cell_of(a, b, v, n, 1, 1) == (equal ? 2 * (2e77 * 2e77) : 0), "float values: accumulating %d, equal products %d, wrong sum", accum, equal);
        }
        tessera_c_free(q);
      }
    }
  }
  {
    int64_t rk[] = {1, 1, 1, 2, 2}, rx[] = {1, 2, 3, 1, 2};
    double rv[] = {1.5, 2.5, 0.5, 1.5, 2.5};
    tessera_query_c *q = tessera_c_new(1);
    tessera_c_add(q, rk, rx, rv, 5);
    tessera_c_set_float_errors(q, 1);
    tessera_c_set_float_accum(q, 1);
    CHECK(run_float(q, 1, 1) == 0, "float values: an accumulation error on ordinary values");
    CHECK(rows_of(q, a, b, v, 64) == 1, "float values: the top-k did not prune with accumulation on");
    tessera_c_free(q);
  }
  {
    int64_t rk[] = {1, 1, 1, 2, 2}, rx[] = {1, 2, 3, 1, 2};
    double rv[] = {1.5, 2.5, 0.5, 1.5, 2.5};
    tessera_query_c *q = tessera_c_new(1);
    tessera_c_add(q, rk, rx, rv, 5);
    tessera_c_set_float_errors(q, 1);
    CHECK(run_float(q, 1, 1) == 0, "float values: an error on ordinary values");
    CHECK(rows_of(q, a, b, v, 64) == 1, "float values: the top-k did not prune ordinary values");
    tessera_c_free(q);
  }
  {
    int64_t rk[] = {1, 1, 1}, rx[] = {1, 2, 2};
    double rv[] = {inf, 3, -7};
    for (int mode = 0; mode < 4; mode++) {
      tessera_query_c *q = tessera_c_new(1);
      tessera_c_add(q, rk, rx, rv, 3);
      CHECK(run_float(q, mode, -1) == 0, "float values: repeated rows, mode %d", mode);
      const size_t n = rows_of(q, a, b, v, 64);
      const double c = cell_of(a, b, v, n, 1, 2);
      CHECK(c != c, "float values: repeated Infinity in mode %d gives %g, not NaN", mode, c);
      tessera_c_free(q);
    }
    int64_t sk[] = {1, 1}, sy[] = {1, 1};
    double sv[] = {3, -7}, xv[] = {inf};
    tessera_query_c *q = tessera_c_new_cross(1);
    tessera_c_add(q, rk, rx, xv, 1);
    tessera_c_add_y(q, sk, sy, sv, 2);
    run_float(q, 0, -1);
    size_t n = rows_of(q, a, b, v, 64);
    CHECK(n == 1 && v[0] != v[0], "float values: repeated rows of the cross product");
    tessera_c_free(q);
  }
  {
    int64_t rk[] = {1, 2}, rx[] = {1, 1}, sk[] = {1, 2}, sy[] = {1, 1};
    double rv[] = {1e308, 1e154}, sv[] = {-1e308, 1e308};
    tessera_query_c *q = tessera_c_new_cross(1);
    tessera_c_add(q, rk, rx, rv, 2);
    tessera_c_add_y(q, sk, sy, sv, 2);
    run_float(q, 0, -1);
    size_t n = rows_of(q, a, b, v, 64);
    CHECK(n == 1 && v[0] != v[0], "float values: opposite overflowing products give %g", n ? v[0] : 0.0);
    tessera_c_free(q);
  }
  {
    int64_t rk[] = {1, 1, 1, 2, 2}, rx[] = {1, 2, 3, 1, 2}, rv[] = {5, 5, 1, 5, 5};
    for (int reach = 0; reach < 2; reach++) {
      tessera_query_c *q = tessera_c_new(1);
      tessera_c_add_i64(q, rk, rx, rv, 5);
      tessera_c_set_sum_limit(q, reach ? 10 : 1e12);
      run_float(q, 1, 1);
      const size_t n = rows_of(q, a, b, v, 64);
      CHECK(reach ? n == 3 : n == 1, "float values: %zu rows with the sum limit %s", n, reach ? "reached" : "far");
      tessera_c_free(q);
    }
  }
  {
    union { uint64_t u; double d; } under, over;
    under.u = TESSERA_C_ROW_VALUE_UNDERFLOW;
    over.u = TESSERA_C_ROW_VALUE_OVERFLOW;
    int64_t rk[] = {1, 2}, rx[] = {1, 2}, sk[] = {1, 2}, sy[] = {1, 2};
    const double cases[][4] = {{under.d, 1, 1, 1}, {over.d, 1, 1, 1}, {1e308, 1, 10, 1}, {1e-200, 1, 1e-200, 1}, {2, 3, 4, 5}};
    const int want[] = {2, 1, 1, 2, 0};
    for (int c = 0; c < 5; c++) {
      tessera_query_c *q = tessera_c_new_cross(0);
      tessera_c_set_many(q, 1, 0);
      tessera_c_set_float_errors(q, 1);
      tessera_c_add_many(q, 0, rk, rx, cases[c], 2);
      tessera_c_add_many(q, 1, sk, sy, cases[c] + 2, 2);
      const int e = run_float(q, 0, -1);
      CHECK(e == want[c], "float values: several sums, case %d: %d", c, e);
      tessera_c_free(q);
    }
    int64_t alone[] = {9, 2};
    const double marked[] = {under.d, 1}, other[] = {1, 1};
    tessera_query_c *q = tessera_c_new_cross(0);
    tessera_c_set_many(q, 1, 0);
    tessera_c_set_float_errors(q, 1);
    tessera_c_add_many(q, 0, alone, rx, marked, 2);
    tessera_c_add_many(q, 1, sk, sy, other, 2);
    CHECK(run_float(q, 0, -1) == 0, "float values: a marked row that joins nothing was reported");
    tessera_c_free(q);
  }
}

static void test_null_sums(int pair_op, int threads) {
  enum { NR = 3000, NS = 2000, NK = 200, NX = 40, NY = 30, M = 4 };
  static int64_t rk[NR], rx[NR], ri[NR], sk[NS], sy[NS], sj[NS];
  static double rv[NR], sw[NS];
  static uint64_t rn[NR], sn[NS];
  static double rd[NR * M], sd[NS * M];
  static int64_t rdi[NR * M], sdi[NS * M];
  for (int r = 0; r < NR; r++) {
    rk[r] = (int64_t)(next_u64() % NK);
    rx[r] = (int64_t)(next_u64() % NX);
    if (r < 1000 && rx[r] == 7) rx[r] = 8;
    rv[r] = (double)((int)(next_u64() % 9) - 3);
    ri[r] = (int64_t)(next_u64() % 4294967296ull) - 2147483648ll;
    const int vnull = r >= 1000 && next_u64() % 3 == 0, inull = r >= 1000 && next_u64() % 4 == 0;
    rn[r] = (vnull ? 1u | 4u | 8u : 0u) | (inull ? 2u : 0u);
    if (rx[r] == 7) rn[r] |= 1u | 4u | 8u;
  }
  for (int r = 0; r < NS; r++) {
    sk[r] = (int64_t)(next_u64() % NK);
    sy[r] = (int64_t)(next_u64() % NY);
    if (r >= 1500 && sy[r] == 5) sy[r] = 6;
    sw[r] = (double)(1 + (int)(next_u64() % 4));
    sj[r] = (int64_t)(next_u64() % 4294967296ull) - 2147483648ll;
    const int wnull = r < 1500 && next_u64() % 3 == 0, jnull = r < 1500 && next_u64() % 5 == 0;
    sn[r] = (wnull ? 1u | 8u : 0u) | (jnull ? 2u : 0u);
    if (sy[r] == 5) sn[r] |= 2u;
  }
  for (int r = 0; r < NR; r++) {
    rd[r * M + 0] = rn[r] & 1 ? 0 : rv[r];
    rdi[r * M + 1] = rn[r] & 2 ? 0 : ri[r];
    rd[r * M + 2] = rn[r] & 4 ? 0 : rv[r];
    rd[r * M + 3] = 1;
  }
  for (int r = 0; r < NS; r++) {
    sd[r * M + 0] = sn[r] & 1 ? 0 : sw[r];
    sdi[r * M + 1] = sn[r] & 2 ? 0 : sj[r];
    sd[r * M + 2] = 1;
    sd[r * M + 3] = 1;
  }
  static int64_t cnt[NX][NY], vcnt[NX][NY][M];
  static double dsum[NX][NY][M];
  static __int128 isum[NX][NY];
  __int128 pmin = 0, pmax = 0, cmin = 0, cmax = 0;
  int have_p = 0, have_c = 0;
  memset(cnt, 0, sizeof cnt);
  memset(vcnt, 0, sizeof vcnt);
  memset(dsum, 0, sizeof dsum);
  memset(isum, 0, sizeof isum);
  for (int a = 0; a < NR; a++) {
    for (int b = 0; b < NS; b++) {
      if (rk[a] != sk[b]) continue;
      const int64_t xv = rx[a], yv = sy[b];
      const int pass = pair_op == 0 ? 1 : pair_op == 1 ? xv < yv : pair_op == 2 ? xv <= yv : pair_op == 3 ? xv > yv
                       : pair_op == 4 ? xv >= yv : xv != yv;
      if (!pass) continue;
      cnt[xv][yv]++;
      const uint64_t skip = rn[a] | sn[b];
      for (int m = 0; m < M; m++) {
        if (skip >> m & 1) continue;
        vcnt[xv][yv][m]++;
        if (m == 1) {
          const __int128 pr = (__int128)ri[a] * sj[b];
          isum[xv][yv] += pr;
          if (!have_p || pr < pmin) pmin = pr;
          if (!have_p || pr > pmax) pmax = pr;
          have_p = 1;
        } else {
          dsum[xv][yv][m] += rd[a * M + m] * sd[b * M + m];
        }
      }
    }
  }
  int ref_cells = 0;
  for (int x = 0; x < NX; x++) {
    for (int y = 0; y < NY; y++) {
      if (cnt[x][y]) ref_cells++;
      if (cnt[x][y] && vcnt[x][y][1]) {
        if (!have_c || isum[x][y] < cmin) cmin = isum[x][y];
        if (!have_c || isum[x][y] > cmax) cmax = isum[x][y];
        have_c = 1;
      }
    }
  }
  tessera_query_c *q = tessera_c_new_cross(0);
  tessera_c_set_many(q, M, pair_op);
  tessera_c_set_many_int(q, 1, 1);
  CHECK(tessera_c_add_many(q, 0, rk, rx, rd, 1) == -1, "null sums: tessera_c_add_many took an integer sum");
  CHECK(tessera_c_add_many2(q, 0, rk, rx, rd, rdi, NULL, 1000) == 0, "null sums: add without marks");
  CHECK(tessera_c_add_many2(q, 0, rk + 1000, rx + 1000, rd + 1000 * M, rdi + 1000 * M, rn + 1000, NR - 1000) == 0,
        "null sums: add with marks");
  CHECK(tessera_c_add_many2(q, 1, sk, sy, sd, sdi, sn, 1500) == 0, "null sums: second input with marks");
  CHECK(tessera_c_add_many2(q, 1, sk + 1500, sy + 1500, sd + 1500 * M, sdi + 1500 * M, NULL, NS - 1500) == 0,
        "null sums: second input without marks");
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) == TESSERA_C_OK, "null sums: run: %s", err);
  int64_t x0[64], x1[64], count[64], isums[64 * M * 2];
  double sums[64 * M];
  uint64_t nulls[64];
  int got = 0, nulled[M] = {0, 0, 0, 0};
  size_t n;
  while ((n = tessera_c_next_many2(q, x0, x1, count, sums, isums, nulls, 64)) > 0) {
    for (size_t r = 0; r < n; r++) {
      const int64_t x = x0[r], y = x1[r];
      CHECK(x >= 0 && x < NX && y >= 0 && y < NY && cnt[x][y] == count[r], "null sums: cell (%lld, %lld) count %lld",
            (long long)x, (long long)y, (long long)count[r]);
      for (int m = 0; m < M; m++) {
        const int is_null = (int)(nulls[r] >> m & 1);
        CHECK(is_null == (vcnt[x][y][m] == 0), "null sums op %d: cell (%lld, %lld) sum %d NULL %d, valid pairs %lld",
              pair_op, (long long)x, (long long)y, m, is_null, (long long)vcnt[x][y][m]);
        nulled[m] += is_null;
        if (is_null) continue;
        if (m == 1) {
          const __int128 v = (__int128)(((unsigned __int128)(uint64_t)isums[2 * (r * M + 1) + 1] << 64) |
                                        (uint64_t)isums[2 * (r * M + 1)]);
          CHECK(v == isum[x][y], "null sums: cell (%lld, %lld) integer sum", (long long)x, (long long)y);
        } else {
          CHECK(sums[r * M + m] == dsum[x][y][m], "null sums: cell (%lld, %lld) sum %d = %g, want %g", (long long)x,
                (long long)y, m, sums[r * M + m], dsum[x][y][m]);
        }
      }
      CHECK(sums[r * M + 3] == (double)vcnt[x][y][0], "null sums: divisor of cell (%lld, %lld)", (long long)x,
            (long long)y);
      got++;
    }
  }
  CHECK(got == ref_cells, "null sums op %d: %d cells, want %d", pair_op, got, ref_cells);
  CHECK(pair_op != 0 || (nulled[0] > 0 && nulled[1] > 0 && nulled[2] > 0), "null sums: no NULL cell to check");
  const int want = (have_p && (pmin < INT64_MIN || pmax > INT64_MAX) ? 1 : 0) |
                   (have_c && (cmin < INT64_MIN || cmax > INT64_MAX) ? 2 : 0);
  CHECK(tessera_c_many_overflow(q, 1, 64, 64) == want, "null sums: overflow flags %d, want %d",
        tessera_c_many_overflow(q, 1, 64, 64), want);
  CHECK(pair_op != 0 || want == 2, "null sums: the integer sums do not leave 64 bits");
  tessera_c_free(q);
}

static int nan_lt(double a, double b) { return isnan(b) ? !isnan(a) : a < b; }
static int same_double(double a, double b) { return (isnan(a) && isnan(b)) || a == b; }
static void test_minmax(int pair_op, int threads) {
  enum { NR = 3000, NS = 2000, NK = 200, NX = 40, NY = 30, M = 5 };
  static int64_t rk[NR], rx[NR], ri[NR], sk[NS], sy[NS], sj[NS];
  static double rv[NR], sw[NS];
  static uint64_t rn[NR], sn[NS];
  static double rd[NR * M], sd[NS * M];
  static int64_t rdi[NR * M], sdi[NS * M];
  memset(rd, 0, sizeof rd);
  memset(sd, 0, sizeof sd);
  memset(rdi, 0, sizeof rdi);
  memset(sdi, 0, sizeof sdi);
  for (int r = 0; r < NR; r++) {
    rk[r] = (int64_t)(next_u64() % NK);
    rx[r] = (int64_t)(next_u64() % NX);
    if (r < 1000 && rx[r] == 7) rx[r] = 8;
    rv[r] = next_u64() % 50 == 0 ? NAN : (double)((int)(next_u64() % 9) - 3);
    ri[r] = (int64_t)(next_u64() % 4294967296ull) - 2147483648ll;
    const int vnull = r >= 1000 && next_u64() % 4 == 0, inull = r >= 1000 && next_u64() % 5 == 0;
    rn[r] = (vnull ? 1u | 4u | 8u : 0u) | (inull ? 2u : 0u);
    if (rx[r] == 7) rn[r] |= 1u | 4u | 8u;
    rd[r * M + 0] = rd[r * M + 2] = rd[r * M + 3] = rn[r] & 1 ? 0 : rv[r];
    rdi[r * M + 1] = rn[r] & 2 ? 0 : ri[r];
    rdi[r * M + 4] = 1;
  }
  for (int r = 0; r < NS; r++) {
    sk[r] = (int64_t)(next_u64() % NK);
    sy[r] = (int64_t)(next_u64() % NY);
    sw[r] = (double)(1 + (int)(next_u64() % 4));
    sj[r] = (int64_t)(next_u64() % 4294967296ull) - 2147483648ll;
    const int wnull = r < 1500 && next_u64() % 3 == 0, jnull = r < 1500 && next_u64() % 5 == 0;
    sn[r] = (wnull ? 1u | 4u : 0u) | (jnull ? 16u : 0u);
    if (sy[r] == 5) sn[r] |= 16u;
    sd[r * M + 0] = sd[r * M + 2] = sn[r] & 1 ? 0 : sw[r];
    sdi[r * M + 1] = 1;
    sd[r * M + 3] = 1;
    sdi[r * M + 4] = sn[r] & 16 ? 0 : sj[r];
  }
  static int64_t cnt[NX][NY], vcnt[NX][NY][M];
  static double dref[NX][NY][M];
  static __int128 iref[NX][NY][M];
  memset(cnt, 0, sizeof cnt);
  memset(vcnt, 0, sizeof vcnt);
  memset(dref, 0, sizeof dref);
  memset(iref, 0, sizeof iref);
  for (int a = 0; a < NR; a++) {
    for (int b = 0; b < NS; b++) {
      if (rk[a] != sk[b]) continue;
      const int64_t xv = rx[a], yv = sy[b];
      const int pass = pair_op == 0 ? 1 : pair_op == 1 ? xv < yv : pair_op == 2 ? xv <= yv : pair_op == 3 ? xv > yv
                       : pair_op == 4 ? xv >= yv : xv != yv;
      if (!pass) continue;
      cnt[xv][yv]++;
      const uint64_t skip = rn[a] | sn[b];
      for (int m = 0; m < M; m++) {
        if (skip >> m & 1) continue;
        const int first = vcnt[xv][yv][m]++ == 0;
        double *d = &dref[xv][yv][m];
        __int128 *i = &iref[xv][yv][m];
        if (m == 0) {
          const double p = rv[a] * sw[b];
          if (first || nan_lt(p, *d)) *d = p;
        } else if (m == 1) {
          if (first || ri[a] > *i) *i = ri[a];
        } else if (m == 2) {
          *d += rv[a] * sw[b];
        } else if (m == 3) {
          if (first || nan_lt(*d, rv[a])) *d = rv[a];
        } else {
          if (first || sj[b] < *i) *i = sj[b];
        }
      }
    }
  }
  int ref_cells = 0;
  for (int x = 0; x < NX; x++) {
    for (int y = 0; y < NY; y++) {
      if (cnt[x][y]) ref_cells++;
    }
  }
  tessera_query_c *q = tessera_c_new_cross(0);
  tessera_c_set_many(q, M, pair_op);
  tessera_c_set_many_int(q, 1, 1);
  tessera_c_set_many_int(q, 4, 1);
  tessera_c_set_many_op(q, 0, 1);
  tessera_c_set_many_op(q, 1, 2);
  tessera_c_set_many_op(q, 3, 2);
  tessera_c_set_many_op(q, 4, 1);
  tessera_c_set_many_op(q, 2, 7);
  CHECK(tessera_c_add_many2(q, 0, rk, rx, rd, rdi, NULL, 1000) == 0, "minmax: add without marks");
  CHECK(tessera_c_add_many2(q, 0, rk + 1000, rx + 1000, rd + 1000 * M, rdi + 1000 * M, rn + 1000, NR - 1000) == 0,
        "minmax: add with marks");
  CHECK(tessera_c_add_many2(q, 1, sk, sy, sd, sdi, sn, 1500) == 0, "minmax: second input with marks");
  CHECK(tessera_c_add_many2(q, 1, sk + 1500, sy + 1500, sd + 1500 * M, sdi + 1500 * M, sn + 1500, NS - 1500) == 0,
        "minmax: second input, second batch");
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) == TESSERA_C_OK, "minmax: run: %s", err);
  int64_t x0[64], x1[64], count[64], isums[64 * M * 2];
  double sums[64 * M];
  uint64_t nulls[64];
  int got = 0, nulled[M] = {0, 0, 0, 0, 0}, nans = 0;
  size_t n;
  while ((n = tessera_c_next_many2(q, x0, x1, count, sums, isums, nulls, 64)) > 0) {
    for (size_t r = 0; r < n; r++) {
      const int64_t x = x0[r], y = x1[r];
      CHECK(x >= 0 && x < NX && y >= 0 && y < NY && cnt[x][y] == count[r], "minmax: cell (%lld, %lld) count %lld",
            (long long)x, (long long)y, (long long)count[r]);
      for (int m = 0; m < M; m++) {
        const int is_null = (int)(nulls[r] >> m & 1);
        CHECK(is_null == (vcnt[x][y][m] == 0), "minmax op %d: cell (%lld, %lld) value %d NULL %d, valid pairs %lld",
              pair_op, (long long)x, (long long)y, m, is_null, (long long)vcnt[x][y][m]);
        nulled[m] += is_null;
        if (is_null) continue;
        if (m == 1 || m == 4) {
          const __int128 v = (__int128)(((unsigned __int128)(uint64_t)isums[2 * (r * M + m) + 1] << 64) |
                                        (uint64_t)isums[2 * (r * M + m)]);
          CHECK(v == iref[x][y][m], "minmax op %d: cell (%lld, %lld) integer value %d = %lld, want %lld", pair_op,
                (long long)x, (long long)y, m, (long long)v, (long long)iref[x][y][m]);
        } else {
          CHECK(same_double(sums[r * M + m], dref[x][y][m]), "minmax op %d: cell (%lld, %lld) value %d = %g, want %g",
                pair_op, (long long)x, (long long)y, m, sums[r * M + m], dref[x][y][m]);
          nans += m == 3 && isnan(sums[r * M + m]);
        }
      }
      got++;
    }
  }
  CHECK(got == ref_cells, "minmax op %d: %d cells, want %d", pair_op, got, ref_cells);
  CHECK(pair_op != 0 || (nulled[0] > 0 && nulled[3] > 0 && nulled[4] > 0), "minmax: no NULL cell to check");
  CHECK(pair_op != 0 || nans > 0, "minmax: no NaN maximum to check");
  CHECK(tessera_c_many_overflow(q, 1, 64, 64) == 0 && tessera_c_many_overflow(q, 4, 64, 64) == 0,
        "minmax: overflow flags of values within 32 bits");
  tessera_c_free(q);
}

#define RCHECK(c, ...)                                  \
  do {                                                  \
    if (!(c)) {                                         \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      fprintf(stderr, __VA_ARGS__);                     \
      fprintf(stderr, "\n");                           \
      fails++;                                          \
      return -2;                                        \
    }                                                   \
  } while (0)

static int row_errors_run(int threads, int outer, int row_op, int pair_op, int on, int nsums, const uint64_t *xmark,
                          const uint64_t *ymark, int null_key_mark, int64_t *pairs) {
  enum { NA = 6, NB = 5 };
  const int64_t ak[NA] = {1, 1, 2, 3, 9, 9}, ax[NA] = {0, 1, 2, 3, 4, 5}, af[NA] = {5, 1, 1, 9, 1, 1};
  const int64_t bk[NB] = {1, 2, 3, 3, 8}, by[NB] = {10, 11, 1, 12, 13}, bf[NB] = {2, 3, 4, 4, 1};
  double av[NA * 64], bv[NB * 64];
  int64_t ai[NA * 64], bi[NB * 64];
  for (int i = 0; i < NA * 64; i++) av[i] = 1, ai[i] = 1;
  for (int i = 0; i < NB * 64; i++) bv[i] = 2, bi[i] = 2;
  tessera_query_c *q = tessera_c_new_cross(0);
  tessera_c_set_many(q, (size_t)nsums, pair_op);
  tessera_c_set_many_int(q, 0, 1);
  if (row_op) tessera_c_set_many_row_filter(q, 1);
  if (outer) tessera_c_set_many_outer(q, -1, 0);
  if (on) tessera_c_set_many_row_errors(q, 1);
  RCHECK(tessera_c_add_many2(q, 0, ak, ax, av, ai, xmark, NA) == 0, "row errors: add");
  if (row_op) RCHECK(tessera_c_add_many_filter(q, 0, af, NA) == 0, "row errors: filter");
  if (outer) {
    const int64_t nx = 6, nf = 0;
    const uint64_t nm = null_key_mark ? TESSERA_C_ROW_ERROR_MARK : 0;
    RCHECK(tessera_c_add_many_null_key(q, &nx, av, ai, &nm, 1) == 0, "row errors: NULL key");
    if (row_op) RCHECK(tessera_c_add_many_filter(q, 0, &nf, 1) == 0, "row errors: NULL key filter");
  }
  RCHECK(tessera_c_add_many2(q, 1, bk, by, bv, bi, ymark, NB) == 0, "row errors: second input");
  if (row_op) RCHECK(tessera_c_add_many_filter(q, 1, bf, NB) == 0, "row errors: second filter");
  char err[256];
  const int rc = tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err);
  int fe = -1;
  if (rc == TESSERA_C_OK) {
    int64_t x0[64], x1[64], count[64], isums[64 * 64 * 2];
    double sums[64 * 64];
    uint64_t nulls[64];
    size_t n;
    *pairs = 0;
    while ((n = tessera_c_next_many2(q, x0, x1, count, sums, isums, nulls, 64)) > 0) {
      for (size_t r = 0; r < n; r++) *pairs += count[r];
    }
    fe = tessera_c_float_errors(q);
  }
  tessera_c_free(q);
  return fe;
}

static void test_row_errors(int threads) {
  const uint64_t E = TESSERA_C_ROW_ERROR_MARK;
  uint64_t xm[6] = {0}, ym[5] = {0};
  int64_t pairs = 0;
  CHECK(row_errors_run(threads, 0, 0, 0, 1, 1, xm, ym, 0, &pairs) == 0 && pairs == 5, "row errors: none (%lld)",
        (long long)pairs);
  xm[4] = E;
  CHECK(row_errors_run(threads, 0, 0, 0, 1, 1, xm, ym, 0, &pairs) == 0 && pairs == 5, "row errors: unjoined row");
  ym[4] = E;
  CHECK(row_errors_run(threads, 0, 0, 0, 1, 1, xm, ym, 0, &pairs) == 0, "row errors: unjoined rows of both inputs");
  xm[2] = E;
  CHECK(row_errors_run(threads, 0, 0, 0, 1, 1, xm, ym, 0, &pairs) == 4, "row errors: joined row of the first input");
  CHECK(row_errors_run(threads, 0, 0, 0, 0, 1, xm, ym, 0, &pairs) == 0 && pairs == 5, "row errors: off ignores the mark");
  CHECK(row_errors_run(threads, 0, 0, 0, 1, 63, xm, ym, 0, &pairs) == 4, "row errors: 63 sums");
  CHECK(row_errors_run(threads, 0, 0, 0, 1, 64, xm, ym, 0, &pairs) == -1, "row errors: 64 sums must fail");
  xm[2] = 0;
  ym[1] = E;
  CHECK(row_errors_run(threads, 0, 0, 0, 1, 1, xm, ym, 0, &pairs) == 4, "row errors: joined row of the second input");
  ym[1] = 0;
  CHECK(row_errors_run(threads, 0, 1, 0, 1, 1, xm, ym, 0, &pairs) == 0 && pairs == 2, "row errors: row filter (%lld)",
        (long long)pairs);
  xm[0] = xm[3] = E;
  CHECK(row_errors_run(threads, 0, 1, 0, 1, 1, xm, ym, 0, &pairs) == 0, "row errors: marked rows the filter drops");
  ym[2] = E;
  CHECK(row_errors_run(threads, 0, 1, 0, 1, 1, xm, ym, 0, &pairs) == 0, "row errors: marked partners the filter drops");
  xm[1] = E;
  CHECK(row_errors_run(threads, 0, 1, 0, 1, 1, xm, ym, 0, &pairs) == 4, "row errors: marked row through the filter");
  xm[0] = xm[1] = xm[3] = 0;
  ym[2] = 0;
  ym[2] = E;
  CHECK(row_errors_run(threads, 0, 0, 1, 1, 1, xm, ym, 0, &pairs) == 0 && pairs == 4, "row errors: pair op drops it");
  ym[2] = 0;
  ym[3] = E;
  CHECK(row_errors_run(threads, 0, 0, 1, 1, 1, xm, ym, 0, &pairs) == 4, "row errors: pair op keeps it");
  ym[3] = 0;
  CHECK(row_errors_run(threads, 1, 0, 0, 1, 1, xm, ym, 0, &pairs) == 4, "row errors: outer row of a marked row");
  xm[4] = 0;
  CHECK(row_errors_run(threads, 1, 0, 0, 1, 1, xm, ym, 0, &pairs) == 0 && pairs == 8, "row errors: outer, no mark (%lld)",
        (long long)pairs);
  CHECK(row_errors_run(threads, 1, 0, 0, 1, 1, xm, ym, 1, &pairs) == 4, "row errors: outer, marked NULL key");
  xm[0] = E;
  CHECK(row_errors_run(threads, 1, 1, 0, 1, 1, xm, ym, 0, &pairs) == 4, "row errors: outer row after the filter");
  xm[0] = 0;
  ym[2] = ym[3] = E;
  CHECK(row_errors_run(threads, 1, 1, 0, 1, 1, xm, ym, 0, &pairs) == 0, "row errors: outer, partners the filter drops");
}

static void test_outer(int kind, int threads, int vals) {
  enum { NR = 4000, NS = 1500, NK = 300, NX = 30, NY = 20, M = 4 };
  static int64_t rk[NR], rx[NR], ri[NR], sk[NS], sy[NS], si[NS], sj[NS];
  static double rv[NR], sw[NS];
  static uint64_t rn[NR], sn[NS];
  static double rd[NR * M], sd[NS * M];
  static int64_t rdi[NR * M], sdi[NS * M];
  enum { NKN = 300 };
  const int64_t mult = kind == 2 || kind == 3 ? 1000000007ll : 1;
  const int64_t group = kind == 0 ? -7 : kind == 1 ? 5 : kind == 2 ? 3 * mult : kind == 3 ? 12345 : 0;
  const int outer_at = kind == 1 ? 5 : kind == 2 ? 3 : NY;
  const int ns = kind == 4 ? 0 : NS;
  memset(rd, 0, sizeof rd);
  memset(sd, 0, sizeof sd);
  memset(rdi, 0, sizeof rdi);
  memset(sdi, 0, sizeof sdi);
  for (int r = 0; r < NR; r++) {
    rk[r] = (int64_t)(next_u64() % (NK + NK / 2));
    if (r % 97 == 0) rk[r] = 1000000000000ll + r;
    rx[r] = (int64_t)(next_u64() % NX);
    rv[r] = (double)((int)(next_u64() % 9) - 3);
    ri[r] = (int64_t)(next_u64() % 2001) - 1000;
    rn[r] = r >= 2000 && next_u64() % 6 == 0 ? 2u : 0u;
    rd[r * M + 0] = rd[r * M + 3] = rv[r];
    rdi[r * M + 1] = rn[r] & 2 ? 0 : ri[r];
    rdi[r * M + 2] = 1;
  }
  for (int r = 0; r < NS; r++) {
    sk[r] = (int64_t)(next_u64() % NK);
    if (sk[r] % 5 == 0) sk[r]++;
    si[r] = (int64_t)(next_u64() % NY);
    sy[r] = si[r] * mult;
    sw[r] = (double)(1 + (int)(next_u64() % 4));
    sj[r] = (int64_t)(next_u64() % 100001) - 50000;
    sn[r] = next_u64() % 7 == 0 ? 4u : 0u;
    sd[r * M + 0] = sw[r];
    sdi[r * M + 1] = 1;
    sdi[r * M + 2] = sn[r] & 4 ? 0 : sj[r];
    sd[r * M + 3] = 1;
  }
  static int64_t cnt[NX][NY + 1], vcnt[NX][NY + 1][M];
  static double dref[NX][NY + 1][M];
  static __int128 iref[NX][NY + 1][M];
  memset(cnt, 0, sizeof cnt);
  memset(vcnt, 0, sizeof vcnt);
  memset(dref, 0, sizeof dref);
  memset(iref, 0, sizeof iref);
  int unmatched = 0;
  for (int a = 0; a < NR; a++) {
    int joined = 0;
    for (int b = 0; b <= ns; b++) {
      const int pad = b == ns;
      if (pad ? joined : a >= NR - NKN || rk[a] != sk[b]) continue;
      joined = 1;
      unmatched += pad;
      const int64_t xv = rx[a], yv = pad ? outer_at : si[b];
      cnt[xv][yv]++;
      const uint64_t skip = rn[a] | (pad ? (vals ? 0u : 1u | 4u) : sn[b]);
      for (int m = 0; m < M; m++) {
        if (skip >> m & 1) continue;
        const int first = vcnt[xv][yv][m]++ == 0;
        double *d = &dref[xv][yv][m];
        __int128 *i = &iref[xv][yv][m];
        if (m == 0) {
          *d += rv[a] * (pad ? 0.5 : sw[b]);
        } else if (m == 1) {
          *i += ri[a];
        } else if (m == 2) {
          const int64_t j = pad ? -60000 : sj[b];
          if (first || j < *i) *i = j;
        } else {
          if (first || *d < rv[a]) *d = rv[a];
        }
      }
    }
  }
  int ref_cells = 0, outer_cells = 0;
  for (int x = 0; x < NX; x++) {
    for (int y = 0; y <= NY; y++) {
      if (cnt[x][y]) ref_cells++;
      if (cnt[x][y] && y == outer_at) outer_cells++;
    }
  }
  CHECK(unmatched > 0 && outer_cells > 0, "outer %d: no unmatched row to check", kind);
  tessera_query_c *q = tessera_c_new_cross(0);
  tessera_c_set_many(q, M, 0);
  tessera_c_set_many_int(q, 1, 1);
  tessera_c_set_many_int(q, 2, 1);
  tessera_c_set_many_op(q, 2, 1);
  tessera_c_set_many_op(q, 3, 2);
  tessera_c_set_many_outer(q, group, vals ? 0u : 1u | 4u);
  if (vals) {
    const double ov[M] = {0.5, 1, 1, 1};
    const int64_t oiv[M] = {1, 1, -60000, 1};
    tessera_c_set_many_outer_values(q, ov, oiv);
  }
  CHECK(tessera_c_add_many2(q, 0, rk, rx, rd, rdi, NULL, 2000) == 0, "outer: add without marks");
  CHECK(tessera_c_add_many2(q, 0, rk + 2000, rx + 2000, rd + 2000 * M, rdi + 2000 * M, rn + 2000, 1000) == 0,
        "outer: add with marks");
  const int at = NR - NKN, half = kind == 3 ? NKN : NKN / 2;
  CHECK(tessera_c_add_many_null_key(q, rx + at, rd + at * M, rdi + at * M, rn + at, half) == 0, "outer: NULL keys");
  CHECK(tessera_c_add_many2(q, 0, rk + 3000, rx + 3000, rd + 3000 * M, rdi + 3000 * M, rn + 3000, at - 3000) == 0,
        "outer: add after the NULL keys");
  if (half < NKN) {
    CHECK(tessera_c_add_many_null_key(q, rx + at + half, rd + (at + half) * M, rdi + (at + half) * M, rn + at + half,
                                      NKN - half) == 0,
          "outer: NULL keys, second batch");
  }
  if (ns) CHECK(tessera_c_add_many2(q, 1, sk, sy, sd, sdi, sn, NS) == 0, "outer: second input");
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) == TESSERA_C_OK, "outer %d: run: %s", kind, err);
  int64_t x0[64], x1[64], count[64], isums[64 * M * 2];
  double sums[64 * M];
  uint64_t nulls[64];
  int got = 0, got_outer = 0;
  size_t n;
  while ((n = tessera_c_next_many2(q, x0, x1, count, sums, isums, nulls, 64)) > 0) {
    for (size_t r = 0; r < n; r++) {
      const int64_t x = x0[r], y = x1[r] == group ? outer_at : x1[r] / mult;
      const int in_range = x >= 0 && x < NX && y >= 0 && y <= NY && (x1[r] == group || x1[r] == y * mult);
      CHECK(in_range && cnt[x][y] == count[r], "outer %d: cell (%lld, %lld) count %lld", kind, (long long)x0[r],
            (long long)x1[r], (long long)count[r]);
      if (!in_range) continue;
      got_outer += y == outer_at;
      for (int m = 0; m < M; m++) {
        const int is_null = (int)(nulls[r] >> m & 1);
        CHECK(is_null == (vcnt[x][y][m] == 0), "outer %d: cell (%lld, %lld) value %d NULL %d, valid pairs %lld", kind,
              (long long)x0[r], (long long)x1[r], m, is_null, (long long)vcnt[x][y][m]);
        if (is_null) continue;
        if (m == 1 || m == 2) {
          const __int128 v = (__int128)(((unsigned __int128)(uint64_t)isums[2 * (r * M + m) + 1] << 64) |
                                        (uint64_t)isums[2 * (r * M + m)]);
          CHECK(v == iref[x][y][m], "outer %d: cell (%lld, %lld) integer value %d = %lld, want %lld", kind,
                (long long)x0[r], (long long)x1[r], m, (long long)v, (long long)iref[x][y][m]);
        } else {
          CHECK(sums[r * M + m] == dref[x][y][m], "outer %d: cell (%lld, %lld) value %d = %g, want %g", kind,
                (long long)x0[r], (long long)x1[r], m, sums[r * M + m], dref[x][y][m]);
        }
      }
      got++;
    }
  }
  CHECK(got == ref_cells && got_outer == outer_cells, "outer %d: %d cells (%d of the outer group), want %d (%d)", kind,
        got, got_outer, ref_cells, outer_cells);
  tessera_c_free(q);
  if (kind == 0 && !vals) {
    q = tessera_c_new_cross(0);
    tessera_c_set_many(q, M, 1);
    tessera_c_set_many_int(q, 1, 1);
    tessera_c_set_many_int(q, 2, 1);
    tessera_c_set_many_outer(q, group, 1u | 4u);
    tessera_c_add_many2(q, 0, rk, rx, rd, rdi, NULL, 100);
    tessera_c_add_many2(q, 1, sk, sy, sd, sdi, sn, 100);
    CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) != TESSERA_C_OK,
          "outer: a run with a pair filter must fail");
    tessera_c_free(q);
  }
}

static void test_null_float_errors(void) {
  union { uint64_t u; double d; } over;
  over.u = TESSERA_C_ROW_VALUE_OVERFLOW;
  int64_t rk[] = {1, 2}, rx[] = {1, 2}, sk[] = {1, 2}, sy[] = {1, 2};
  for (int c = 0; c < 5; c++) {
    const double rv[] = {c < 3 ? over.d : 1e200, 1}, sv[] = {c < 3 ? 1 : 1e200, 1};
    const uint64_t rnull[] = {c == 1 ? 1u : 0u, 0}, snull[] = {c == 2 || c == 4 ? 1u : 0u, 0};
    const int want = c == 4 ? 0 : 1;
    tessera_query_c *q = tessera_c_new_cross(0);
    tessera_c_set_many(q, 1, 0);
    tessera_c_set_float_errors(q, 1);
    tessera_c_add_many2(q, 0, rk, rx, rv, NULL, rnull, 2);
    tessera_c_add_many2(q, 1, sk, sy, sv, NULL, snull, 2);
    char err[256];
    CHECK(tessera_c_run(q, 0, 1, 0, -1, 2, -1, 0, err, sizeof err) == TESSERA_C_OK, "null float errors: %s", err);
    CHECK(tessera_c_float_errors(q) == want, "null float errors: case %d reported %d", c, tessera_c_float_errors(q));
    int64_t x0[4], x1[4], count[4];
    double sums[4];
    uint64_t nulls[4];
    size_t n = tessera_c_next_many2(q, x0, x1, count, sums, NULL, nulls, 4);
    int nulled = 0;
    for (size_t r = 0; r < n; r++) nulled += x0[r] == 1 && nulls[r] == 1;
    CHECK(n == 2 && nulled == (c == 1 || c == 2 || c == 4 ? 1 : 0), "null float errors: case %d: %zu rows, %d NULL", c, n,
          nulled);
    tessera_c_free(q);
  }
}

static void test_many_accum(int threads) {
  int64_t rk[] = {1, 1, 2}, rx[] = {1, 1, 2}, sk[] = {1, 2}, sy[] = {1, 1};
  const double rv[] = {1e200, -1e200, 1e200}, sv[] = {1, 1};
  for (int c = 0; c < 4; c++) {
    tessera_query_c *q = tessera_c_new_cross(0);
    tessera_c_set_many(q, 1, 0);
    if (c != 2) tessera_c_set_float_errors(q, 1);
    if (c != 1) tessera_c_set_many_accum(q, 0, 1);
    if (c == 3) tessera_c_set_many_op(q, 0, 2);
    tessera_c_add_many2(q, 0, rk, rx, rv, NULL, NULL, 3);
    tessera_c_add_many2(q, 1, sk, sy, sv, NULL, NULL, 2);
    char err[256];
    const int rc = tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err);
    if (c == 3) {
      CHECK(rc != TESSERA_C_OK, "many accum: a maximum must fail");
    } else {
      CHECK(rc == TESSERA_C_OK, "many accum: case %d: %s", c, err);
      CHECK(tessera_c_float_errors(q) == (c == 0 ? 1 : 0), "many accum: case %d reported %d", c, tessera_c_float_errors(q));
      int64_t x0[4], x1[4], count[4];
      double sums[4];
      const size_t n = tessera_c_next_many(q, x0, x1, count, sums, 4);
      int good = n == 2;
      for (size_t r = 0; r < n && good; r++) good = x0[r] == 1 ? count[r] == 2 && sums[r] == 0 : count[r] == 1 && sums[r] == 1e200;
      CHECK(good, "many accum: case %d: cells", c);
    }
    tessera_c_free(q);
  }
}

static void test_many_edges(void) {
  enum { M = 64, M2 = 65 };
  {
    int64_t rk[] = {1, 1, 1}, rx[] = {1, 1, 2}, sk[] = {1}, sy[] = {1};
    static double rv[3 * M], sv[M];
    for (int i = 0; i < 3 * M; i++) rv[i] = 1;
    for (int i = 0; i < M; i++) sv[i] = 2;
    const uint64_t rn[] = {1ull << 63, 0, 1ull << 63}, sn[] = {0};
    tessera_query_c *q = tessera_c_new_cross(0);
    tessera_c_set_many(q, M, 0);
    CHECK(tessera_c_add_many2(q, 0, rk, rx, rv, NULL, rn, 3) == 0 && tessera_c_add_many2(q, 1, sk, sy, sv, NULL, sn, 1) == 0,
          "many edges: add with 64 sums");
    char err[256];
    CHECK(tessera_c_run(q, 0, 1, 0, -1, 2, -1, 0, err, sizeof err) == TESSERA_C_OK, "many edges: 64 sums: %s", err);
    int64_t x0[4], x1[4], c[4];
    static double sums[4 * M];
    uint64_t nl[4];
    const size_t n = tessera_c_next_many2(q, x0, x1, c, sums, NULL, nl, 4);
    int good = n == 2;
    for (size_t r = 0; r < n && good; r++) {
      const int one = x0[r] == 1;
      good = c[r] == (one ? 2 : 1) && sums[r * M] == (one ? 4 : 2) && sums[r * M + 63] == (one ? 2 : 0) &&
             nl[r] == (one ? 0 : 1ull << 63);
    }
    CHECK(good, "many edges: NULL marks on sum 63");
    tessera_c_free(q);
  }
  {
    int64_t rk[] = {1}, rx[] = {1}, sk[] = {1}, sy[] = {1};
    static double rv[M2], sv[M2];
    for (int i = 0; i < M2; i++) rv[i] = i, sv[i] = 1;
    tessera_query_c *q = tessera_c_new_cross(0);
    tessera_c_set_many(q, M2, 0);
    tessera_c_add_many(q, 0, rk, rx, rv, 1);
    tessera_c_add_many(q, 1, sk, sy, sv, 1);
    char err[256];
    CHECK(tessera_c_run(q, 0, 1, 0, -1, 1, -1, 0, err, sizeof err) == TESSERA_C_OK, "many edges: 65 sums: %s", err);
    int64_t x0[2], x1[2], c[2];
    static double sums[2 * M2];
    const size_t n = tessera_c_next_many(q, x0, x1, c, sums, 2);
    CHECK(n == 1 && sums[64] == 64, "many edges: 65 sums without marks");
    tessera_c_free(q);
  }
  {
    int64_t rk[] = {1, 1}, rx[] = {1, 2}, sk[] = {1}, sy[] = {1};
    const double rv[] = {3, 4};
    const int64_t sv[] = {5};
    tessera_query_c *q = tessera_c_new_cross(0);
    tessera_c_set_many(q, 1, 0);
    CHECK(tessera_c_add_many2(q, 0, rk, rx, rv, NULL, NULL, 2) == 0, "many edges: first batch");
    tessera_c_set_many_int(q, 0, 1);
    CHECK(tessera_c_add_many2(q, 1, sk, sy, NULL, sv, NULL, 1) == -1, "many edges: set_many_int after rows took effect");
    char err[256];
    CHECK(tessera_c_run(q, 0, 1, 0, -1, 1, -1, 0, err, sizeof err) == TESSERA_C_OK, "many edges: run after a refused batch: %s",
          err);
    tessera_c_free(q);
  }
  {
    int64_t k[1] = {0}, x[1] = {0};
    tessera_query_c *q = tessera_c_new_cross(0);
    tessera_c_set_many(q, 2, 0);
    CHECK(tessera_c_add_many(q, 0, k, x, NULL, 0) == 0, "many edges: an empty batch without values");
    tessera_c_free(q);
  }
}

static void test_row_filter(int op, int op2, int outer, int threads) {
  enum { NR = 3000, NS = 1200, NK = 200, NX = 25, NY = 16, M = 3, NKN = 150 };
  static int64_t rk[NR], rx[NR], ri[NR], rf[NR], rg[NR], sk[NS], sy[NS], sj[NS], sf[NS], sg[NS];
  static int64_t rfg[NR * 2], sfg[NS * 2];
  static double rv[NR], sw[NS];
  static double rd[NR * M], sd[NS * M];
  static int64_t rdi[NR * M], sdi[NS * M];
  const int64_t group = -3;
  const int nkn = outer ? NKN : 0;
  memset(rd, 0, sizeof rd);
  memset(sd, 0, sizeof sd);
  memset(rdi, 0, sizeof rdi);
  memset(sdi, 0, sizeof sdi);
  for (int r = 0; r < NR; r++) {
    rk[r] = (int64_t)(next_u64() % (NK + NK / 4));
    rx[r] = (int64_t)(next_u64() % NX);
    rv[r] = (double)((int)(next_u64() % 7) - 2);
    ri[r] = (int64_t)(next_u64() % 1001) - 500;
    rf[r] = (int64_t)(next_u64() % 9) - 4;
    if (r % 41 == 0) rf[r] = r % 82 ? INT64_MAX : INT64_MIN;
    rg[r] = (int64_t)(next_u64() % 5) - 2;
    rd[r * M + 0] = rv[r];
    rdi[r * M + 1] = ri[r];
    rdi[r * M + 2] = 1;
  }
  for (int r = 0; r < NS; r++) {
    sk[r] = (int64_t)(next_u64() % NK);
    sy[r] = (int64_t)(next_u64() % NY);
    sw[r] = (double)(1 + (int)(next_u64() % 3));
    sj[r] = (int64_t)(next_u64() % 20001) - 10000;
    sf[r] = (int64_t)(next_u64() % 9) - 4;
    if (r % 53 == 0) sf[r] = r % 106 ? INT64_MAX : INT64_MIN;
    sg[r] = (int64_t)(next_u64() % 5) - 2;
    sd[r * M + 0] = sw[r];
    sdi[r * M + 1] = 1;
    sdi[r * M + 2] = sj[r];
  }
  static int64_t cnt[NX][NY + 1], vcnt[NX][NY + 1][M];
  static double dref[NX][NY + 1];
  static __int128 iref[NX][NY + 1][M];
  memset(cnt, 0, sizeof cnt);
  memset(vcnt, 0, sizeof vcnt);
  memset(dref, 0, sizeof dref);
  memset(iref, 0, sizeof iref);
  int failed_all = 0, passed = 0, dropped = 0;
  for (int a = 0; a < NR; a++) {
    int joined = 0, key_rows = 0;
    for (int b = 0; b <= NS; b++) {
      const int pad = b == NS;
      if (pad) {
        if (!outer || joined) continue;
        failed_all += key_rows > 0;
      } else {
        if (a >= NR - nkn || rk[a] != sk[b]) continue;
        key_rows++;
        const int pass = op == 1 ? rf[a] < sf[b] : op == 2 ? rf[a] <= sf[b] : op == 3 ? rf[a] > sf[b]
                         : op == 4 ? rf[a] >= sf[b] : rf[a] != sf[b];
        const int pass2 = op2 == 0 ? 1 : op2 == 1 ? rg[a] < sg[b] : op2 == 2 ? rg[a] <= sg[b] : op2 == 3 ? rg[a] > sg[b]
                          : op2 == 4 ? rg[a] >= sg[b] : rg[a] != sg[b];
        if (!pass || !pass2) {
          dropped++;
          continue;
        }
        passed++;
      }
      joined = 1;
      const int64_t xv = rx[a], yv = pad ? NY : sy[b];
      cnt[xv][yv]++;
      for (int m = 0; m < M; m++) {
        if (pad && m != 1) continue;
        const int first = vcnt[xv][yv][m]++ == 0;
        if (m == 0) {
          dref[xv][yv] += rv[a] * sw[b];
        } else if (m == 1) {
          iref[xv][yv][m] += ri[a];
        } else if (first || sj[b] < iref[xv][yv][m]) {
          iref[xv][yv][m] = sj[b];
        }
      }
    }
  }
  CHECK(passed > 0 && dropped > 0 && (!outer || failed_all > 0), "row filter %d %d: %d pairs pass, %d fail, %d rows fail all",
        op, op2, passed, dropped, failed_all);
  const int nf = op2 ? 2 : 1;
  for (int r = 0; r < NR; r++) {
    rfg[r * nf] = rf[r];
    if (op2) rfg[r * nf + 1] = rg[r];
  }
  for (int r = 0; r < NS; r++) {
    sfg[r * nf] = sf[r];
    if (op2) sfg[r * nf + 1] = sg[r];
  }
  const int ops2[2] = {op, op2};
  int ref_cells = 0;
  for (int x = 0; x < NX; x++) {
    for (int y = 0; y <= NY; y++) {
      ref_cells += cnt[x][y] != 0;
    }
  }
  tessera_query_c *q = tessera_c_new_cross(0);
  tessera_c_set_many(q, M, 0);
  tessera_c_set_many_int(q, 1, 1);
  tessera_c_set_many_int(q, 2, 1);
  tessera_c_set_many_op(q, 2, 1);
  if (op2) {
    tessera_c_set_many_row_filters(q, ops2, 2);
  } else {
    tessera_c_set_many_row_filter(q, op);
  }
  CHECK(tessera_c_many_row_filters(q) == (size_t)nf, "row filter %d %d: %zu filters set", op, op2,
        tessera_c_many_row_filters(q));
  if (outer) tessera_c_set_many_outer(q, group, 1u | 4u);
  const int at = NR - nkn;
  CHECK(tessera_c_add_many2(q, 0, rk, rx, rd, rdi, NULL, 1000) == 0 && tessera_c_add_many_filter(q, 0, rfg, 1000) == 0,
        "row filter: first batch");
  if (outer) {
    CHECK(tessera_c_add_many_null_key(q, rx + at, rd + at * M, rdi + at * M, NULL, NKN) == 0 &&
            tessera_c_add_many_filter(q, 0, rfg + at * nf, NKN) == 0,
          "row filter: NULL keys");
  }
  CHECK(tessera_c_add_many2(q, 0, rk + 1000, rx + 1000, rd + 1000 * M, rdi + 1000 * M, NULL, at - 1000) == 0 &&
          tessera_c_add_many_filter(q, 0, rfg + 1000 * nf, at - 1000) == 0,
        "row filter: second batch");
  CHECK(tessera_c_add_many_filter(q, 0, rfg, 1) != 0, "row filter: values without rows must fail");
  CHECK(tessera_c_add_many2(q, 1, sk, sy, sd, sdi, NULL, NS) == 0 && tessera_c_add_many_filter(q, 1, sfg, NS) == 0,
        "row filter: second input");
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) == TESSERA_C_OK, "row filter %d: run: %s", op, err);
  int64_t x0[64], x1[64], count[64], isums[64 * M * 2];
  double sums[64 * M];
  uint64_t nulls[64];
  int got = 0;
  size_t n;
  while ((n = tessera_c_next_many2(q, x0, x1, count, sums, isums, nulls, 64)) > 0) {
    for (size_t r = 0; r < n; r++) {
      const int64_t x = x0[r], y = x1[r] == group ? NY : x1[r];
      const int in_range = x >= 0 && x < NX && y >= 0 && y <= NY;
      CHECK(in_range && cnt[x][y] == count[r], "row filter %d (outer %d): cell (%lld, %lld) count %lld", op, outer,
            (long long)x0[r], (long long)x1[r], (long long)count[r]);
      if (!in_range) continue;
      got++;
      for (int m = 0; m < M; m++) {
        const int is_null = (int)(nulls[r] >> m & 1);
        CHECK(is_null == (vcnt[x][y][m] == 0), "row filter %d (outer %d): cell (%lld, %lld) value %d NULL %d", op, outer,
              (long long)x0[r], (long long)x1[r], m, is_null);
        if (is_null) continue;
        if (m == 0) {
          CHECK(sums[r * M] == dref[x][y], "row filter %d: cell (%lld, %lld) sum %g, want %g", op, (long long)x0[r],
                (long long)x1[r], sums[r * M], dref[x][y]);
        } else {
          const __int128 v = (__int128)(((unsigned __int128)(uint64_t)isums[2 * (r * M + m) + 1] << 64) |
                                        (uint64_t)isums[2 * (r * M + m)]);
          CHECK(v == iref[x][y][m], "row filter %d (outer %d): cell (%lld, %lld) integer value %d = %lld, want %lld", op,
                outer, (long long)x0[r], (long long)x1[r], m, (long long)v, (long long)iref[x][y][m]);
        }
      }
    }
  }
  CHECK(got == ref_cells, "row filter %d (outer %d): %d cells, want %d", op, outer, got, ref_cells);
  tessera_c_free(q);
  q = tessera_c_new_cross(0);
  tessera_c_set_many(q, M, 0);
  tessera_c_set_many_int(q, 1, 1);
  tessera_c_set_many_int(q, 2, 1);
  tessera_c_set_many_row_filter(q, op);
  tessera_c_add_many2(q, 0, rk, rx, rd, rdi, NULL, 100);
  tessera_c_add_many2(q, 1, sk, sy, sd, sdi, NULL, 100);
  tessera_c_add_many_filter(q, 1, sf, 100);
  CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) != TESSERA_C_OK,
        "row filter: a run without the first input's values must fail");
  tessera_c_free(q);
}

static void test_combine(int row_op, int outer, int sums_only, int threads) {
  enum { NR = 2500, NS = 1100, NK = 180, NX = 20, NY = 14, M = 7 };
  static int64_t rk[NR], rx[NR], ri[NR], rf[NR], sk[NS], sy[NS], sj[NS], sf[NS];
  static double rv[NR], sw[NS];
  static uint64_t rn[NR], sn[NS];
  static double rd[NR * M], sd[NS * M];
  static int64_t rdi[NR * M], sdi[NS * M];
  static const int how[M] = {1, 1, 2, 0, 2, 3, 1}, ops[M] = {0, 1, 2, 0, 0, 1, 2}, is_int[M] = {0, 0, 0, 0, 1, 1, 1};
  int op[M];
  for (int m = 0; m < M; m++) op[m] = sums_only ? 0 : ops[m];
  const int64_t group = -9;
  memset(rd, 0, sizeof rd);
  memset(sd, 0, sizeof sd);
  memset(rdi, 0, sizeof rdi);
  memset(sdi, 0, sizeof sdi);
  for (int r = 0; r < NR; r++) {
    rk[r] = (int64_t)(next_u64() % (NK + NK / 5));
    rx[r] = (int64_t)(next_u64() % NX);
    rv[r] = (double)((int)(next_u64() % 41) - 20) * 0.25;
    ri[r] = (int64_t)(next_u64() % 4001) - 2000;
    if (r % 97 == 0) ri[r] = r % 194 ? INT64_MAX : INT64_MIN;
    rf[r] = (int64_t)(next_u64() % 7);
    rn[r] = next_u64() % 9 == 0 ? (uint64_t)(1u << (next_u64() % M)) : 0u;
    for (int m = 0; m < M; m++) {
      const int null = (int)(rn[r] >> m & 1);
      if (is_int[m]) rdi[r * M + m] = null ? 0 : ri[r];
      else rd[r * M + m] = null ? 0 : rv[r];
    }
  }
  for (int r = 0; r < NS; r++) {
    sk[r] = (int64_t)(next_u64() % NK);
    sy[r] = (int64_t)(next_u64() % NY);
    sw[r] = (double)((int)(next_u64() % 31) - 15) * 0.5;
    sj[r] = (int64_t)(next_u64() % 6001) - 3000;
    if (r % 89 == 0) sj[r] = r % 178 ? INT64_MAX : INT64_MIN;
    sf[r] = (int64_t)(next_u64() % 7);
    sn[r] = next_u64() % 8 == 0 ? (uint64_t)(1u << (next_u64() % M)) : 0u;
    for (int m = 0; m < M; m++) {
      const int null = (int)(sn[r] >> m & 1);
      if (is_int[m]) sdi[r * M + m] = null ? 0 : sj[r];
      else sd[r * M + m] = null ? 0 : sw[r];
    }
  }
  static int64_t cnt[NX][NY + 1], vcnt[NX][NY + 1][M];
  static double dref[NX][NY + 1][M];
  static __int128 iref[NX][NY + 1][M];
  memset(cnt, 0, sizeof cnt);
  memset(vcnt, 0, sizeof vcnt);
  memset(dref, 0, sizeof dref);
  memset(iref, 0, sizeof iref);
  int padded = 0;
  for (int a = 0; a < NR; a++) {
    int joined = 0;
    for (int b = 0; b <= NS; b++) {
      const int pad = b == NS;
      if (pad) {
        if (!outer || joined) continue;
        padded++;
      } else if (rk[a] != sk[b] || (row_op && !(rf[a] < sf[b]))) {
        continue;
      }
      joined = 1;
      const int64_t xv = rx[a], yv = pad ? NY : sy[b];
      cnt[xv][yv]++;
      for (int m = 0; m < M; m++) {
        if (pad || ((rn[a] | sn[b]) >> m & 1)) continue;
        const int first = vcnt[xv][yv][m]++ == 0;
        if (is_int[m]) {
          const __int128 x = ri[a], y = sj[b];
          const __int128 v = how[m] == 1 ? x + y : how[m] == 2 ? x - y : y - x;
          __int128 *c = &iref[xv][yv][m];
          if (op[m] == 0) *c += v;
          else if (first || (op[m] == 1 ? v < *c : v > *c)) *c = v;
        } else {
          const double x = rv[a], y = sw[b];
          const double v = how[m] == 0 ? x * y : how[m] == 1 ? x + y : x - y;
          double *c = &dref[xv][yv][m];
          if (op[m] == 0) *c += v;
          else if (first || (op[m] == 1 ? v < *c : v > *c)) *c = v;
        }
      }
    }
  }
  CHECK(!outer || padded > 0, "combine: no row for the outer group");
  int ref_cells = 0;
  for (int x = 0; x < NX; x++) {
    for (int y = 0; y <= NY; y++) ref_cells += cnt[x][y] != 0;
  }
  tessera_query_c *q = tessera_c_new_cross(0);
  tessera_c_set_many(q, M, 0);
  for (int m = 0; m < M; m++) {
    if (is_int[m]) tessera_c_set_many_int(q, m, 1);
    tessera_c_set_many_op(q, m, op[m]);
    tessera_c_set_many_combine(q, m, how[m]);
  }
  if (row_op) tessera_c_set_many_row_filter(q, 1);
  if (outer) tessera_c_set_many_outer(q, group, (1u << M) - 1);
  CHECK(tessera_c_add_many2(q, 0, rk, rx, rd, rdi, rn, NR) == 0 && (!row_op || tessera_c_add_many_filter(q, 0, rf, NR) == 0),
        "combine: first input");
  CHECK(tessera_c_add_many2(q, 1, sk, sy, sd, sdi, sn, NS) == 0 && (!row_op || tessera_c_add_many_filter(q, 1, sf, NS) == 0),
        "combine: second input");
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) == TESSERA_C_OK, "combine: run: %s", err);
  int64_t x0[64], x1[64], count[64], isums[64 * M * 2];
  double sums[64 * M];
  uint64_t nulls[64];
  int got = 0;
  size_t n;
  while ((n = tessera_c_next_many2(q, x0, x1, count, sums, isums, nulls, 64)) > 0) {
    for (size_t r = 0; r < n; r++) {
      const int64_t x = x0[r], y = x1[r] == group ? NY : x1[r];
      const int in_range = x >= 0 && x < NX && y >= 0 && y <= NY;
      CHECK(in_range && cnt[x][y] == count[r], "combine (%d, %d): cell (%lld, %lld) count %lld", row_op, outer,
            (long long)x0[r], (long long)x1[r], (long long)count[r]);
      if (!in_range) continue;
      got++;
      for (int m = 0; m < M; m++) {
        const int is_null = (int)(nulls[r] >> m & 1);
        CHECK(is_null == (vcnt[x][y][m] == 0), "combine (%d, %d): cell (%lld, %lld) value %d NULL %d", row_op, outer,
              (long long)x0[r], (long long)x1[r], m, is_null);
        if (is_null) continue;
        if (is_int[m]) {
          const __int128 v = (__int128)(((unsigned __int128)(uint64_t)isums[2 * (r * M + m) + 1] << 64) |
                                        (uint64_t)isums[2 * (r * M + m)]);
          CHECK(v == iref[x][y][m], "combine (%d, %d): cell (%lld, %lld) integer value %d: low %lld, want low %lld", row_op,
                outer, (long long)x0[r], (long long)x1[r], m, (long long)v, (long long)iref[x][y][m]);
        } else if (op[m] == 0) {
          const double d = sums[r * M + m] - dref[x][y][m];
          CHECK(d < 1e-6 && d > -1e-6, "combine (%d, %d): cell (%lld, %lld) value %d = %g, want %g", row_op, outer,
                (long long)x0[r], (long long)x1[r], m, sums[r * M + m], dref[x][y][m]);
        } else {
          CHECK(sums[r * M + m] == dref[x][y][m], "combine (%d, %d): cell (%lld, %lld) value %d = %g, want %g", row_op,
                outer, (long long)x0[r], (long long)x1[r], m, sums[r * M + m], dref[x][y][m]);
        }
      }
    }
  }
  CHECK(got == ref_cells, "combine (%d, %d): %d cells, want %d", row_op, outer, got, ref_cells);
  tessera_c_free(q);
}

static void test_distinct(int row_op, int outer, int pair_op, int threads) {
  enum { NR = 2500, NS = 1100, NK = 180, NX = 20, NY = 14, M = 6, NV = 200, NW = 8 };
  static const int64_t wide[NW] = {INT64_MIN, -1, 0, 1, 7, 1000000007, INT64_MAX - 1, INT64_MAX};
  static const int of[M] = {1, 2, 0, 0, 1, 2}, is_int[M] = {1, 1, 0, 1, 1, 1};
  static int64_t rk[NR], rx[NR], rc[NR], rw[NR], ri[NR], rf[NR], sk[NS], sy[NS], sc[NS], sw2[NS], sj[NS], sf[NS];
  static double rv[NR], sw[NS];
  static uint64_t rn[NR], sn[NS];
  static double rd[NR * M], sd[NS * M];
  static int64_t rdi[NR * M], sdi[NS * M];
  const int64_t group = -9;
  memset(rd, 0, sizeof rd);
  memset(sd, 0, sizeof sd);
  memset(rdi, 0, sizeof rdi);
  memset(sdi, 0, sizeof sdi);
  for (int r = 0; r < NR; r++) {
    rk[r] = (int64_t)(next_u64() % (NK + NK / 5));
    rx[r] = (int64_t)(next_u64() % NX);
    rc[r] = (int64_t)(next_u64() % NV);
    rw[r] = (int64_t)(next_u64() % NW);
    rv[r] = (double)((int)(next_u64() % 41) - 20) * 0.25;
    ri[r] = (int64_t)(next_u64() % 4001) - 2000;
    rf[r] = (int64_t)(next_u64() % 7);
    rn[r] = next_u64() % 6 == 0 ? (uint64_t)(1u << (next_u64() % M)) : 0u;
    rd[r * M + 2] = rn[r] >> 2 & 1 ? 0 : rv[r];
    rdi[r * M + 0] = rn[r] >> 0 & 1 ? 0 : rc[r];
    rdi[r * M + 1] = 1;
    rdi[r * M + 3] = rn[r] >> 3 & 1 ? 0 : ri[r];
    rdi[r * M + 4] = rn[r] >> 4 & 1 ? 0 : wide[rw[r]];
    rdi[r * M + 5] = 1;
    rn[r] &= ~((1u << 1) | (1u << 5));
  }
  for (int r = 0; r < NS; r++) {
    sk[r] = (int64_t)(next_u64() % NK);
    sy[r] = (int64_t)(next_u64() % NY);
    sc[r] = (int64_t)(next_u64() % NV);
    sw2[r] = (int64_t)(next_u64() % NW);
    sw[r] = (double)((int)(next_u64() % 31) - 15) * 0.5;
    sj[r] = (int64_t)(next_u64() % 6001) - 3000;
    sf[r] = (int64_t)(next_u64() % 7);
    sn[r] = next_u64() % 6 == 0 ? (uint64_t)(1u << (next_u64() % M)) : 0u;
    sd[r * M + 2] = sn[r] >> 2 & 1 ? 0 : sw[r];
    sdi[r * M + 0] = 1;
    sdi[r * M + 1] = sn[r] >> 1 & 1 ? 0 : sc[r];
    sdi[r * M + 3] = sn[r] >> 3 & 1 ? 0 : sj[r];
    sdi[r * M + 4] = 1;
    sdi[r * M + 5] = sn[r] >> 5 & 1 ? 0 : wide[sw2[r]];
    sn[r] &= ~((1u << 0) | (1u << 4));
  }
  static int64_t cnt[NX][NY + 1], vcnt[NX][NY + 1][M], dcnt[NX][NY + 1][M];
  static unsigned char seen0[NX][NY + 1][NV], seen1[NX][NY + 1][NV], seen4[NX][NY + 1][NW], seen5[NX][NY + 1][NW];
  static double dref[NX][NY + 1];
  static __int128 iref[NX][NY + 1];
  memset(cnt, 0, sizeof cnt);
  memset(vcnt, 0, sizeof vcnt);
  memset(dcnt, 0, sizeof dcnt);
  memset(seen0, 0, sizeof seen0);
  memset(seen1, 0, sizeof seen1);
  memset(seen4, 0, sizeof seen4);
  memset(seen5, 0, sizeof seen5);
  memset(dref, 0, sizeof dref);
  memset(iref, 0, sizeof iref);
  const uint64_t outer_null = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5);
  int padded = 0, repeats = 0;
  for (int a = 0; a < NR; a++) {
    int joined = 0;
    for (int b = 0; b <= NS; b++) {
      const int pad = b == NS;
      if (pad) {
        if (!outer || joined) continue;
        padded++;
      } else if (rk[a] != sk[b] || (row_op && !(rf[a] < sf[b]))) {
        continue;
      }
      joined = 1;
      const int64_t xv = rx[a], yv = pad ? NY : sy[b];
      if (pair_op && !(pair_op == 1 ? xv < yv : xv != yv)) continue;
      cnt[xv][yv]++;
      const uint64_t skip = rn[a] | (pad ? outer_null : sn[b]);
      for (int m = 0; m < M; m++) {
        if (skip >> m & 1) continue;
        vcnt[xv][yv][m]++;
        unsigned char *seen = m == 0 ? &seen0[xv][yv][rc[a]] : m == 1 ? &seen1[xv][yv][sc[pad ? 0 : b]]
                              : m == 4 ? &seen4[xv][yv][rw[a]] : m == 5 ? &seen5[xv][yv][sw2[pad ? 0 : b]] : NULL;
        if (seen) {
          repeats += *seen;
          dcnt[xv][yv][m] += !*seen;
          *seen = 1;
        } else if (m == 2) {
          dref[xv][yv] += rv[a] * sw[b];
        } else {
          const __int128 v = (__int128)ri[a] * sj[b];
          if (vcnt[xv][yv][m] == 1 || v < iref[xv][yv]) iref[xv][yv] = v;
        }
      }
    }
  }
  CHECK(!outer || padded > 0, "distinct: no row for the outer group");
  CHECK(repeats > 1000, "distinct: %d repeated values", repeats);
  int ref_cells = 0;
  for (int x = 0; x < NX; x++) {
    for (int y = 0; y <= NY; y++) ref_cells += cnt[x][y] != 0;
  }
  tessera_query_c *q = tessera_c_new_cross(0);
  tessera_c_set_many(q, M, pair_op);
  for (int m = 0; m < M; m++) {
    if (is_int[m]) tessera_c_set_many_int(q, m, 1);
    tessera_c_set_many_distinct(q, m, of[m]);
  }
  tessera_c_set_many_op(q, 3, 1);
  if (row_op) tessera_c_set_many_row_filter(q, 1);
  if (outer) tessera_c_set_many_outer(q, group, outer_null);
  CHECK(tessera_c_add_many2(q, 0, rk, rx, rd, rdi, rn, NR) == 0 && (!row_op || tessera_c_add_many_filter(q, 0, rf, NR) == 0),
        "distinct: first input");
  CHECK(tessera_c_add_many2(q, 1, sk, sy, sd, sdi, sn, NS) == 0 && (!row_op || tessera_c_add_many_filter(q, 1, sf, NS) == 0),
        "distinct: second input");
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) == TESSERA_C_OK, "distinct: run: %s", err);
  int64_t x0[64], x1[64], count[64], isums[64 * M * 2];
  double sums[64 * M];
  uint64_t nulls[64];
  int got = 0;
  size_t n;
  while ((n = tessera_c_next_many2(q, x0, x1, count, sums, isums, nulls, 64)) > 0) {
    for (size_t r = 0; r < n; r++) {
      const int64_t x = x0[r], y = x1[r] == group ? NY : x1[r];
      const int in_range = x >= 0 && x < NX && y >= 0 && y <= NY;
      CHECK(in_range && cnt[x][y] == count[r], "distinct (%d, %d, %d): cell (%lld, %lld) count %lld", row_op, outer, pair_op,
            (long long)x0[r], (long long)x1[r], (long long)count[r]);
      if (!in_range) continue;
      got++;
      for (int m = 0; m < M; m++) {
        const int is_null = (int)(nulls[r] >> m & 1);
        CHECK(is_null == (vcnt[x][y][m] == 0), "distinct (%d, %d, %d): cell (%lld, %lld) value %d NULL %d", row_op, outer,
              pair_op, (long long)x0[r], (long long)x1[r], m, is_null);
        const __int128 v = (__int128)(((unsigned __int128)(uint64_t)isums[2 * (r * M + m) + 1] << 64) |
                                      (uint64_t)isums[2 * (r * M + m)]);
        if (of[m]) {
          CHECK(v == dcnt[x][y][m], "distinct (%d, %d, %d): cell (%lld, %lld) count %d of distinct values: %lld, want %lld",
                row_op, outer, pair_op, (long long)x0[r], (long long)x1[r], m, (long long)v, (long long)dcnt[x][y][m]);
        } else if (is_null) {
          continue;
        } else if (m == 3) {
          CHECK(v == iref[x][y], "distinct (%d, %d, %d): cell (%lld, %lld) minimum: low %lld, want low %lld", row_op, outer,
                pair_op, (long long)x0[r], (long long)x1[r], (long long)v, (long long)iref[x][y]);
        } else {
          const double d = sums[r * M + m] - dref[x][y];
          CHECK(d < 1e-6 && d > -1e-6, "distinct (%d, %d, %d): cell (%lld, %lld) sum %g, want %g", row_op, outer, pair_op,
                (long long)x0[r], (long long)x1[r], sums[r * M + m], dref[x][y]);
        }
      }
    }
  }
  CHECK(got == ref_cells, "distinct (%d, %d, %d): %d cells, want %d", row_op, outer, pair_op, got, ref_cells);
  tessera_c_free(q);
  for (int bad = 0; bad < 2; bad++) {
    q = tessera_c_new_cross(0);
    tessera_c_set_many(q, 1, 0);
    if (bad) tessera_c_set_many_int(q, 0, 1);
    tessera_c_set_many_distinct(q, 0, 2);
    if (bad) tessera_c_set_many_outer(q, group, 0);
    const int64_t k1[1] = {1}, g1[1] = {2}, i1[1] = {3};
    const double d1[1] = {1.0};
    CHECK(tessera_c_add_many2(q, 0, k1, g1, bad ? NULL : d1, bad ? i1 : NULL, NULL, 1) == 0 &&
              tessera_c_add_many2(q, 1, k1, g1, bad ? NULL : d1, bad ? i1 : NULL, NULL, 1) == 0,
          "distinct: rows of a run that fails");
    CHECK(tessera_c_run(q, 0, 1, 0, -1, 1, -1, 0, err, sizeof err) != TESSERA_C_OK, "distinct: a run that must fail (%d) ran",
          bad);
    tessera_c_free(q);
  }
}

static int text_cmpn(const char *a, size_t la, const char *b, size_t lb) {
  const size_t l = la < lb ? la : lb;
  const int r = l ? memcmp(a, b, l) : 0;
  return r ? r : la < lb ? -1 : la > lb ? 1 : 0;
}

static int text_cmp(const char *a, const char *b) {
  return text_cmpn(a, strlen(a), b, strlen(b));
}

static void test_text_minmax(int row_op, int outer, int pair_op, int order, int threads) {
  enum { NR = 2200, NS = 1000, NK = 160, NX = 14, NY = 10, M = 4, NT = 24 };
  static const char *const text[NT] = {"",     "a",    "ab",     "abc", "b",  "B",  "z",   "zz", "\xc3\xa9", "\x7f", "\x80", "\xff",
                                       "0",    "00",   "9",      "10",  "k10", "k9", "k",   "apple", "Apple", "apples", " ", "~"};
  static int64_t rk[NR], rx[NR], rt[NR], rf[NR], sk[NS], sy[NS], st[NS], sf[NS];
  static double rv[NR], sw[NS];
  static uint64_t rn[NR], sn[NS];
  static double rd[NR * M], sd[NS * M];
  static int64_t rdi[NR * M], sdi[NS * M];
  const int64_t group = -9;
  memset(rd, 0, sizeof rd);
  memset(sd, 0, sizeof sd);
  memset(rdi, 0, sizeof rdi);
  memset(sdi, 0, sizeof sdi);
  tessera_dict_c *d1 = tessera_dict_new(), *d2 = tessera_dict_new();
  for (int r = 0; r < NR; r++) {
    rk[r] = (int64_t)(next_u64() % (NK + NK / 5));
    rx[r] = (int64_t)(next_u64() % NX);
    rt[r] = (int64_t)(next_u64() % NT);
    rf[r] = (int64_t)(next_u64() % 7);
    rv[r] = (double)((int)(next_u64() % 41) - 20) * 0.25;
    rn[r] = next_u64() % 5 == 0 ? (uint64_t)(1u << (next_u64() % M)) : 0u;
    rn[r] &= ~(uint64_t)(1u << 1);
    if (rn[r] & 1u) rn[r] |= 1u << 2;
    if (rn[r] >> 2 & 1) rn[r] |= 1u;
    const int64_t code = rn[r] & 1u ? 0 : tessera_dict_code(d1, text[rt[r]], strlen(text[rt[r]]));
    rdi[r * M + 0] = code;
    rdi[r * M + 1] = 1;
    rdi[r * M + 2] = code;
    rd[r * M + 3] = rn[r] >> 3 & 1 ? 0 : rv[r];
  }
  for (int r = 0; r < NS; r++) {
    sk[r] = (int64_t)(next_u64() % NK);
    sy[r] = (int64_t)(next_u64() % NY);
    st[r] = (int64_t)(next_u64() % NT);
    sf[r] = (int64_t)(next_u64() % 7);
    sw[r] = (double)((int)(next_u64() % 31) - 15) * 0.5;
    sn[r] = next_u64() % 5 == 0 ? (uint64_t)(1u << (next_u64() % M)) : 0u;
    sn[r] &= ~(uint64_t)((1u << 0) | (1u << 2));
    sdi[r * M + 0] = 1;
    sdi[r * M + 1] = sn[r] >> 1 & 1 ? 0 : tessera_dict_code(d2, text[st[r]], strlen(text[st[r]]));
    sdi[r * M + 2] = 1;
    sd[r * M + 3] = sn[r] >> 3 & 1 ? 0 : sw[r];
  }
  CHECK(tessera_dict_size(d1) == NT && tessera_dict_size(d2) == NT, "text: %zu and %zu strings coded, want %d",
        tessera_dict_size(d1), tessera_dict_size(d2), NT);
  if (order) {
    int64_t rank[NT];
    for (int64_t c = 0; c < NT; c++) {
      size_t len;
      const char *sc = tessera_dict_str(d1, c, &len);
      rank[c] = 0;
      for (int t = 0; t < NT; t++) rank[c] += text_cmpn(text[t], strlen(text[t]), sc, len) > 0;
    }
    CHECK(tessera_dict_set_order(d1, rank, NT) == 0, "text: set_order");
  }
  static int64_t cnt[NX][NY + 1], vcnt[NX][NY + 1][M];
  static int best[NX][NY + 1][M];
  static double dref[NX][NY + 1];
  memset(cnt, 0, sizeof cnt);
  memset(vcnt, 0, sizeof vcnt);
  memset(dref, 0, sizeof dref);
  const uint64_t outer_null = (1u << 1) | (1u << 3);
  int padded = 0;
  for (int a = 0; a < NR; a++) {
    int joined = 0;
    for (int b = 0; b <= NS; b++) {
      const int pad = b == NS;
      if (pad) {
        if (!outer || joined) continue;
        padded++;
      } else if (rk[a] != sk[b] || (row_op && !(rf[a] < sf[b]))) {
        continue;
      }
      joined = 1;
      const int64_t xv = rx[a], yv = pad ? NY : sy[b];
      if (pair_op && !(pair_op == 1 ? xv < yv : xv != yv)) continue;
      cnt[xv][yv]++;
      const uint64_t skip = rn[a] | (pad ? outer_null : sn[b]);
      for (int m = 0; m < M; m++) {
        if (skip >> m & 1) continue;
        const int first = vcnt[xv][yv][m]++ == 0;
        if (m == 3) {
          dref[xv][yv] += rv[a] * sw[b];
          continue;
        }
        const int t = (int)(m == 1 ? st[b] : rt[a]);
        int c = first ? 0 : text_cmp(text[t], text[best[xv][yv][m]]);
        if (order && m != 1) c = -c;
        if (first || (m == 0 ? c < 0 : c > 0)) best[xv][yv][m] = t;
      }
    }
  }
  CHECK(!outer || padded > 0, "text: no row for the outer group");
  int ref_cells = 0, ref_nulls = 0, differ = 0;
  for (int x = 0; x < NX; x++) {
    for (int y = 0; y <= NY; y++) {
      ref_cells += cnt[x][y] != 0;
      for (int m = 0; m < 3 && cnt[x][y]; m++) ref_nulls += vcnt[x][y][m] == 0;
      differ += cnt[x][y] && vcnt[x][y][0] && best[x][y][0] != best[x][y][2];
    }
  }
  CHECK(differ > 20, "text: %d cells whose smallest and largest strings differ", differ);
  tessera_query_c *q = tessera_c_new_cross(0);
  tessera_c_set_many(q, M, pair_op);
  for (int m = 0; m < 3; m++) {
    tessera_c_set_many_int(q, m, 1);
    tessera_c_set_many_op(q, m, m == 0 ? 1 : 2);
    tessera_c_set_many_dict(q, m, m == 1 ? d2 : d1, m == 1 ? 2 : 1);
  }
  if (row_op) tessera_c_set_many_row_filter(q, 1);
  if (outer) tessera_c_set_many_outer(q, group, outer_null);
  CHECK(tessera_c_add_many2(q, 0, rk, rx, rd, rdi, rn, NR) == 0 && (!row_op || tessera_c_add_many_filter(q, 0, rf, NR) == 0),
        "text: first input");
  CHECK(tessera_c_add_many2(q, 1, sk, sy, sd, sdi, sn, NS) == 0 && (!row_op || tessera_c_add_many_filter(q, 1, sf, NS) == 0),
        "text: second input");
  char err[256];
  CHECK(tessera_c_run(q, 0, 1, 0, -1, threads, -1, 0, err, sizeof err) == TESSERA_C_OK, "text: run: %s", err);
  int64_t x0[64], x1[64], count[64], isums[64 * M * 2];
  double sums[64 * M];
  uint64_t nulls[64];
  int got = 0, got_nulls = 0;
  size_t n;
  while ((n = tessera_c_next_many2(q, x0, x1, count, sums, isums, nulls, 64)) > 0) {
    for (size_t r = 0; r < n; r++) {
      const int64_t x = x0[r], y = x1[r] == group ? NY : x1[r];
      const int in_range = x >= 0 && x < NX && y >= 0 && y <= NY;
      CHECK(in_range && cnt[x][y] == count[r], "text (%d, %d, %d, %d): cell (%lld, %lld) count %lld", row_op, outer, pair_op,
            order, (long long)x0[r], (long long)x1[r], (long long)count[r]);
      if (!in_range) continue;
      got++;
      for (int m = 0; m < M; m++) {
        const int is_null = (int)(nulls[r] >> m & 1);
        CHECK(is_null == (vcnt[x][y][m] == 0), "text (%d, %d, %d, %d): cell (%lld, %lld) value %d NULL %d", row_op, outer,
              pair_op, order, (long long)x0[r], (long long)x1[r], m, is_null);
        got_nulls += is_null && m < 3;
        if (is_null) continue;
        if (m == 3) {
          const double d = sums[r * M + m] - dref[x][y];
          CHECK(d < 1e-6 && d > -1e-6, "text (%d, %d, %d, %d): cell (%lld, %lld) sum %g, want %g", row_op, outer, pair_op,
                order, (long long)x0[r], (long long)x1[r], sums[r * M + m], dref[x][y]);
          continue;
        }
        size_t len = 0;
        const char *str = tessera_c_many_str(q, (size_t)m, isums[2 * (r * M + m)], &len);
        const char *want = text[best[x][y][m]];
        CHECK(str && len == strlen(want) && memcmp(str, want, len) == 0,
              "text (%d, %d, %d, %d): cell (%lld, %lld) value %d: code %lld, want the string of index %d", row_op, outer,
              pair_op, order, (long long)x0[r], (long long)x1[r], m, (long long)isums[2 * (r * M + m)], best[x][y][m]);
      }
    }
  }
  CHECK(got == ref_cells, "text (%d, %d, %d, %d): %d cells, want %d", row_op, outer, pair_op, order, got, ref_cells);
  CHECK(got_nulls == ref_nulls, "text (%d, %d, %d, %d): %d NULL values, want %d", row_op, outer, pair_op, order, got_nulls,
        ref_nulls);
  CHECK(tessera_c_many_str(q, 3, 0, NULL) == NULL && tessera_c_many_str(q, 0, NT, NULL) == NULL &&
            tessera_c_many_str(q, 0, -1, NULL) == NULL,
        "text: a string for a sum without a dictionary or for no code");
  tessera_c_free(q);
  for (int bad = 0; bad < 8; bad++) {
    q = tessera_c_new_cross(0);
    tessera_c_set_many(q, 1, 0);
    if (bad != 1) tessera_c_set_many_int(q, 0, 1);
    if (bad != 0 && bad != 2) tessera_c_set_many_op(q, 0, 1);
    if (bad == 2) tessera_c_set_many_distinct(q, 0, 1);
    if (bad == 3) tessera_c_set_many_combine(q, 0, 1);
    if (bad == 4) tessera_c_set_xdict(q, d1);
    tessera_c_set_many_dict(q, 0, d1, 1);
    const int64_t k1[1] = {1}, g1[1] = {2}, i1[1] = {bad == 5 ? NT : 3}, one[1] = {1};
    const double v1[1] = {1.0};
    CHECK((bad == 7 || tessera_c_add_many2(q, 0, k1, g1, bad == 1 ? v1 : NULL, bad == 1 ? NULL : i1, NULL, 1) == 0) &&
              tessera_c_add_many2(q, 1, k1, g1, bad == 1 ? v1 : NULL, bad == 1 ? NULL : one, NULL, 1) == 0,
          "text: rows of run %d", bad);
    char want[16];
    size_t want_len = 0;
    const char *w3 = tessera_dict_str(d1, 3, &want_len);
    CHECK(w3 && want_len < sizeof want, "text: the string of code 3");
    if (w3 && want_len < sizeof want) memcpy(want, w3, want_len);
    const int rc = tessera_c_run(q, 0, 1, 0, -1, 1, -1, 0, err, sizeof err);
    CHECK((rc == TESSERA_C_OK) == (bad >= 6), "text: run %d returned %d", bad, rc);
    if (rc == TESSERA_C_OK) {
      int64_t c0[4], c1[4], cn[4], ci[8];
      double cs[4];
      uint64_t cm[4];
      size_t len = 0;
      const size_t cells = tessera_c_next_many2(q, c0, c1, cn, cs, ci, cm, 4);
      CHECK(cells == (bad == 6 ? 1u : 0u), "text: run %d gave %zu cells", bad, cells);
      if (cells == 1) {
        const char *str = tessera_c_many_str(q, 0, ci[0], &len);
        CHECK(str && len == want_len && memcmp(str, want, len) == 0, "text: run %d: the one row's string", bad);
      }
    }
    tessera_c_free(q);
  }
  tessera_dict_free(d1);
  tessera_dict_free(d2);
}

int main(void) {
  printf("tessera %s, API %d (header %d), core variant %s\n", tessera_c_version(), tessera_c_api_version(),
         TESSERA_API_VERSION, tessera_c_isa());
  if (tessera_c_api_version() != TESSERA_API_VERSION) return 2;
  for (int mode = 0; mode < 4; mode++)
    for (int v = 0; v < 2; v++)
      for (int batch = 0; batch < 2; batch++) {
        test_wide(mode, v, batch, 0, 0);
        test_wide(mode, v, batch, 1, 0);
      }
  test_wide(1, 0, 1, 0, 30);
  test_wide(0, 1, 0, 1, 50);
  for (int mode = 0; mode < 4; mode++)
    for (int v = 0; v < 2; v++) test_strings(mode, v);
  test_cancel(3);
  test_cancel(10);
  for (int v = 0; v < 2; v++)
    for (int batch = 0; batch < 2; batch++) {
      test_cross(v, batch, 0, 0, -1, 4000, 3000, 300, 200, 150);
      test_cross(v, batch, 1, 0, -1, 4000, 3000, 300, 200, 150);
      test_cross(v, batch, 0, 0, 256, 20000, 20000, 400, 400, 300);
    }
  test_cross(0, 1, 0, 40, -1, 20000, 20000, 400, 400, 300);
  test_cross(1, 0, 0, 150, 256, 20000, 20000, 400, 400, 300);
  test_cross_strings(0);
  test_cross_strings(1);
  for (value_kind = 1; value_kind <= 2; value_kind++) {
    const double having = value_kind == 1 ? 2e9 : 5e9;
    for (int mode = 0; mode < 4; mode++) test_wide(mode, 1, mode & 1, 0, 0);
    test_wide(1, 1, 0, 1, 0);
    test_wide(0, 1, 1, 0, having);
    test_cross(1, 0, 0, 0, -1, 4000, 3000, 300, 200, 150);
    test_cross(1, 1, 0, 0, 256, 20000, 20000, 400, 400, 300);
    test_cross(1, 0, 0, having, -1, 4000, 3000, 300, 200, 150);
  }
  value_kind = 0;
  if (wide_runs < 3) {
    fprintf(stderr, "FAIL: only %d runs of the value tests took the integer sparse path\n", wide_runs);
    fails++;
  }
  for (int mode = 0; mode < 4; mode++) test_bag(mode, -1);
  test_bag(1, 1000);
  test_bag(3, 1000);
  for (int mode = 0; mode < 4; mode++) test_distinct_keys(mode, 0, -1);
  test_distinct_keys(1, 0, 20);
  test_distinct_keys(0, 1, -1);
  test_distinct_keys(0, 1, 20);
  test_dict_order();
  for (int mode = 0; mode < 4; mode++)
    for (int frac = 0; frac < 2; frac++) test_two(mode, 0, frac, -1);
  test_two(1, 0, 0, 30);
  test_two(0, 1, 0, -1);
  test_two(0, 1, 1, -1);
  test_two(0, 1, 0, 30);
  for (int measure = 1; measure <= 4; measure++)
    for (int mode = 0; mode < 4; mode++) {
      test_similarity(measure, 0.3, mode, 0, 0, -1);
      test_similarity(measure, 0.6, mode, 0, 0, 256);
      test_similarity(measure, 0.2, mode, 1, 1, -1);
      test_similarity_nested(measure, 0.3, mode, -1);
      test_similarity_nested(measure, 0.7, mode, 64);
    }
  test_float_values();
  for (int op = 0; op <= 5; op++) test_null_sums(op, op == 0 ? 1 : 4);
  for (int op = 0; op <= 5; op++) test_minmax(op, op == 0 ? 1 : 4);
  for (int kind = 0; kind <= 4; kind++) test_outer(kind, kind == 0 ? 1 : 4, 0);
  for (int kind = 0; kind <= 4; kind++) test_outer(kind, kind == 1 ? 1 : 4, 1);
  test_row_errors(1);
  test_row_errors(4);
  for (int op = 1; op <= 5; op++) {
    test_row_filter(op, 0, 0, op == 1 ? 1 : 4);
    test_row_filter(op, 0, 1, op == 5 ? 1 : 4);
    test_row_filter(op, 6 - op, op & 1, op == 3 ? 1 : 4);
  }
  test_combine(0, 0, 0, 4);
  test_combine(1, 0, 0, 1);
  test_combine(0, 1, 0, 4);
  test_combine(1, 1, 0, 4);
  test_combine(0, 0, 1, 4);
  test_combine(1, 1, 1, 1);
  test_distinct(0, 0, 0, 4);
  test_distinct(1, 0, 0, 1);
  test_distinct(0, 1, 0, 4);
  test_distinct(1, 1, 0, 4);
  test_distinct(0, 0, 5, 4);
  test_distinct(1, 0, 1, 1);
  test_text_minmax(0, 0, 0, 0, 4);
  test_text_minmax(1, 0, 0, 0, 1);
  test_text_minmax(0, 1, 0, 0, 4);
  test_text_minmax(1, 1, 0, 1, 4);
  test_text_minmax(0, 0, 5, 1, 4);
  test_text_minmax(1, 0, 1, 0, 1);
  test_null_float_errors();
  test_many_accum(1);
  test_many_accum(4);
  test_many_edges();
  printf("%s (%d failures)\n", fails ? "FAILED" : "all passed", fails);
  return fails ? 1 : 0;
}
