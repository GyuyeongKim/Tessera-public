#ifndef TESSERA_C_H
#define TESSERA_C_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TESSERA_API_VERSION 6
int tessera_c_api_version(void);
const char *tessera_c_version(void);
const char *tessera_c_isa(void);
int tessera_c_supported(void);

#define TESSERA_C_OK 0
#define TESSERA_C_ERROR (-1)
#define TESSERA_C_CANCELLED (-2)
#define TESSERA_C_OUT_OF_MEMORY (-3)
#define TESSERA_C_SPILL_ERROR (-4)
#define TESSERA_C_SPILL_LIMIT (-5)

typedef struct tessera_query_c tessera_query_c;
typedef struct tessera_dict_c tessera_dict_c;

tessera_query_c *tessera_c_new(int has_value);
tessera_query_c *tessera_c_new_cross(int has_value);
int tessera_c_add_y(tessera_query_c *q, const int64_t *k, const int64_t *y, const double *w, size_t n);
int tessera_c_add(tessera_query_c *q, const int64_t *k, const int64_t *x, const double *v, size_t n);
int tessera_c_add_i64(tessera_query_c *q, const int64_t *k, const int64_t *x, const int64_t *v, size_t n);
int tessera_c_add_y_i64(tessera_query_c *q, const int64_t *k, const int64_t *y, const int64_t *w, size_t n);

tessera_dict_c *tessera_dict_new(void);
int64_t tessera_dict_code(tessera_dict_c *d, const char *s, size_t len);
void tessera_dict_free(tessera_dict_c *d);
size_t tessera_dict_size(const tessera_dict_c *d);
const char *tessera_dict_str(const tessera_dict_c *d, int64_t c, size_t *len);
int tessera_dict_set_order(tessera_dict_c *d, const int64_t *rank, size_t n);
void tessera_c_set_xdict(tessera_query_c *q, tessera_dict_c *d);
const char *tessera_c_xstr(const tessera_query_c *q, int64_t x, size_t *len);
void tessera_c_set_ydict(tessera_query_c *q, tessera_dict_c *d);
const char *tessera_c_ystr(const tessera_query_c *q, int64_t y, size_t *len);

void tessera_c_set_memory(tessera_query_c *q, size_t out_budget, const char *spill_dir);
void tessera_c_set_spill_limit(tessera_query_c *q, uint64_t bytes);
void tessera_c_set_stop(tessera_query_c *q, int (*should_stop)(void *), void *ctx);
void tessera_c_cancel(tessera_query_c *q);
size_t tessera_c_xstrings(const tessera_query_c *q, char *bytes, size_t bytes_cap, int64_t *offsets, size_t d_cap,
                          size_t *bytes_out);
size_t tessera_c_ystrings(const tessera_query_c *q, char *bytes, size_t bytes_cap, int64_t *offsets, size_t d_cap,
                          size_t *bytes_out);
void tessera_c_set_keep_threads(tessera_query_c *q, int keep);
void tessera_c_set_similarity(tessera_query_c *q, int measure, double min_sim);
void tessera_c_set_distinct_keys(tessera_query_c *q, int on);
void tessera_c_set_many(tessera_query_c *q, size_t n_sums, int pair_op);
int tessera_c_add_many(tessera_query_c *q, int second_input, const int64_t *k, const int64_t *x, const double *values,
                       size_t n);
size_t tessera_c_next_many(tessera_query_c *q, int64_t *x0, int64_t *x1, int64_t *count, double *sums, size_t cap);
void tessera_c_set_many_int(tessera_query_c *q, size_t sum, int on);
void tessera_c_set_many_op(tessera_query_c *q, size_t sum, int op);
void tessera_c_set_many_combine(tessera_query_c *q, size_t sum, int how);
void tessera_c_set_many_distinct(tessera_query_c *q, size_t sum, int of);
void tessera_c_set_many_dict(tessera_query_c *q, size_t sum, tessera_dict_c *d, int of);
const char *tessera_c_many_str(const tessera_query_c *q, size_t sum, int64_t code, size_t *len);
void tessera_c_set_many_outer(tessera_query_c *q, int64_t group, uint64_t nulls);
void tessera_c_set_many_outer_values(tessera_query_c *q, const double *values, const int64_t *ivalues);
void tessera_c_set_many_row_errors(tessera_query_c *q, int on);
#define TESSERA_C_ROW_ERROR_MARK 0x8000000000000000ull
int tessera_c_add_many_null_key(tessera_query_c *q, const int64_t *x, const double *values, const int64_t *ivalues,
                                const uint64_t *nulls, size_t n);
#define TESSERA_C_MAX_ROW_FILTERS 4
void tessera_c_set_many_row_filter(tessera_query_c *q, int op);
void tessera_c_set_many_row_filters(tessera_query_c *q, const int *ops, size_t nops);
size_t tessera_c_many_row_filters(const tessera_query_c *q);
int tessera_c_add_many_filter(tessera_query_c *q, int second_input, const int64_t *f, size_t n);
int tessera_c_add_many2(tessera_query_c *q, int second_input, const int64_t *k, const int64_t *x, const double *values,
                        const int64_t *ivalues, const uint64_t *nulls, size_t n);
size_t tessera_c_next_many2(tessera_query_c *q, int64_t *x0, int64_t *x1, int64_t *count, double *sums, int64_t *isums,
                            uint64_t *nulls, size_t cap);
int tessera_c_many_overflow(const tessera_query_c *q, size_t sum, int product_bits, int sum_bits);
void tessera_c_set_group_top(tessera_query_c *q, int64_t k, int of);
void tessera_c_set_two(tessera_query_c *q, int on);
void tessera_c_set_pair_filter(tessera_query_c *q, int (*pass)(void *ctx, int64_t a, int64_t b), void *ctx,
                               int product_bits);
void tessera_c_set_float_errors(tessera_query_c *q, int on);
void tessera_c_set_float_accum(tessera_query_c *q, int on);
void tessera_c_set_many_accum(tessera_query_c *q, size_t sum, int on);
int tessera_c_float_errors(const tessera_query_c *q);
#define TESSERA_C_ROW_VALUE_OVERFLOW 0x7ff8000000000001ull
#define TESSERA_C_ROW_VALUE_UNDERFLOW 0x7ff8000000000002ull
void tessera_c_set_sum_limit(tessera_query_c *q, double limit);

int tessera_c_run(tessera_query_c *q, int mode, int col0_smaller, uint64_t min_value, int64_t topk, int threads,
                  int64_t frontier, int verbose, char *err, size_t errlen);
int tessera_c_next(tessera_query_c *q, int64_t *x0, int64_t *x1, int64_t *vi, double *vd, int *general);
size_t tessera_c_next_batch(tessera_query_c *q, int64_t *x0, int64_t *x1, int64_t *vi, double *vd, size_t cap);
int tessera_c_general(const tessera_query_c *q);
size_t tessera_c_next_batch2(tessera_query_c *q, int64_t *x0, int64_t *x1, int64_t *count, int64_t *hi, uint64_t *lo,
                             double *vd, size_t cap);
int tessera_c_general2(const tessera_query_c *q);
int tessera_c_wide(const tessera_query_c *q);
size_t tessera_c_next_batch128(tessera_query_c *q, int64_t *x0, int64_t *x1, int64_t *hi, uint64_t *lo, size_t cap);
int tessera_c_overflow(const tessera_query_c *q, int product_bits, int sum_bits);
int tessera_c_stat(int op, int64_t n, const int64_t *s, double *value);
void tessera_c_rewind(tessera_query_c *q);
void tessera_c_free(tessera_query_c *q);

#ifdef __cplusplus
}
#endif
#endif
