#include "postgres.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <unistd.h>

#include "access/stratnum.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/pg_aggregate.h"
#include "access/attmap.h"
#include "access/sysattr.h"
#include "catalog/pg_inherits.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_class.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_type.h"
#include "common/file_utils.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "commands/tablespace.h"
#include "executor/executor.h"
#include "portability/instr_time.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/pathnodes.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/planner.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "storage/fd.h"
#include "storage/lmgr.h"
#include "funcapi.h"
#include "lib/stringinfo.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/rls.h"
#include "utils/selfuncs.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/plancache.h"
#include "utils/pg_locale.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/varlena.h"

#include "tessera_c.h"

PG_MODULE_MAGIC;

#define TESSERA_COST_STARTUP_DEFAULT 140.0
#define TESSERA_COST_ROW_DEFAULT 0.0
#define TESSERA_COST_PAIR_DEFAULT 0.0
#define TESSERA_COST_GROUP_DEFAULT 0.375

void _PG_init(void);

static bool tessera_enabled = true;
static int tessera_threads = 0;

static int
query_threads(int requested)
{
	return requested > 0 ? requested : max_parallel_workers_per_gather + 1;
}
static int tessera_frontier = -1;
static bool tessera_verbose = false;
static double tessera_cost_startup = TESSERA_COST_STARTUP_DEFAULT;
static double tessera_cost_row = TESSERA_COST_ROW_DEFAULT;
static double tessera_cost_pair = TESSERA_COST_PAIR_DEFAULT;
static double tessera_cost_group = TESSERA_COST_GROUP_DEFAULT;
static bool tessera_force = false;
static double tessera_min_expansion = 0;
static double tessera_min_expansion_cross = 0;
static create_upper_paths_hook_type prev_upper_hook = NULL;

enum {
	P_RELID, P_KATT, P_XATT, P_VATT, P_KTYPE, P_XTYPE, P_VTYPE, P_MODE, P_COL0_SMALLER, P_AGGTYPE, P_MINVAL,
	P_DISTINCT, P_TOPK,
	P_XCOLL,
	P_CROSS, P_RELID2, P_KATT2, P_XATT2, P_VATT2, P_KTYPE2, P_XTYPE2, P_VTYPE2,
	P_GROUP_TOPK, P_GROUP_OF, P_NPARAM
};

#define TESSERA_MAXSUMS 16
#define TESSERA_MAXFACTORS 4

typedef struct TesseraMatch {
	int64 p[P_NPARAM];
	Aggref *agg;
	int va;
	int vb;
} TesseraMatch;

static Var *as_var(Node *n) {
	while (n && IsA(n, RelabelType)) {
		n = (Node *)((RelabelType *)n)->arg;
	}
	if (n && IsA(n, Var) && ((Var *)n)->varlevelsup == 0 && ((Var *)n)->varattno > 0) {
		return (Var *)n;
	}
	return NULL;
}

static int64 datum_int(Datum d, Oid t);
static void order_dict(tessera_dict_c *d, Oid coll);

static bool att_not_null_one(Oid relid, AttrNumber att) {
	Relation r = table_open(relid, NoLock);
	TupleDesc d = RelationGetDescr(r);
	bool nn = att > 0 && att <= d->natts && !TupleDescAttr(d, att - 1)->attisdropped &&
	          TupleDescAttr(d, att - 1)->attgenerated != ATTRIBUTE_GENERATED_VIRTUAL &&
	          TupleDescCompactAttr(d, att - 1)->attnullability == ATTNULLABLE_VALID;
	table_close(r, NoLock);
	return nn;
}

static bool att_not_null(Oid relid, AttrNumber att) {
	if (!OidIsValid(relid)) {
		return false;
	}
	if (!att_not_null_one(relid, att)) {
		return false;
	}
	if (!has_subclass(relid)) {
		return true;
	}
	char *name = get_attname(relid, att, true);
	if (!name) {
		return false;
	}
	ListCell *lc;
	foreach (lc, find_all_inheritors(relid, AccessShareLock, NULL)) {
		const Oid child = lfirst_oid(lc);
		if (child != relid && !att_not_null_one(child, get_attnum(child, name))) {
			return false;
		}
	}
	return true;
}

static const char *catalog_opname(Oid opno) {
	HeapTuple tup = SearchSysCache1(OPEROID, ObjectIdGetDatum(opno));
	if (!HeapTupleIsValid(tup)) {
		return NULL;
	}
	Form_pg_operator f = (Form_pg_operator)GETSTRUCT(tup);
	const char *name = f->oprnamespace == PG_CATALOG_NAMESPACE ? pstrdup(NameStr(f->oprname)) : NULL;
	ReleaseSysCache(tup);
	return name;
}

static bool int_type(Oid t) {
	return t == INT2OID || t == INT4OID || t == INT8OID;
}

static bool str_type(Oid t) {
	return t == TEXTOID || t == VARCHAROID;
}

static bool text_type(Oid t) {
	return t == NUMERICOID || t == BOOLOID || t == UUIDOID;
}

static bool text_key_ok(Oid t, int32 typmod) {
	return text_type(t) && (t != NUMERICOID || typmod >= (int32)VARHDRSZ);
}

static bool bytes_type(Oid t) {
	return str_type(t) || text_type(t);
}

static void value_bytes(Datum d, Oid t, const char **p, uint32 *len) {
	if (str_type(t)) {
		text *v = DatumGetTextPP(d);
		*p = VARDATA_ANY(v);
		*len = VARSIZE_ANY_EXHDR(v);
		return;
	}
	Oid out;
	bool varlena;
	getTypeOutputInfo(t, &out, &varlena);
	*p = OidOutputFunctionCall(out, d);
	*len = (uint32)strlen(*p);
}

static bool numeric_typmod(int32 typmod, int *prec, int *scale);

static Var *cast_var(Node *n, bool *cast) {
	*cast = false;
	if (n && IsA(n, FuncExpr) && ((FuncExpr *)n)->funcresulttype == FLOAT8OID && list_length(((FuncExpr *)n)->args) == 1 &&
	    get_func_namespace(((FuncExpr *)n)->funcid) == PG_CATALOG_NAMESPACE) {
		const char *name = get_func_name(((FuncExpr *)n)->funcid);
		Var *v = as_var((Node *)linitial(((FuncExpr *)n)->args));
		int p, sc;
		if (v && name && !strcmp(name, "float8") &&
		    (int_type(v->vartype) ||
		     (v->vartype == NUMERICOID && numeric_typmod(v->vartypmod, &p, &sc) && p <= 18))) {
			*cast = true;
			return v;
		}
		return NULL;
	}
	return as_var(n);
}

static bool temporal_type(Oid t) {
	return t == DATEOID || t == TIMESTAMPOID || t == TIMESTAMPTZOID;
}

static int dec_scale1(const Var *v) {
	int p, sc;
	return v && v->vartype == NUMERICOID && numeric_typmod(v->vartypmod, &p, &sc) && p <= 18 && sc >= 0 && sc <= p ? sc + 1 : 0;
}

static bool key_ok(Oid t, Oid coll) {
	return int_type(t) || temporal_type(t) || (str_type(t) && OidIsValid(coll) && get_collation_isdeterministic(coll));
}

static bool keys_compatible(Oid a, Oid b) {
	return (int_type(a) && int_type(b)) || (str_type(a) && str_type(b)) || (temporal_type(a) && a == b);
}

static bool binop_cross(Node *n, int vx, int vy, const char **op, Var **x, Var **y, Oid *coll) {
	if (!IsA(n, OpExpr) || list_length(((OpExpr *)n)->args) != 2) {
		return false;
	}
	OpExpr *o = (OpExpr *)n;
	Var *l = as_var(linitial(o->args)), *r = as_var(lsecond(o->args));
	if (!l || !r || !((l->varno == vx && r->varno == vy) || (l->varno == vy && r->varno == vx))) {
		return false;
	}
	*op = catalog_opname(o->opno);
	*x = l->varno == vx ? l : r;
	*y = l->varno == vx ? r : l;
	*coll = o->inputcollid;
	return *op != NULL;
}

static bool binop_sides(Node *n, Relids sx, Relids sy, const char **op, Var **x, Var **y, Oid *coll) {
	if (!IsA(n, OpExpr) || list_length(((OpExpr *)n)->args) != 2) {
		return false;
	}
	OpExpr *o = (OpExpr *)n;
	Var *l = as_var(linitial(o->args)), *r = as_var(lsecond(o->args));
	if (!l || !r) {
		return false;
	}
	const bool lx = bms_is_member(l->varno, sx), ly = bms_is_member(l->varno, sy);
	const bool rx = bms_is_member(r->varno, sx), ry = bms_is_member(r->varno, sy);
	if (!((lx && ry) || (ly && rx))) {
		return false;
	}
	*op = catalog_opname(o->opno);
	*x = lx ? l : r;
	*y = lx ? r : l;
	*coll = o->inputcollid;
	return *op != NULL;
}

static bool binop_vars(Node *n, int va, int vb, const char **op, Var **left, Var **right, Oid *coll) {
	if (!IsA(n, OpExpr) || list_length(((OpExpr *)n)->args) != 2) {
		return false;
	}
	OpExpr *o = (OpExpr *)n;
	Var *l = as_var(linitial(o->args)), *r = as_var(lsecond(o->args));
	if (!l || !r || l->varattno != r->varattno || !((l->varno == va && r->varno == vb) || (l->varno == vb && r->varno == va))) {
		return false;
	}
	*op = catalog_opname(o->opno);
	*left = l;
	*right = r;
	*coll = o->inputcollid;
	return *op != NULL;
}

static bool match_cross(PlannerInfo *root, TesseraMatch *m, Var *g0, Var *g1, List *tl);
static bool match_agg(PlannerInfo *root, TesseraMatch *m, int va, int vb, Var *g0, Var *g1, List *tl);

static List *group_tlist(Query *parse, RelOptInfo *output_rel) {
	if (!parse->hasWindowFuncs) {
		return parse->targetList;
	}
	List *tl = NIL;
	int resno = 1;
	ListCell *lc;
	foreach (lc, output_rel->reltarget->exprs) {
		tl = lappend(tl, makeTargetEntry((Expr *)lfirst(lc), (AttrNumber)resno++, NULL, false));
	}
	return tl;
}

static Node *join_input(Node *n, List **quals) {
	while (IsA(n, FromExpr) && list_length(((FromExpr *)n)->fromlist) == 1) {
		*quals = list_concat_copy((List *)((FromExpr *)n)->quals, *quals);
		n = (Node *)linitial(((FromExpr *)n)->fromlist);
	}
	return n;
}

static bool join_inputs_outer(Query *parse, int *va, int *vb, List **quals, int *pad, List **on) {
	List *from = parse->jointree->fromlist;
	*quals = (List *)parse->jointree->quals;
	Node *a = NULL, *b = NULL;
	JoinType jt = JOIN_INNER;
	if (pad) {
		*pad = 0;
		*on = NIL;
	}
	if (list_length(from) == 1) {
		Node *n = join_input((Node *)linitial(from), quals);
		if (IsA(n, FromExpr) && list_length(((FromExpr *)n)->fromlist) == 2) {
			*quals = list_concat_copy((List *)((FromExpr *)n)->quals, *quals);
			from = ((FromExpr *)n)->fromlist;
		} else if (IsA(n, JoinExpr) && ((JoinExpr *)n)->jointype == JOIN_INNER) {
			*quals = list_concat_copy((List *)((JoinExpr *)n)->quals, *quals);
			a = ((JoinExpr *)n)->larg;
			b = ((JoinExpr *)n)->rarg;
		} else if (pad && IsA(n, JoinExpr) &&
		           (((JoinExpr *)n)->jointype == JOIN_LEFT || ((JoinExpr *)n)->jointype == JOIN_RIGHT)) {
			jt = ((JoinExpr *)n)->jointype;
			*on = list_copy((List *)((JoinExpr *)n)->quals);
			a = ((JoinExpr *)n)->larg;
			b = ((JoinExpr *)n)->rarg;
		} else {
			return false;
		}
	}
	if (!a) {
		if (list_length(from) != 2) {
			return false;
		}
		a = (Node *)linitial(from);
		b = (Node *)lsecond(from);
	}
	a = join_input(a, jt == JOIN_RIGHT ? on : quals);
	b = join_input(b, jt == JOIN_LEFT ? on : quals);
	if (!IsA(a, RangeTblRef) || !IsA(b, RangeTblRef)) {
		return false;
	}
	*va = ((RangeTblRef *)a)->rtindex;
	*vb = ((RangeTblRef *)b)->rtindex;
	if (jt != JOIN_INNER) {
		*pad = jt == JOIN_LEFT ? *vb : *va;
	}
	return true;
}

static bool join_inputs(Query *parse, int *va, int *vb, List **quals) {
	return join_inputs_outer(parse, va, vb, quals, NULL, NULL);
}

static bool match_query(PlannerInfo *root, UpperRelationKind stage, RelOptInfo *output_rel, TesseraMatch *m) {
	Query *parse = root->parse;
	int va, vb;
	List *quals;
	const bool distinct_form = parse->groupClause == NIL && list_length(parse->distinctClause) == 2 &&
	                           !parse->hasDistinctOn && !parse->hasAggs && !parse->havingQual;
	List *gc = distinct_form ? parse->distinctClause : parse->groupClause;
	if (stage != (distinct_form ? UPPERREL_DISTINCT : UPPERREL_GROUP_AGG) || parse->commandType != CMD_SELECT ||
	    parse->setOperations || parse->groupingSets || (parse->hasWindowFuncs && distinct_form) || parse->hasTargetSRFs ||
	    (parse->distinctClause && !distinct_form) || parse->hasSubLinks || list_length(gc) != 2 ||
	    !join_inputs(parse, &va, &vb, &quals)) {
		return false;
	}
	RangeTblEntry *ra = rt_fetch(va, parse->rtable), *rb = rt_fetch(vb, parse->rtable);
	if (ra->rtekind != RTE_RELATION || rb->rtekind != RTE_RELATION || ra->relkind != RELKIND_RELATION ||
	    rb->relkind != RELKIND_RELATION || ra->tablesample || rb->tablesample || has_subclass(ra->relid) ||
	    has_subclass(rb->relid)) {
		return false;
	}
	if (parse->hasRowSecurity || ra->securityQuals || rb->securityQuals ||
	    check_enable_rls(ra->relid, InvalidOid, true) != RLS_NONE ||
	    check_enable_rls(rb->relid, InvalidOid, true) != RLS_NONE) {
		return false;
	}
	memset(m, 0, sizeof *m);
	m->p[P_RELID] = ra->relid;
	m->va = va;
	m->vb = vb;
	Var *g0 = as_var((Node *)get_sortgroupclause_expr(linitial_node(SortGroupClause, gc), parse->targetList));
	Var *g1 = as_var((Node *)get_sortgroupclause_expr(lsecond_node(SortGroupClause, gc), parse->targetList));
	if (!g0 || !g1 || g0->varno == g1->varno ||
	    !((g0->varno == va || g0->varno == vb) && (g1->varno == va || g1->varno == vb))) {
		return false;
	}
	for (int i = 0; i < 2; i++) {
		Node *e = (Node *)get_sortgroupclause_expr(list_nth_node(SortGroupClause, gc, i), parse->targetList);
		Oid c = exprCollation(e);
		if (str_type(exprType(e)) && !(OidIsValid(c) && get_collation_isdeterministic(c))) {
			return false;
		}
	}
	if (ra->relid != rb->relid || g0->varattno != g1->varattno) {
		return match_cross(root, m, g0, g1, group_tlist(parse, output_rel));
	}
	if (!key_ok(g0->vartype, g0->varcollid)) {
		return false;
	}
	m->p[P_XATT] = g0->varattno;
	m->p[P_XTYPE] = g0->vartype;
	bool have_eq = false, have_cmp = false;
	ListCell *lc;
	foreach (lc, quals) {
		const char *op;
		Var *l, *r;
		Oid coll;
		if (!binop_vars((Node *)lfirst(lc), va, vb, &op, &l, &r, &coll)) {
			return false;
		}
		if (strcmp(op, "=") == 0 && !have_eq && l->varattno != m->p[P_XATT] && key_ok(l->vartype, coll)) {
			m->p[P_KATT] = l->varattno;
			m->p[P_KTYPE] = l->vartype;
			have_eq = true;
		} else if (!have_cmp && l->varattno == m->p[P_XATT] &&
		           (strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 || strcmp(op, ">") == 0 || strcmp(op, ">=") == 0) &&
		           (!str_type(l->vartype) || (OidIsValid(coll) && get_collation_isdeterministic(coll)))) {
			bool lt = op[0] == '<';
			m->p[P_XCOLL] = str_type(l->vartype) && !pg_newlocale_from_collation(coll)->collate_is_c ? coll : 0;
			m->p[P_MODE] = op[1] == '=' ? 2 : 1;
			int smaller = lt ? l->varno : r->varno;
			m->p[P_COL0_SMALLER] = smaller == va;
			have_cmp = true;
		} else if (!have_cmp && l->varattno == m->p[P_XATT] && strcmp(op, "<>") == 0 && key_ok(l->vartype, coll)) {
			m->p[P_MODE] = 3;
			have_cmp = true;
		} else {
			return false;
		}
	}
	if (!have_eq) {
		return false;
	}
	if (!att_not_null(ra->relid, (AttrNumber)m->p[P_XATT])) {
		return false;
	}
	return match_agg(root, m, va, vb, g0, g1, group_tlist(parse, output_rel));
}

typedef struct HavingRefs {
	Aggref *agg;
	Var *g0, *g1;
	bool ok;
} HavingRefs;

static bool having_refs_walker(Node *n, HavingRefs *h) {
	if (!n) {
		return false;
	}
	if (IsA(n, Aggref)) {
		if (!equal(n, h->agg)) {
			h->ok = false;
		}
		return false;
	}
	if (IsA(n, Var)) {
		Var *v = (Var *)n;
		if (!(v->varlevelsup == 0 && (equal(v, h->g0) || equal(v, h->g1)))) {
			h->ok = false;
		}
		return false;
	}
	if (IsA(n, SubLink) || IsA(n, SubPlan) || IsA(n, Param)) {
		h->ok = false;
		return false;
	}
	return expression_tree_walker(n, having_refs_walker, (void *)h);
}

static bool count_all(TesseraMatch *m, bool cross, Aggref *a) {
	if (list_length(a->args) != 1) {
		return false;
	}
	Node *e = (Node *)linitial_node(TargetEntry, a->args)->expr;
	if (IsA(e, Const)) {
		return !((Const *)e)->constisnull;
	}
	Var *v = as_var(e);
	if (!v || v->varlevelsup != 0) {
		return false;
	}
	Oid rel = cross && v->varno != m->va ? (Oid)m->p[P_RELID2] : (Oid)m->p[P_RELID];
	return att_not_null(rel, v->varattno);
}

static bool plain_condition(Node *q) {
	if (IsA(q, BoolExpr)) {
		ListCell *lc;
		foreach (lc, ((BoolExpr *)q)->args) {
			if (!plain_condition((Node *)lfirst(lc))) {
				return false;
			}
		}
		return true;
	}
	if (!IsA(q, OpExpr) || list_length(((OpExpr *)q)->args) != 2) {
		return false;
	}
	const char *op = catalog_opname(((OpExpr *)q)->opno);
	if (!op || (strcmp(op, "<") != 0 && strcmp(op, "<=") != 0 && strcmp(op, ">") != 0 && strcmp(op, ">=") != 0 &&
	            strcmp(op, "=") != 0 && strcmp(op, "<>") != 0)) {
		return false;
	}
	ListCell *lc;
	foreach (lc, ((OpExpr *)q)->args) {
		Node *e = (Node *)lfirst(lc);
		if (!as_var(e) && !IsA(e, Aggref) && !IsA(e, Const)) {
			return false;
		}
	}
	return true;
}

static void having_prune(List *having, TesseraMatch *m) {
	ListCell *lc;
	foreach (lc, having) {
		if (!plain_condition((Node *)lfirst(lc))) {
			return;
		}
	}
	foreach (lc, having) {
		Node *q = (Node *)lfirst(lc);
		if (!IsA(q, OpExpr) || list_length(((OpExpr *)q)->args) != 2) {
			continue;
		}
		OpExpr *o = (OpExpr *)q;
		const char *op = catalog_opname(o->opno);
		Node *l = linitial(o->args), *r = lsecond(o->args);
		bool flip = false;
		if (!equal(l, m->agg)) {
			Node *t = l;
			l = r;
			r = t;
			flip = true;
		}
		if (!op || !equal(l, m->agg) || !IsA(r, Const) || ((Const *)r)->constisnull) {
			continue;
		}
		const bool ge = strcmp(op, flip ? "<=" : ">=") == 0, gt = strcmp(op, flip ? "<" : ">") == 0;
		Const *c = (Const *)r;
		int64 lo;
		if (int_type(c->consttype)) {
			const int64 v = c->consttype == INT8OID ? DatumGetInt64(c->constvalue)
			                : c->consttype == INT4OID ? DatumGetInt32(c->constvalue)
			                                          : DatumGetInt16(c->constvalue);
			if (int_type(exprType((Node *)m->agg))) {
				lo = gt && v < PG_INT64_MAX ? v + 1 : v;
			} else if (v < ((int64)1 << 53)) {
				lo = v;
			} else {
				continue;
			}
		} else if (c->consttype == FLOAT8OID || c->consttype == FLOAT4OID) {
			const double v = c->consttype == FLOAT8OID ? DatumGetFloat8(c->constvalue) : DatumGetFloat4(c->constvalue);
			if (!(v >= 1 && v < 0x1p53)) {
				continue;
			}
			lo = (int64)floor(v);
		} else {
			continue;
		}
		if ((ge || gt) && lo > m->p[P_MINVAL]) {
			m->p[P_MINVAL] = lo;
		}
	}
}

static bool lower_bound_of(Node *q, Node *agg) {
	if (!IsA(q, OpExpr) || list_length(((OpExpr *)q)->args) != 2) {
		return false;
	}
	const char *op = catalog_opname(((OpExpr *)q)->opno);
	Node *l = linitial(((OpExpr *)q)->args), *r = lsecond(((OpExpr *)q)->args);
	const bool flip = !equal(l, agg);
	if (flip) {
		Node *t = l;
		l = r;
		r = t;
	}
	return op && equal(l, agg) && IsA(r, Const) && !((Const *)r)->constisnull &&
	       (strcmp(op, flip ? "<=" : ">=") == 0 || strcmp(op, flip ? "<" : ">") == 0);
}

static bool plain_targets(Query *parse) {
	ListCell *lc;
	foreach (lc, parse->targetList) {
		TargetEntry *te = lfirst_node(TargetEntry, lc);
		if (!as_var((Node *)te->expr) && !IsA(te->expr, Aggref) && !IsA(te->expr, Const) && !IsA(te->expr, WindowFunc) &&
		    !(te->ressortgroupref && get_sortgroupref_clause_noerr(te->ressortgroupref, parse->groupClause))) {
			return false;
		}
	}
	return true;
}

static int64 rank_limit(Query *parse, Node *agg, List **partition) {
	if (!parse->hasWindowFuncs || list_length(parse->windowClause) != 1 || !plain_targets(parse)) {
		return -1;
	}
	WindowClause *wc = linitial_node(WindowClause, parse->windowClause);
	WindowFuncLists *wl = find_window_functions((Node *)parse->targetList, wc->winref);
	if (wl->numWindowFuncs != 1 || wc->orderClause == NIL || wc->partitionClause == NIL) {
		return -1;
	}
	WindowFunc *wf = linitial_node(WindowFunc, wl->windowFuncs[wc->winref]);
	if ((wf->winfnoid != 3100 && wf->winfnoid != 3101) || wf->aggfilter || wf->runCondition == NIL) {
		return -1;
	}
	ListCell *lc;
	foreach (lc, (List *)parse->havingQual) {
		if (!lower_bound_of((Node *)lfirst(lc), agg)) {
			return -1;
		}
	}
	SortGroupClause *sc = linitial_node(SortGroupClause, wc->orderClause);
	Oid opfamily, opcintype;
	CompareType cmp;
	if (!equal(get_sortgroupclause_expr(sc, parse->targetList), agg) ||
	    !get_ordering_op_properties(sc->sortop, &opfamily, &opcintype, &cmp) || cmp != COMPARE_GT) {
		return -1;
	}
	int64 k = -1;
	foreach (lc, wf->runCondition) {
		WindowFuncRunCondition *rc = lfirst_node(WindowFuncRunCondition, lc);
		if (!IsA(rc->arg, Const) || ((Const *)rc->arg)->constisnull ||
		    (((Const *)rc->arg)->consttype != INT8OID && ((Const *)rc->arg)->consttype != INT4OID)) {
			continue;
		}
		const int64 c = ((Const *)rc->arg)->consttype == INT8OID ? DatumGetInt64(((Const *)rc->arg)->constvalue)
		                                                         : (int64)DatumGetInt32(((Const *)rc->arg)->constvalue);
		List *interp = get_op_index_interpretation(rc->opno);
		if (interp == NIL) {
			continue;
		}
		CompareType t = ((OpIndexInterpretation *)linitial(interp))->cmptype;
		if (!rc->wfunc_left) {
			t = t == COMPARE_GE ? COMPARE_LE : t == COMPARE_GT ? COMPARE_LT : COMPARE_INVALID;
		}
		const int64 lim = t == COMPARE_LE ? c : t == COMPARE_LT ? c - 1 : -1;
		if (lim >= 1 && (k < 0 || lim < k)) {
			k = lim;
		}
	}
	if (k > 0) {
		*partition = wc->partitionClause;
	}
	return k;
}

static void limit_prune(Query *parse, TesseraMatch *m) {
	ListCell *lh;
	if (!plain_targets(parse)) {
		return;
	}
	foreach (lh, (List *)parse->havingQual) {
		if (!lower_bound_of((Node *)lfirst(lh), (Node *)m->agg)) {
			return;
		}
	}
	if (m->agg && parse->sortClause && parse->limitCount && IsA(parse->limitCount, Const) &&
	    !((Const *)parse->limitCount)->constisnull && ((Const *)parse->limitCount)->consttype == INT8OID) {
		SortGroupClause *sc = linitial_node(SortGroupClause, parse->sortClause);
		Node *se = (Node *)get_sortgroupclause_expr(sc, parse->targetList);
		Oid opfamily, opcintype;
		CompareType cmp;
		const int64 n = DatumGetInt64(((Const *)parse->limitCount)->constvalue);
		int64 off = 0;
		bool ok = equal(se, m->agg) && get_ordering_op_properties(sc->sortop, &opfamily, &opcintype, &cmp) &&
		          cmp == COMPARE_GT;
		if (parse->limitOffset) {
			Const *oc = IsA(parse->limitOffset, Const) ? (Const *)parse->limitOffset : NULL;
			ok = ok && oc && !oc->constisnull && oc->consttype == INT8OID;
			off = ok ? DatumGetInt64(oc->constvalue) : 0;
		}
		if (ok && n > 0 && off >= 0 && n <= PG_INT64_MAX - off) {
			m->p[P_TOPK] = n + off;
		}
	}
}

static bool match_agg(PlannerInfo *root, TesseraMatch *m, int va, int vb, Var *g0, Var *g1, List *tl) {
	Query *parse = root->parse;
	const bool cross = m->p[P_CROSS] != 0;
	ListCell *lc;
	foreach (lc, tl) {
		TargetEntry *te = lfirst_node(TargetEntry, lc);
		if (te->resjunk) {
			continue;
		}
		if (as_var((Node *)te->expr) && (equal(as_var((Node *)te->expr), g0) || equal(as_var((Node *)te->expr), g1))) {
			continue;
		}
		if (!IsA(te->expr, Aggref) || m->agg) {
			return false;
		}
		Aggref *a = (Aggref *)te->expr;
		if (a->aggorder || a->aggfilter || a->aggkind != AGGKIND_NORMAL || a->agglevelsup != 0) {
			return false;
		}
		char *fn = get_func_namespace(a->aggfnoid) == PG_CATALOG_NAMESPACE ? get_func_name(a->aggfnoid) : NULL;
		if (a->aggdistinct) {
			Var *dv = list_length(a->args) == 1 ? as_var((Node *)linitial_node(TargetEntry, a->args)->expr) : NULL;
			if (!fn || strcmp(fn, "count") != 0 || !dv || list_length(a->aggdistinct) != 1 ||
			    !((dv->varno == va && dv->varattno == m->p[P_KATT]) ||
			      (dv->varno == vb && dv->varattno == (cross ? m->p[P_KATT2] : m->p[P_KATT])))) {
				return false;
			}
			m->p[P_VATT] = 0;
			m->p[P_DISTINCT] = 1;
		} else if (fn && strcmp(fn, "count") == 0 && (a->aggstar || count_all(m, cross, a))) {
			m->p[P_VATT] = 0;
		} else if (fn && strcmp(fn, "sum") == 0 && list_length(a->args) == 1) {
			const char *op;
			Var *l, *r;
			Oid coll;
			Node *e = (Node *)linitial_node(TargetEntry, a->args)->expr;
			if (cross) {
				if (!binop_cross(e, va, vb, &op, &l, &r, &coll) || strcmp(op, "*") != 0 ||
				    !(int_type(l->vartype) || l->vartype == FLOAT8OID || l->vartype == FLOAT4OID) ||
				    !(int_type(r->vartype) || r->vartype == FLOAT8OID || r->vartype == FLOAT4OID) ||
				    !att_not_null((Oid)m->p[P_RELID], l->varattno) || !att_not_null((Oid)m->p[P_RELID2], r->varattno)) {
					return false;
				}
				m->p[P_VATT2] = r->varattno;
				m->p[P_VTYPE2] = r->vartype;
			} else if (!binop_vars(e, va, vb, &op, &l, &r, &coll) || strcmp(op, "*") != 0 ||
			           l->varattno == m->p[P_KATT] ||
			           !(int_type(l->vartype) || l->vartype == FLOAT8OID || l->vartype == FLOAT4OID) ||
			           !att_not_null((Oid)m->p[P_RELID], l->varattno)) {
				return false;
			}
			m->p[P_VATT] = l->varattno;
			m->p[P_VTYPE] = l->vartype;
		} else {
			return false;
		}
		if (a->aggtype != INT8OID && a->aggtype != FLOAT8OID && a->aggtype != NUMERICOID) {
			return false;
		}
		m->p[P_AGGTYPE] = a->aggtype;
		m->agg = a;
	}
	foreach (lc, tl) {
		TargetEntry *te = lfirst_node(TargetEntry, lc);
		if (!te->resjunk) {
			continue;
		}
		Var *v = as_var((Node *)te->expr);
		if (v && (equal(v, g0) || equal(v, g1))) {
			continue;
		}
		if (!m->agg || !IsA(te->expr, Aggref) || !equal(te->expr, m->agg)) {
			return false;
		}
	}
	List *having = (List *)parse->havingQual;
	if (having) {
		HavingRefs hr = {m->agg, g0, g1, true};
		if (!m->agg || having_refs_walker((Node *)having, &hr) || !hr.ok) {
			return false;
		}
		having_prune(having, m);
	}
	if (!parse->hasWindowFuncs) {
		limit_prune(parse, m);
	} else if (m->agg) {
		List *part = NIL;
		const int64 k = rank_limit(parse, (Node *)m->agg, &part);
		if (k > 0 && list_length(part) == 1) {
			Var *pv = as_var((Node *)get_sortgroupclause_expr(linitial_node(SortGroupClause, part), parse->targetList));
			if (pv && (equal(pv, g0) || equal(pv, g1))) {
				const bool first = pv->varno == va;
				m->p[P_GROUP_TOPK] = k;
				m->p[P_GROUP_OF] = m->p[P_CROSS] ? (first ? 3 : 4)
				                   : m->p[P_MODE] == 0 || m->p[P_MODE] == 3 ? 0
				                   : first == (m->p[P_COL0_SMALLER] != 0)   ? 1
				                                                            : 2;
			}
		}
	}
	return true;
}

static bool match_cross(PlannerInfo *root, TesseraMatch *m, Var *g0, Var *g1, List *tl) {
	Query *parse = root->parse;
	const int vx = g0->varno, vy = g1->varno;
	RangeTblEntry *rx = rt_fetch(vx, parse->rtable), *ry = rt_fetch(vy, parse->rtable);
	if (!key_ok(g0->vartype, g0->varcollid) || !key_ok(g1->vartype, g1->varcollid)) {
		return false;
	}
	m->va = vx;
	m->vb = vy;
	m->p[P_CROSS] = 1;
	m->p[P_RELID] = rx->relid;
	m->p[P_XATT] = g0->varattno;
	m->p[P_XTYPE] = g0->vartype;
	m->p[P_RELID2] = ry->relid;
	m->p[P_XATT2] = g1->varattno;
	m->p[P_XTYPE2] = g1->vartype;
	int ja, jb;
	List *quals;
	if (!join_inputs(parse, &ja, &jb, &quals)) {
		return false;
	}
	const char *op;
	Var *kx, *ky;
	Oid coll;
	if (list_length(quals) != 1 || !binop_cross((Node *)linitial(quals), vx, vy, &op, &kx, &ky, &coll) ||
	    strcmp(op, "=") != 0 || !key_ok(kx->vartype, coll) || !key_ok(ky->vartype, coll) ||
	    !keys_compatible(kx->vartype, ky->vartype)) {
		return false;
	}
	m->p[P_KATT] = kx->varattno;
	m->p[P_KTYPE] = kx->vartype;
	m->p[P_KATT2] = ky->varattno;
	m->p[P_KTYPE2] = ky->vartype;
	if (!att_not_null(rx->relid, g0->varattno) || !att_not_null(ry->relid, g1->varattno)) {
		return false;
	}
	return match_agg(root, m, vx, vy, g0, g1, tl);
}

static List *params_list(const int64 *p) {
	List *l = NIL;
	for (int i = 0; i < P_NPARAM; i++) {
		l = lappend(l, makeConst(INT8OID, -1, InvalidOid, 8, Int64GetDatum(p[i]), false, true));
	}
	return l;
}

static Plan *tessera_plan_path(PlannerInfo *root, RelOptInfo *rel, struct CustomPath *best_path, List *tlist,
                               List *clauses, List *custom_plans);
static Node *tessera_create_state(CustomScan *cscan);

static const CustomPathMethods tessera_path_methods = {
    .CustomName = "Tessera",
    .PlanCustomPath = tessera_plan_path,
};
static const CustomScanMethods tessera_scan_methods = {
    .CustomName = "Tessera",
    .CreateCustomScanState = tessera_create_state,
};

static double rel_rows(PlannerInfo *root, int rti) {
	RelOptInfo *rel = find_base_rel(root, rti);
	return rel->tuples > 0 ? rel->tuples : -1;
}

static double key_distinct(PlannerInfo *root, int rti, AttrNumber att, Oid type) {
	VariableStatData vd;
	bool isdefault;
	examine_variable(root, (Node *)makeVar(rti, att, type, -1, InvalidOid, 0), 0, &vd);
	const double n = get_variable_numdistinct(&vd, &isdefault);
	ReleaseVariableStats(vd);
	return isdefault || n <= 0 ? -1 : n;
}

static bool join_expands(PlannerInfo *root, const TesseraMatch *m) {
	const bool cross = m->p[P_CROSS] != 0;
	const double theta = cross ? tessera_min_expansion_cross : tessera_min_expansion;
	const double na = rel_rows(root, m->va), da = key_distinct(root, m->va, m->p[P_KATT], m->p[P_KTYPE]);
	double e = -1;
	if (na > 0 && da > 0 && !cross) {
		e = na / da;
	} else if (na > 0 && da > 0) {
		const double nb = rel_rows(root, m->vb), db = key_distinct(root, m->vb, m->p[P_KATT2], m->p[P_KTYPE2]);
		if (nb > 0 && db > 0) {
			e = na * nb / (Max(da, db) * (na + nb));
		}
	}
	const bool run = theta <= 0 || e < 0 || e >= theta;
	if (tessera_verbose) {
		elog(LOG, "tessera: %.3g joined rows per input row (estimate), limit %.3g: %s", e, theta,
		     run ? "Tessera" : "PostgreSQL's plan");
	}
	return run;
}

#define TESSERA_MAXCOLS 8

typedef struct TesseraSide {
	int rti;
	Oid relid;
	Relids rels;
	int krti[TESSERA_MAXCOLS], grti[TESSERA_MAXCOLS], vrti;
	List *quals;
	int nk, ng;
	AttrNumber katt[TESSERA_MAXCOLS], gatt[TESSERA_MAXCOLS];
	Oid ktype[TESSERA_MAXCOLS], gtype[TESSERA_MAXCOLS];
	bool gnull[TESSERA_MAXCOLS];
	Node *gexpr[TESSERA_MAXCOLS];
	Node *kexpr[TESSERA_MAXCOLS];
	AttrNumber vatt;
	Node *vexpr;
	Oid vtype;
	int32 vtypmod;
	bool vcast;
	int child;
	AttrNumber kpos[TESSERA_MAXCOLS], gpos[TESSERA_MAXCOLS], vpos;
	bool inh;
} TesseraSide;

typedef struct TesseraGeneral {
	TesseraSide side[2];
	int nfilter;
	int fx[TESSERA_MAXCOLS], fy[TESSERA_MAXCOLS], fop[TESSERA_MAXCOLS];
	Oid fcoll[TESSERA_MAXCOLS];
	bool has_v, distinct;
	Oid aggtype;
	int64 minval, topk;
	int64 group_topk;
	int group_side;
	int nmany;
	int many_nf[TESSERA_MAXSUMS][2];
	AttrNumber many_att[TESSERA_MAXSUMS][2][TESSERA_MAXFACTORS];
	List *many_expr[2];
	bool many_null;
	bool many_count[TESSERA_MAXSUMS];
	int many_bits[TESSERA_MAXSUMS];
	bool many_avg[TESSERA_MAXSUMS];
	int many_op[TESSERA_MAXSUMS];
	int many_combine[TESSERA_MAXSUMS];
	int many_distinct[TESSERA_MAXSUMS];
	Oid many_text[TESSERA_MAXSUMS];
	int many_dec[TESSERA_MAXSUMS];
	int many_scale[TESSERA_MAXSUMS][2];
	int many_nan[TESSERA_MAXSUMS];
	int many_fside[TESSERA_MAXSUMS];
	int many_fexpr[TESSERA_MAXSUMS];
	int many_stat[TESSERA_MAXSUMS];
	int many_pow[TESSERA_MAXSUMS];
	bool outer;
	int nrow;
	int row_op[TESSERA_C_MAX_ROW_FILTERS];
	AttrNumber row_att[TESSERA_C_MAX_ROW_FILTERS][2];
	bool null_ok;
	List *many_aggs;
	Aggref *agg;
	bool two;
	Aggref *agg2, *agg3;
	Oid aggtype2, avgtype;
	bool symmetric;
} TesseraGeneral;

typedef struct ManyLeaf {
	int side;
	AttrNumber att;
	Node *expr;
	Oid type;
	bool null;
} ManyLeaf;

static bool many_leaf(const TesseraGeneral *g, Node *e, int rx, int ry, ManyLeaf *l);
static void many_add(TesseraGeneral *g, int m, const ManyLeaf *l);

static bool is_float8_mul(Node *e) {
	return IsA(e, OpExpr) && list_length(((OpExpr *)e)->args) == 2 && catalog_opname(((OpExpr *)e)->opno) &&
	       strcmp(catalog_opname(((OpExpr *)e)->opno), "*") == 0;
}

static int many_chain(TesseraGeneral *g, int m, Node *e, int rx, int ry) {
	if (is_float8_mul(e)) {
		Node *l = (Node *)linitial(((OpExpr *)e)->args), *r = (Node *)lsecond(((OpExpr *)e)->args);
		if (is_float8_mul(r)) {
			Node *t = l;
			l = r;
			r = t;
		}
		if (is_float8_mul(r)) {
			return -1;
		}
		const int a = many_chain(g, m, l, rx, ry), b = a < 0 ? -1 : many_chain(g, m, r, rx, ry);
		return a == b ? a : -1;
	}
	ManyLeaf l;
	if (!many_leaf(g, e, rx, ry, &l) || l.type != FLOAT8OID || g->many_nf[m][l.side] == TESSERA_MAXFACTORS ||
	    (l.null && !g->null_ok)) {
		return -1;
	}
	many_add(g, m, &l);
	return l.side;
}

static Var *combine_operand(Node *o) {
	if (IsA(o, FuncExpr)) {
		FuncExpr *f = (FuncExpr *)o;
		if (list_length(f->args) != 1 || (f->funcformat != COERCE_EXPLICIT_CAST && f->funcformat != COERCE_IMPLICIT_CAST) ||
		    get_func_namespace(f->funcid) != PG_CATALOG_NAMESPACE || !get_func_leakproof(f->funcid) ||
		    !int_type(exprType((Node *)linitial(f->args))) || !(int_type(f->funcresulttype) || f->funcresulttype == FLOAT8OID)) {
			return NULL;
		}
		o = (Node *)linitial(f->args);
	}
	return IsA(o, Var) ? (Var *)o : NULL;
}

static int combine_of(Node *e, int rx, int ry, Var **v, Node **o) {
	if (!IsA(e, OpExpr) || list_length(((OpExpr *)e)->args) != 2) {
		return 0;
	}
	const char *op = catalog_opname(((OpExpr *)e)->opno);
	Node *ln = (Node *)linitial(((OpExpr *)e)->args), *rn = (Node *)lsecond(((OpExpr *)e)->args);
	Var *l = combine_operand(ln), *r = combine_operand(rn);
	if (!op || (strcmp(op, "+") != 0 && strcmp(op, "-") != 0) || !l || !r) {
		return 0;
	}
	if (l->varlevelsup != 0 || r->varlevelsup != 0 || l->varattno <= 0 || r->varattno <= 0 ||
	    !((l->varno == rx && r->varno == ry) || (l->varno == ry && r->varno == rx))) {
		return 0;
	}
	const Oid t = exprType(e);
	if (!(exprType(ln) == FLOAT8OID && exprType(rn) == FLOAT8OID && t == FLOAT8OID) &&
	    !(int_type(exprType(ln)) && int_type(exprType(rn)) && int_type(t))) {
		return 0;
	}
	v[0] = l->varno == rx ? l : r;
	v[1] = l->varno == rx ? r : l;
	o[0] = l->varno == rx ? ln : rn;
	o[1] = l->varno == rx ? rn : ln;
	return op[0] == '+' ? 1 : l->varno == rx ? 2 : 3;
}

static void many_divisor(TesseraGeneral *g, int m) {
	const int c = g->nmany++;
	g->many_avg[m] = true;
	g->many_count[c] = true;
	for (int s = 0; s < 2; s++) {
		g->many_nf[c][s] = g->many_nf[m][s];
		for (int f = 0; f < g->many_nf[m][s]; f++) {
			g->many_att[c][s][f] = g->many_att[m][s][f];
		}
	}
	g->many_aggs = lappend(g->many_aggs, makeConst(INT8OID, -1, InvalidOid, 8, Int64GetDatum(0), false, true));
}

static int nan_of(const TesseraGeneral *g, int m) {
	for (int h = m + 1; h < g->nmany && h <= m + 2; h++) {
		if (g->many_nan[h] == m + 1) {
			return h;
		}
	}
	return -1;
}

static bool many_combine_float(TesseraGeneral *g, int m, int how, Node **o, int rx, int ry) {
	ManyLeaf l[2];
	if (!many_leaf(g, o[0], rx, ry, &l[0]) || !many_leaf(g, o[1], rx, ry, &l[1]) || l[0].side != 0 || l[1].side != 1) {
		return false;
	}
	g->many_combine[m] = how;
	many_add(g, m, &l[0]);
	many_add(g, m, &l[1]);
	return true;
}

static int many_part(TesseraGeneral *g, int m, Node *e, int rx, int ry) {
	const int n0 = g->many_nf[m][0], n1 = g->many_nf[m][1];
	const int side = many_chain(g, m, e, rx, ry);
	if (side >= 0 || !is_float8_mul(e)) {
		return side;
	}
	g->many_nf[m][0] = n0;
	g->many_nf[m][1] = n1;
	ManyLeaf l;
	if (!many_leaf(g, e, rx, ry, &l) || !l.expr || l.type != FLOAT8OID || g->many_nf[m][l.side] == TESSERA_MAXFACTORS ||
	    (l.null && !g->null_ok)) {
		return -1;
	}
	many_add(g, m, &l);
	return l.side;
}

static bool many_factors(TesseraGeneral *g, int m, Node *e, int rx, int ry) {
	if (many_part(g, m, e, rx, ry) >= 0) {
		return true;
	}
	g->many_nf[m][0] = g->many_nf[m][1] = 0;
	if (!is_float8_mul(e)) {
		return false;
	}
	const int a = many_part(g, m, (Node *)linitial(((OpExpr *)e)->args), rx, ry),
	          b = a < 0 ? -1 : many_part(g, m, (Node *)lsecond(((OpExpr *)e)->args), rx, ry);
	return a >= 0 && b >= 0 && a != b;
}

static bool unsafe_qual_walker(Node *n, void *ctx) {
	if (!n) {
		return false;
	}
	if (IsA(n, Param) || IsA(n, SubLink) || IsA(n, SubPlan) || IsA(n, Aggref) || IsA(n, WindowFunc) ||
	    IsA(n, GroupingFunc)) {
		return true;
	}
	return expression_tree_walker(n, unsafe_qual_walker, ctx);
}

static int general_group(const TesseraSide *s, const Var *v) {
	for (int i = 0; i < s->ng; i++) {
		if (!s->gexpr[i] && s->grti[i] == (int)v->varno && s->gatt[i] == v->varattno) {
			return i;
		}
	}
	return -1;
}

static int general_group_node(const TesseraSide *s, Node *n) {
	Var *v = as_var(n);
	if (v) {
		return general_group(s, v);
	}
	for (int i = 0; i < s->ng; i++) {
		if (s->gexpr[i] && equal(s->gexpr[i], n)) {
			return i;
		}
	}
	return -1;
}

static bool safe_group_expr(Node *n) {
	if (!n) {
		return false;
	}
	if (IsA(n, Var)) {
		return ((Var *)n)->varlevelsup == 0 && ((Var *)n)->varattno > 0;
	}
	if (IsA(n, Const)) {
		return !((Const *)n)->constisnull;
	}
	if (IsA(n, RelabelType)) {
		return safe_group_expr((Node *)((RelabelType *)n)->arg);
	}
	if (IsA(n, CoerceViaIO)) {
		CoerceViaIO *c = (CoerceViaIO *)n;
		return int_type(exprType((Node *)c->arg)) && str_type(c->resulttype) && safe_group_expr((Node *)c->arg);
	}
	if (IsA(n, CoalesceExpr)) {
		ListCell *c;
		foreach (c, ((CoalesceExpr *)n)->args) {
			if (!safe_group_expr((Node *)lfirst(c))) {
				return false;
			}
		}
		return true;
	}
	Oid fn;
	List *args;
	if (IsA(n, OpExpr)) {
		set_opfuncid((OpExpr *)n);
		fn = ((OpExpr *)n)->opfuncid;
		args = ((OpExpr *)n)->args;
	} else if (IsA(n, FuncExpr)) {
		fn = ((FuncExpr *)n)->funcid;
		args = ((FuncExpr *)n)->args;
	} else {
		return false;
	}
	if (get_func_namespace(fn) != PG_CATALOG_NAMESPACE) {
		return false;
	}
	const char *name = get_func_name(fn);
	ListCell *lc;
	foreach (lc, args) {
		if (!safe_group_expr((Node *)lfirst(lc))) {
			return false;
		}
	}
	const int na = list_length(args);
	Node *last = na ? (Node *)llast(args) : NULL;
	const bool last_const = last && IsA(last, Const);
	int64 lv = last_const && int_type(((Const *)last)->consttype) ? datum_int(((Const *)last)->constvalue, ((Const *)last)->consttype) : 0;
	if (!strcmp(name, "int2mod") || !strcmp(name, "int4mod") || !strcmp(name, "int8mod")) {
		return na == 2 && last_const && lv != 0;
	}
	if (!strcmp(name, "int2div") || !strcmp(name, "int4div") || !strcmp(name, "int8div")) {
		return na == 2 && last_const && lv != 0 && lv != -1;
	}
	if (!strcmp(name, "textcat") || !strcmp(name, "lower") || !strcmp(name, "upper")) {
		return true;
	}
	if (!strcmp(name, "substr") || !strcmp(name, "substring")) {
		return (na == 2 || na == 3) && IsA(lsecond(args), Const) && int_type(exprType(lsecond(args))) &&
		       (na == 2 || (last_const && lv >= 0)) && str_type(exprType(linitial(args)));
	}
	if (!strcmp(name, "date_trunc") && na == 2 && IsA(linitial(args), Const)) {
		static const char *units[] = {"microseconds", "milliseconds", "second", "minute", "hour", "day", "week",
		                              "month", "quarter", "year", "decade", "century", "millennium"};
		const Oid t = exprType(lsecond(args));
		char *u = TextDatumGetCString(((Const *)linitial(args))->constvalue);
		for (int i = 0; i < (int)lengthof(units); i++) {
			if (pg_strcasecmp(u, units[i]) == 0) {
				return t == TIMESTAMPOID || t == TIMESTAMPTZOID;
			}
		}
	}
	return false;
}

typedef struct GeneralRefs {
	TesseraGeneral *g;
	bool ok;
} GeneralRefs;

static bool general_refs_walker(Node *n, GeneralRefs *h) {
	if (!n) {
		return false;
	}
	if (general_group_node(&h->g->side[0], n) >= 0 || general_group_node(&h->g->side[1], n) >= 0) {
		return false;
	}
	if (IsA(n, Aggref)) {
		if (!(h->g->agg && equal(n, h->g->agg)) && !(h->g->agg2 && equal(n, h->g->agg2)) &&
		    !(h->g->agg3 && equal(n, h->g->agg3)) && !list_member(h->g->many_aggs, n)) {
			h->ok = false;
		}
		return false;
	}
	if (IsA(n, Var)) {
		Var *v = (Var *)n;
		if (v->varlevelsup != 0 || (general_group(&h->g->side[0], v) < 0 && general_group(&h->g->side[1], v) < 0)) {
			h->ok = false;
		}
		return false;
	}
	if (IsA(n, SubLink) || IsA(n, SubPlan) || IsA(n, Param)) {
		h->ok = false;
		return false;
	}
	return expression_tree_walker(n, general_refs_walker, (void *)h);
}

typedef struct OutputItems {
	const TesseraGeneral *g;
	List *items;
	bool ok;
} OutputItems;

static bool output_items_walker(Node *n, OutputItems *o) {
	if (!n) {
		return false;
	}
	if (general_group_node(&o->g->side[0], n) >= 0 || general_group_node(&o->g->side[1], n) >= 0 || IsA(n, Aggref)) {
		if (!list_member(o->items, n)) {
			o->items = lappend(o->items, n);
		}
		return false;
	}
	if (IsA(n, Var) || IsA(n, SubLink) || IsA(n, SubPlan) || IsA(n, Param) || IsA(n, WindowFunc) || IsA(n, GroupingFunc)) {
		o->ok = false;
		return false;
	}
	return expression_tree_walker(n, output_items_walker, (void *)o);
}

static bool weight_type(Oid t) {
	return int_type(t) || t == FLOAT8OID || t == FLOAT4OID || t == NUMERICOID;
}

static bool numeric_typmod(int32 typmod, int *prec, int *scale) {
	if (typmod < (int32)VARHDRSZ) {
		return false;
	}
	*prec = ((typmod - VARHDRSZ) >> 16) & 0xffff;
	*scale = (((typmod - VARHDRSZ) & 0x7ff) ^ 1024) - 1024;
	return true;
}

static int weight_scale(const TesseraSide *d) {
	int p, sc;
	return d->vatt && d->vtype == NUMERICOID && !d->vcast && numeric_typmod(d->vtypmod, &p, &sc) ? sc : 0;
}

static bool same_computed(const TesseraSide *x, const TesseraSide *y) {
	for (int i = 0; i < x->ng + x->nk; i++) {
		Node *a = i < x->ng ? x->gexpr[i] : x->kexpr[i - x->ng], *b = i < x->ng ? y->gexpr[i] : y->kexpr[i - x->ng];
		if ((a == NULL) != (b == NULL)) {
			return false;
		}
		if (b) {
			Node *c = (Node *)copyObject(b);
			ChangeVarNodes(c, y->rti, x->rti, 0);
			if (!equal(c, a)) {
				return false;
			}
		}
	}
	return true;
}

static int side_of(const TesseraGeneral *g, int varno) {
	return bms_is_member(varno, g->side[0].rels) ? 0 : bms_is_member(varno, g->side[1].rels) ? 1 : -1;
}

static Oid rti_relid(Query *parse, int rti) {
	return rt_fetch(rti, parse->rtable)->relid;
}

static bool safe_weight_walker(Node *n, void *rel);

static bool safe_weight_expr(Node *n, int *rel) {
	if (!n) {
		return true;
	}
	if (IsA(n, Var)) {
		const Var *v = (const Var *)n;
		if (v->varlevelsup != 0 || v->varattno <= 0 || (*rel && *rel != (int)v->varno)) {
			return false;
		}
		*rel = (int)v->varno;
		return true;
	}
	if (IsA(n, Const) || IsA(n, CaseTestExpr)) {
		return true;
	}
	if (IsA(n, OpExpr) || IsA(n, DistinctExpr) || IsA(n, NullIfExpr)) {
		set_opfuncid((OpExpr *)n);
		const Oid fn = ((OpExpr *)n)->opfuncid;
		if (!get_func_leakproof(fn)) {
			return false;
		}
	} else if (IsA(n, ScalarArrayOpExpr)) {
		set_sa_opfuncid((ScalarArrayOpExpr *)n);
		const Oid fn = ((ScalarArrayOpExpr *)n)->opfuncid;
		if (!get_func_leakproof(fn) || !IsA(lsecond(((ScalarArrayOpExpr *)n)->args), Const)) {
			return false;
		}
	} else if (IsA(n, FuncExpr)) {
		const Oid fn = ((FuncExpr *)n)->funcid;
		if (!get_func_leakproof(fn)) {
			return false;
		}
	} else if (!IsA(n, CaseExpr) && !IsA(n, CaseWhen) && !IsA(n, CoalesceExpr) && !IsA(n, BoolExpr) &&
	           !IsA(n, NullTest) && !IsA(n, BooleanTest) && !IsA(n, RelabelType) && !IsA(n, List)) {
		return false;
	}
	return !expression_tree_walker(n, safe_weight_walker, rel);
}

static bool safe_weight_walker(Node *n, void *rel) {
	return !safe_weight_expr(n, (int *)rel);
}

static bool weight_never_null(Node *n, Oid relid) {
	if (IsA(n, Var)) {
		return att_not_null(relid, ((Var *)n)->varattno);
	}
	if (IsA(n, Const)) {
		return !((Const *)n)->constisnull;
	}
	if (IsA(n, RelabelType)) {
		return weight_never_null((Node *)((RelabelType *)n)->arg, relid);
	}
	if (IsA(n, CaseExpr)) {
		const CaseExpr *c = (const CaseExpr *)n;
		ListCell *lc;
		foreach (lc, c->args) {
			if (!weight_never_null((Node *)lfirst_node(CaseWhen, lc)->result, relid)) {
				return false;
			}
		}
		return c->defresult && weight_never_null((Node *)c->defresult, relid);
	}
	if (IsA(n, CoalesceExpr)) {
		ListCell *lc;
		foreach (lc, ((CoalesceExpr *)n)->args) {
			if (weight_never_null((Node *)lfirst(lc), relid)) {
				return true;
			}
		}
	}
	return false;
}

static bool arith_fn(Oid fn, int nargs) {
	if (get_func_namespace(fn) != PG_CATALOG_NAMESPACE) {
		return false;
	}
	const char *n = get_func_name(fn);
	if (!n) {
		return false;
	}
	if (nargs == 1 && (!strcmp(n, "int2") || !strcmp(n, "int4") || !strcmp(n, "int8") || !strcmp(n, "float8"))) {
		return true;
	}
	if (strncmp(n, "float8", 6) == 0) {
		const char *p = n + 6;
		return nargs == 1 ? !strcmp(p, "um")
		                  : nargs == 2 && (!strcmp(p, "pl") || !strcmp(p, "mi") || !strcmp(p, "mul") || !strcmp(p, "div"));
	}
	if (strncmp(n, "int", 3) != 0) {
		return false;
	}
	const char *p = n + 3;
	int digits = 0;
	while (*p == '2' || *p == '4' || *p == '8') {
		p++;
		digits++;
	}
	if (nargs == 1) {
		return digits == 1 && !strcmp(p, "um");
	}
	return nargs == 2 && (digits == 1 || digits == 2) &&
	       (!strcmp(p, "pl") || !strcmp(p, "mi") || !strcmp(p, "mul") || !strcmp(p, "div") || !strcmp(p, "mod"));
}

enum { ARITH_STEPS = 32 };

static bool arith_type(Oid t) {
	return int_type(t) || t == FLOAT8OID;
}

static bool arith_weight_expr(Node *n, int *rel, int *nodes) {
	if (!n || ++*nodes > ARITH_STEPS) {
		return false;
	}
	if (IsA(n, Var)) {
		const Var *v = (const Var *)n;
		if (v->varlevelsup != 0 || v->varattno <= 0 || !arith_type(v->vartype) || (*rel && *rel != (int)v->varno)) {
			return false;
		}
		*rel = (int)v->varno;
		return true;
	}
	if (IsA(n, Const)) {
		return !((Const *)n)->constisnull && arith_type(((Const *)n)->consttype);
	}
	if (IsA(n, RelabelType)) {
		return int_type(((RelabelType *)n)->resulttype) && arith_weight_expr((Node *)((RelabelType *)n)->arg, rel, nodes);
	}
	Oid fn;
	List *args;
	if (IsA(n, OpExpr)) {
		set_opfuncid((OpExpr *)n);
		fn = ((OpExpr *)n)->opfuncid;
		args = ((OpExpr *)n)->args;
	} else if (IsA(n, FuncExpr)) {
		fn = ((FuncExpr *)n)->funcid;
		args = ((FuncExpr *)n)->args;
	} else {
		return false;
	}
	const Oid t = exprType(n);
	if (!arith_type(t) || !arith_fn(fn, list_length(args))) {
		return false;
	}
	const char *name = get_func_name(fn);
	const bool cast = list_length(args) == 1 && strstr(name, "um") == NULL;
	ListCell *lc;
	foreach (lc, args) {
		const Oid at = exprType((Node *)lfirst(lc));
		if (!arith_type(at) || (cast ? !int_type(at) : (at == FLOAT8OID) != (t == FLOAT8OID)) ||
		    !arith_weight_expr((Node *)lfirst(lc), rel, nodes)) {
			return false;
		}
	}
	return true;
}

static bool arith_never_null(Node *n, Oid relid) {
	if (IsA(n, Var)) {
		return att_not_null(relid, ((Var *)n)->varattno);
	}
	if (IsA(n, Const)) {
		return true;
	}
	if (IsA(n, RelabelType)) {
		return arith_never_null((Node *)((RelabelType *)n)->arg, relid);
	}
	ListCell *lc;
	foreach (lc, IsA(n, OpExpr) ? ((OpExpr *)n)->args : ((FuncExpr *)n)->args) {
		if (!arith_never_null((Node *)lfirst(lc), relid)) {
			return false;
		}
	}
	return true;
}

static bool text_vars_walker(Node *n, void *ctx);
typedef struct TextVars {
	int rel;
	bool ok;
} TextVars;
static bool safe_text_expr(Node *e, int *rel) {
	if (!e || !str_type(exprType(e)) || !safe_group_expr(e)) {
		return false;
	}
	TextVars tv = {0, true};
	text_vars_walker(e, &tv);
	*rel = tv.rel;
	return tv.ok && tv.rel > 0;
}
static bool text_vars_walker(Node *n, void *ctx) {
	TextVars *tv = (TextVars *)ctx;
	if (!n) {
		return false;
	}
	if (IsA(n, Var)) {
		const Var *v = (const Var *)n;
		tv->ok = tv->ok && (tv->rel == 0 || tv->rel == (int)v->varno);
		tv->rel = (int)v->varno;
		return false;
	}
	return expression_tree_walker(n, text_vars_walker, ctx);
}
static bool text_never_null(Node *n, Oid relid) {
	if (IsA(n, Var)) {
		return att_not_null(relid, ((Var *)n)->varattno);
	}
	if (IsA(n, Const)) {
		return !((Const *)n)->constisnull;
	}
	if (IsA(n, RelabelType) || IsA(n, CoerceViaIO) || IsA(n, OpExpr) || IsA(n, FuncExpr)) {
		List *args = IsA(n, OpExpr) ? ((OpExpr *)n)->args : IsA(n, FuncExpr) ? ((FuncExpr *)n)->args
		           : list_make1(IsA(n, RelabelType) ? ((RelabelType *)n)->arg : ((CoerceViaIO *)n)->arg);
		ListCell *lc;
		foreach (lc, args) {
			if (!text_never_null((Node *)lfirst(lc), relid)) {
				return false;
			}
		}
		return true;
	}
	return false;
}

static bool many_leaf(const TesseraGeneral *g, Node *e, int rx, int ry, ManyLeaf *l) {
	Var *v = as_var(e);
	memset(l, 0, sizeof *l);
	if (v) {
		if ((int)v->varno != rx && (int)v->varno != ry) {
			return false;
		}
		l->side = (int)v->varno == rx ? 0 : 1;
		l->att = v->varattno;
		l->type = v->vartype;
		l->null = !att_not_null(g->side[l->side].relid, v->varattno);
		return true;
	}
	int rel = 0, nodes = 0;
	if (!e || IsA(e, Const)) {
		return false;
	}
	const bool text = safe_text_expr(e, &rel);
	if (!text) {
		rel = 0;
	}
	const bool arith = !text && !safe_weight_expr(e, &rel);
	if (arith) {
		rel = 0;
		if (!arith_weight_expr(e, &rel, &nodes)) {
			return false;
		}
	}
	if ((rel != rx && rel != ry) || contain_volatile_functions(e)) {
		return false;
	}
	l->side = rel == rx ? 0 : 1;
	if (g->side[l->side].child >= 0) {
		return false;
	}
	l->expr = e;
	l->type = exprType(e);
	const Oid relid = g->side[l->side].relid;
	l->null = text ? !text_never_null(e, relid) : arith ? !arith_never_null(e, relid) : !weight_never_null(e, relid);
	return true;
}

static int many_expr_index(TesseraGeneral *g, int side, Node *e) {
	int i = 0;
	ListCell *lc;
	foreach (lc, g->many_expr[side]) {
		if (equal(lfirst(lc), e)) {
			return i;
		}
		i++;
	}
	g->many_expr[side] = lappend(g->many_expr[side], copyObject(e));
	return i;
}

static void many_add(TesseraGeneral *g, int m, const ManyLeaf *l) {
	const AttrNumber att = l->expr ? (AttrNumber)(-1 - many_expr_index(g, l->side, l->expr)) : l->att;
	g->many_att[m][l->side][g->many_nf[m][l->side]++] = att;
	g->many_null = g->many_null || l->null;
}

static bool many_filter_set(TesseraGeneral *g, int from, int fside, int fexpr) {
	for (int m = from; m < g->nmany; m++) {
		for (int s = 0; s < 2; s++) {
			for (int f = 0; f < g->many_nf[m][s]; f++) {
				if (g->many_att[m][s][f] < 0) {
					Node *e = (Node *)copyObject(list_nth(g->many_expr[s], -1 - g->many_att[m][s][f]));
					int rel = 0, trel = 0;
					fix_opfuncids(e);
					if (!safe_text_expr(e, &trel) && !safe_weight_expr(e, &rel)) {
						return false;
					}
				}
			}
		}
		g->many_fside[m] = fside + 1;
		g->many_fexpr[m] = fexpr;
	}
	return true;
}

static int computed_weight_side(Query *parse, const TesseraGeneral *g, Node *e) {
	int rel = 0;
	if (IsA(e, Var) || IsA(e, Const) || !safe_weight_expr(e, &rel) || rel == 0 || contain_volatile_functions(e)) {
		return -1;
	}
	const int s = side_of(g, rel);
	if (s < 0 || rel != g->side[s].rti || g->side[s].child >= 0 || (g->outer && s != 0) ||
	    !weight_never_null(e, rti_relid(parse, rel))) {
		return -1;
	}
	return s;
}

static int stat_op(const Aggref *a, const char *fn) {
	static const char *const names[] = {"var_pop",     "var_samp",  "variance",   "stddev_pop", "stddev_samp",
	                                    "stddev",      "covar_pop", "covar_samp", "corr"};
	static const int ops[] = {1, 2, 2, 3, 4, 4, 5, 6, 7};
	static const Oid finals[] = {F_NUMERIC_POLY_VAR_POP,     F_NUMERIC_POLY_VAR_SAMP,    F_NUMERIC_POLY_VAR_SAMP,
	                             F_NUMERIC_POLY_STDDEV_POP,  F_NUMERIC_POLY_STDDEV_SAMP, F_NUMERIC_POLY_STDDEV_SAMP,
	                             F_FLOAT8_COVAR_POP,         F_FLOAT8_COVAR_SAMP,        F_FLOAT8_CORR};
	for (int i = 0; fn && i < (int)lengthof(names); i++) {
		if (strcmp(fn, names[i]) != 0) {
			continue;
		}
#if !defined(HAVE_INT128) || PG_VERSION_NUM / 10000 != 18
		if (ops[i] <= 4) {
			return 0;
		}
#endif
		HeapTuple t = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(a->aggfnoid));
		if (!HeapTupleIsValid(t)) {
			return 0;
		}
		const Oid fin = ((Form_pg_aggregate)GETSTRUCT(t))->aggfinalfn;
		ReleaseSysCache(t);
		return fin == finals[i] ? ops[i] : 0;
	}
	return 0;
}

#if defined(HAVE_INT128)
typedef struct StatInt128State {
	bool calcSumX2;
	int64 N;
	int128 sumX;
	int128 sumX2;
} StatInt128State;
#endif

static int general_aggregate(Query *parse, TesseraGeneral *g, Aggref *a) {
	if (a->aggorder || a->aggfilter || a->aggkind != AGGKIND_NORMAL || a->agglevelsup != 0 ||
	    (a->aggtype != INT8OID && a->aggtype != FLOAT8OID && a->aggtype != NUMERICOID)) {
		return 0;
	}
	char *fn = get_func_namespace(a->aggfnoid) == PG_CATALOG_NAMESPACE ? get_func_name(a->aggfnoid) : NULL;
	Node *arg = list_length(a->args) == 1 ? (Node *)linitial_node(TargetEntry, a->args)->expr : NULL;
	Var *av = arg ? as_var(arg) : NULL;
	if (a->aggdistinct) {
		if (!fn || strcmp(fn, "count") != 0 || !av || list_length(a->aggdistinct) != 1 || g->side[0].nk != 1 ||
		    !(((int)av->varno == g->side[0].krti[0] && av->varattno == g->side[0].katt[0]) ||
		      ((int)av->varno == g->side[1].krti[0] && av->varattno == g->side[1].katt[0]))) {
			return 0;
		}
		g->distinct = true;
		return 1;
	}
	if (fn && strcmp(fn, "count") == 0 &&
	    (a->aggstar || (arg && IsA(arg, Const) && !((Const *)arg)->constisnull) ||
	     (av && side_of(g, av->varno) >= 0 && att_not_null(rti_relid(parse, av->varno), av->varattno)))) {
		return 1;
	}
	const int cs = arg && !av ? computed_weight_side(parse, g, arg) : -1;
	if (fn && strcmp(fn, "count") == 0 && cs >= 0) {
		return 1;
	}
	if (!fn || (strcmp(fn, "sum") != 0 && strcmp(fn, "avg") != 0) || !arg) {
		return 0;
	}
	Var *l, *r;
	if (av) {
		if (side_of(g, av->varno) < 0) {
			return 0;
		}
		TesseraSide *s = &g->side[side_of(g, av->varno)];
		s->vrti = av->varno;
		s->vatt = av->varattno;
		s->vtype = av->vartype;
		s->vtypmod = av->vartypmod;
	} else if (IsA(arg, OpExpr) && list_length(((OpExpr *)arg)->args) == 2 && catalog_opname(((OpExpr *)arg)->opno) &&
	           strcmp(catalog_opname(((OpExpr *)arg)->opno), "*") == 0) {
		bool c0, c1;
		Var *v0 = cast_var((Node *)linitial(((OpExpr *)arg)->args), &c0), *v1 = cast_var((Node *)lsecond(((OpExpr *)arg)->args), &c1);
		if (!v0 || !v1 || side_of(g, v0->varno) < 0 || side_of(g, v1->varno) < 0 ||
		    side_of(g, v0->varno) == side_of(g, v1->varno)) {
			return 0;
		}
		const bool first_x = side_of(g, v0->varno) == 0;
		l = first_x ? v0 : v1;
		r = first_x ? v1 : v0;
		g->side[0].vrti = l->varno;
		g->side[1].vrti = r->varno;
		g->side[0].vatt = l->varattno;
		g->side[0].vtype = l->vartype;
		g->side[0].vtypmod = l->vartypmod;
		g->side[0].vcast = first_x ? c0 : c1;
		g->side[1].vatt = r->varattno;
		g->side[1].vtype = r->vartype;
		g->side[1].vtypmod = r->vartypmod;
		g->side[1].vcast = first_x ? c1 : c0;
		if (l->vartype == FLOAT4OID && r->vartype == FLOAT4OID && !g->side[0].vcast && !g->side[1].vcast) {
			return 0;
		}
	} else if (cs >= 0 && (int_type(exprType(arg)) || exprType(arg) == FLOAT8OID)) {
		TesseraSide *s = &g->side[cs];
		s->vrti = s->rti;
		s->vexpr = (Node *)copyObject(arg);
		s->vtype = exprType(arg);
		s->vtypmod = -1;
	} else {
		return 0;
	}
	int digits = 0;
	for (int s = 0; s < 2; s++) {
		const TesseraSide *d = &g->side[s];
		int p, sc;
		if (d->vatt && (!weight_type(d->vtype) || !att_not_null(rti_relid(parse, d->vrti), d->vatt))) {
			return 0;
		}
		if (d->vatt && d->vtype == NUMERICOID && !d->vcast) {
			if (!numeric_typmod(d->vtypmod, &p, &sc) || sc < 0 || sc > p) {
				return 0;
			}
			digits += p;
		}
	}
	if (digits > 18) {
		return 0;
	}
	g->has_v = true;
	return strcmp(fn, "sum") == 0 ? 2 : 3;
}

static bool general_input_ok(RangeTblEntry *rte) {
	if (rte->rtekind != RTE_RELATION || rte->tablesample ||
	    (rte->relkind != RELKIND_RELATION && rte->relkind != RELKIND_PARTITIONED_TABLE)) {
		return false;
	}
	if (!rte->inh) {
		return rte->relkind == RELKIND_RELATION;
	}
	ListCell *lc;
	List *rels = find_all_inheritors(rte->relid, NoLock, NULL);
	foreach (lc, rels) {
		const char k = get_rel_relkind(lfirst_oid(lc));
		if (k != RELKIND_RELATION && k != RELKIND_PARTITIONED_TABLE) {
			return false;
		}
	}
	return true;
}

static bool child_input_ok(PlannerInfo *root, int rti) {
	RelOptInfo *rel = rti < root->simple_rel_array_size ? root->simple_rel_array[rti] : NULL;
	RangeTblEntry *rte = rt_fetch(rti, root->parse->rtable);
	return rel && rel->reloptkind == RELOPT_BASEREL && rel->cheapest_total_path &&
	       !rel->cheapest_total_path->param_info && bms_is_empty(rel->lateral_relids) &&
	       (rte->rtekind == RTE_RELATION || rte->rtekind == RTE_SUBQUERY || rte->rtekind == RTE_CTE ||
	        rte->rtekind == RTE_FUNCTION || rte->rtekind == RTE_VALUES);
}

static bool group_tuples(const TesseraSide *d) {
	return d->ng > 1 || (d->ng == 1 && d->gnull[0]);
}

static bool group_dict(const TesseraSide *d) {
	return d->ng > 0 && (group_tuples(d) || bytes_type(d->gtype[0]));
}

static int many_pair_op(const TesseraGeneral *g) {
	const TesseraSide *x = &g->side[0], *y = &g->side[1];
	if (g->nfilter != 1 || x->ng != 1 || y->ng != 1 || group_dict(x) || group_dict(y)) {
		return 0;
	}
	return g->fop[0] == 0 ? 1 : g->fop[0] == 1 ? 2 : g->fop[0] == 2 ? 3 : g->fop[0] == 3 ? 4 : 5;
}

#define TESSERA_MAXITEMS 8
static bool join_items(Node *n, int *items, int *nitems, List **quals) {
	if (IsA(n, RangeTblRef)) {
		if (*nitems == TESSERA_MAXITEMS) {
			return false;
		}
		items[(*nitems)++] = ((RangeTblRef *)n)->rtindex;
		return true;
	}
	if (IsA(n, FromExpr)) {
		ListCell *lc;
		*quals = list_concat_copy(*quals, (List *)((FromExpr *)n)->quals);
		foreach (lc, ((FromExpr *)n)->fromlist) {
			if (!join_items((Node *)lfirst(lc), items, nitems, quals)) {
				return false;
			}
		}
		return true;
	}
	if (IsA(n, JoinExpr) && ((JoinExpr *)n)->jointype == JOIN_INNER) {
		*quals = list_concat_copy(*quals, (List *)((JoinExpr *)n)->quals);
		return join_items(((JoinExpr *)n)->larg, items, nitems, quals) && join_items(((JoinExpr *)n)->rarg, items, nitems, quals);
	}
	return false;
}

static RelOptInfo *input_rel_of(PlannerInfo *root, Relids rels) {
	RelOptInfo *rel;
	if (bms_membership(rels) == BMS_SINGLETON) {
		const int rti = bms_singleton_member(rels);
		rel = rti < root->simple_rel_array_size ? root->simple_rel_array[rti] : NULL;
		if (rel && rel->reloptkind != RELOPT_BASEREL) {
			rel = NULL;
		}
	} else {
		rel = find_join_rel(root, rels);
	}
	return rel && rel->cheapest_total_path && !rel->cheapest_total_path->param_info && bms_is_empty(rel->lateral_relids)
	           ? rel
	           : NULL;
}

static bool match_general_sides(PlannerInfo *root, RelOptInfo *output_rel, TesseraGeneral *g, bool null_ok, Relids ra,
                                Relids rb, List *quals, int pad, List *on);

static bool match_general(PlannerInfo *root, UpperRelationKind stage, RelOptInfo *output_rel, TesseraGeneral *g,
                          bool null_ok) {
	Query *parse = root->parse;
	int va, vb, pad = 0;
	List *quals, *on = NIL;
	if (stage != UPPERREL_GROUP_AGG || parse->commandType != CMD_SELECT || parse->setOperations || parse->groupingSets ||
	    parse->hasTargetSRFs || parse->distinctClause || parse->hasSubLinks || (parse->groupClause == NIL && !parse->hasAggs)) {
		return false;
	}
	if (join_inputs_outer(parse, &va, &vb, &quals, null_ok ? &pad : NULL, &on)) {
		return match_general_sides(root, output_rel, g, null_ok, bms_make_singleton(va), bms_make_singleton(vb), quals, pad,
		                           on);
	}
	int items[TESSERA_MAXITEMS], n = 0;
	quals = NIL;
	if (!join_items((Node *)parse->jointree, items, &n, &quals) || n < 3) {
		return false;
	}
	struct {
		Relids a, b;
		double rows;
	} split[1 << (TESSERA_MAXITEMS - 1)];
	int ns = 0;
	for (int mask = 0; mask < (1 << (n - 1)) - 1; mask++) {
		Relids a = bms_make_singleton(items[0]), b = NULL;
		for (int i = 1; i < n; i++) {
			if (mask & (1 << (i - 1))) {
				a = bms_add_member(a, items[i]);
			} else {
				b = bms_add_member(b, items[i]);
			}
		}
		RelOptInfo *pa = input_rel_of(root, a), *pb = input_rel_of(root, b);
		if (!pa || !pb) {
			continue;
		}
		int at = ns++;
		const double rows = pa->rows + pb->rows;
		for (; at > 0 && split[at - 1].rows > rows; at--) {
			split[at] = split[at - 1];
		}
		split[at].a = a;
		split[at].b = b;
		split[at].rows = rows;
	}
	for (int i = 0; i < ns; i++) {
		if (match_general_sides(root, output_rel, g, null_ok, split[i].a, split[i].b, quals, 0, NIL) ||
		    (!null_ok && match_general_sides(root, output_rel, g, true, split[i].a, split[i].b, quals, 0, NIL))) {
			return true;
		}
	}
	return false;
}

static bool match_general_sides(PlannerInfo *root, RelOptInfo *output_rel, TesseraGeneral *g, bool null_ok, Relids ra,
                                Relids rb, List *quals, int pad, List *on) {
	Query *parse = root->parse;
	const bool outer = pad != 0;
	const bool multi_a = bms_membership(ra) == BMS_MULTIPLE, multi_b = bms_membership(rb) == BMS_MULTIPLE;
	const int va = bms_next_member(ra, -1), vb = bms_next_member(rb, -1);
	const bool child_a = multi_a || !general_input_ok(rt_fetch(va, parse->rtable));
	const bool child_b = multi_b || !general_input_ok(rt_fetch(vb, parse->rtable));
	if ((multi_a ? !input_rel_of(root, ra) : child_a && !child_input_ok(root, va)) ||
	    (multi_b ? !input_rel_of(root, rb) : child_b && !child_input_ok(root, vb))) {
		return false;
	}
	memset(g, 0, sizeof *g);
	g->outer = outer;
	ListCell *lc;
	int sx = -1;
	foreach (lc, parse->groupClause) {
		Node *e = (Node *)get_sortgroupclause_expr(lfirst_node(SortGroupClause, lc), parse->targetList);
		Var *v = as_var(e);
		Oid c = exprCollation(e);
		Relids rels = v ? NULL : bms_difference(pull_varnos(root, e), root->outer_join_rels);
		int rel = v ? (int)v->varno : bms_num_members(rels) == 1 ? bms_singleton_member(rels) : -1;
		const bool in_a = rel >= 0 && bms_is_member(rel, ra), in_b = rel >= 0 && bms_is_member(rel, rb);
		int arel = 0, anodes = 0;
		const bool garith = !v && null_ok && !safe_group_expr(e) && int_type(exprType(e)) &&
		                    arith_weight_expr(e, &arel, &anodes) && arel == rel;
		if ((!in_a && !in_b) || !(key_ok(exprType(e), c) || text_key_ok(exprType(e), exprTypmod(e))) ||
		    (!v && ((!safe_group_expr(e) && !garith) || contain_volatile_functions(e) || (in_a ? child_a : child_b))) ||
		    (str_type(exprType(e)) && !(OidIsValid(c) && get_collation_isdeterministic(c)))) {
			return false;
		}
		if (sx < 0) {
			const bool a_first = outer ? pad != va : in_a;
			sx = a_first ? 0 : 1;
			g->side[0].rels = a_first ? ra : rb;
			g->side[1].rels = a_first ? rb : ra;
			g->side[0].rti = a_first ? va : vb;
			g->side[1].rti = a_first ? vb : va;
		}
		TesseraSide *s = &g->side[bms_is_member(rel, g->side[0].rels) ? 0 : 1];
		if (general_group_node(s, e) >= 0) {
			continue;
		}
		if (s->ng == TESSERA_MAXCOLS) {
			return false;
		}
		s->grti[s->ng] = rel;
		s->gatt[s->ng] = v ? v->varattno : 0;
		s->gtype[s->ng] = exprType(e);
		s->gexpr[s->ng] = v ? NULL : (Node *)copyObject(e);
		s->gnull[s->ng] = !v;
		s->ng++;
	}
	if (g->side[0].ng == 0 && g->side[1].ng == 0 && parse->groupClause != NIL) {
		return false;
	}
	if (sx < 0) {
		const bool a_first = outer ? pad != va : true;
		g->side[0].rels = a_first ? ra : rb;
		g->side[1].rels = a_first ? rb : ra;
		g->side[0].rti = a_first ? va : vb;
		g->side[1].rti = a_first ? vb : va;
	}
	for (int s = 0; s < 2; s++) {
		RangeTblEntry *rte = rt_fetch(g->side[s].rti, parse->rtable);
		const bool multi = g->side[s].rti == va ? multi_a : multi_b;
		g->side[s].relid = multi ? InvalidOid : rte->relid;
		g->side[s].vrti = g->side[s].rti;
		g->side[s].child = (g->side[s].rti == va ? child_a : child_b) ? 0 : -1;
		g->side[s].inh = g->side[s].child < 0 && rte->inh &&
		                 (rte->relkind == RELKIND_PARTITIONED_TABLE || has_subclass(rte->relid));
	}
	for (int s = 0; s < 2; s++) {
		ListCell *lq;
		if (g->side[s].child >= 0) {
			continue;
		}
		foreach (lq, rt_fetch(g->side[s].rti, parse->rtable)->securityQuals) {
			Node *level = (Node *)lfirst(lq);
			List *qs = IsA(level, List) ? (List *)level : list_make1(level);
			ListCell *lq2;
			foreach (lq2, qs) {
				Node *q = (Node *)lfirst(lq2);
				if (contain_volatile_functions(q) || unsafe_qual_walker(q, NULL)) {
					return false;
				}
				g->side[s].quals = lappend(g->side[s].quals, copyObject(q));
			}
		}
	}
	const int rx = g->side[0].rti, ry = g->side[1].rti;
	const Relids relx = g->side[0].rels, rely = g->side[1].rels;
	for (int before = 0; before < (outer ? 2 : 1); before++)
	foreach (lc, before ? on : quals) {
		Node *q = (Node *)lfirst(lc);
		Relids rels = pull_varnos(root, q);
		const bool hx = bms_overlap(rels, relx), hy = bms_overlap(rels, rely);
		if (outer && (before ? !hy : hy || !hx)) {
			return false;
		}
		if (hx != hy) {
			TesseraSide *s = &g->side[hx ? 0 : 1];
			if (s->child >= 0) {
				continue;
			}
			if (bms_num_members(rels) != 1 || contain_volatile_functions(q) || unsafe_qual_walker(q, NULL)) {
				return false;
			}
			s->quals = lappend(s->quals, copyObject(q));
			continue;
		}
		const char *op;
		Var *x, *y;
		Oid coll;
		if (hx && bms_num_members(rels) == 2 && IsA(q, OpExpr) && list_length(((OpExpr *)q)->args) == 2 &&
		    !binop_sides(q, relx, rely, &op, &x, &y, &coll) && catalog_opname(((OpExpr *)q)->opno) &&
		    strcmp(catalog_opname(((OpExpr *)q)->opno), "=") == 0) {
			Node *e[2] = {(Node *)linitial(((OpExpr *)q)->args), (Node *)lsecond(((OpExpr *)q)->args)};
			int rel[2];
			for (int i = 0; i < 2; i++) {
				Relids r = pull_varnos(root, e[i]);
				rel[i] = bms_num_members(r) == 1 ? bms_singleton_member(r) : -1;
			}
			const int ix = rel[0] == rx ? 0 : 1;
			Node *ex = e[ix], *ey = e[1 - ix];
			Oid cx = exprCollation(ex), cy = exprCollation(ey);
			if (rel[ix] != rx || rel[1 - ix] != ry || g->side[0].nk == TESSERA_MAXCOLS ||
			    g->side[0].child >= 0 || g->side[1].child >= 0 || !keys_compatible(exprType(ex), exprType(ey)) ||
			    !key_ok(exprType(ex), cx) || !key_ok(exprType(ey), cy) ||
			    (!as_var(ex) && (!safe_group_expr(ex) || contain_volatile_functions(ex))) ||
			    (!as_var(ey) && (!safe_group_expr(ey) || contain_volatile_functions(ey)))) {
				return false;
			}
			const int c = g->side[0].nk;
			Node *ee[2] = {ex, ey};
			for (int i = 0; i < 2; i++) {
				Var *v = as_var(ee[i]);
				g->side[i].krti[c] = g->side[i].rti;
				g->side[i].katt[c] = v ? v->varattno : 0;
				g->side[i].ktype[c] = exprType(ee[i]);
				g->side[i].kexpr[c] = v ? NULL : (Node *)copyObject(ee[i]);
			}
			g->side[0].nk = g->side[1].nk = c + 1;
			continue;
		}
		if (hx && bms_num_members(rels) == 2 && IsA(q, DistinctExpr) && list_length(((OpExpr *)q)->args) == 2) {
			Var *a0 = as_var((Node *)linitial(((OpExpr *)q)->args)), *a1 = as_var((Node *)lsecond(((OpExpr *)q)->args));
			const bool a0x = a0 && bms_is_member(a0->varno, relx);
			Var *vx = a0x ? a0 : a1, *vy = a0x ? a1 : a0;
			const int fx = vx && !outer ? general_group(&g->side[0], vx) : -1;
			const int fy = vy && !outer ? general_group(&g->side[1], vy) : -1;
			const Oid dc = ((OpExpr *)q)->inputcollid;
			const char *dop = catalog_opname(((OpExpr *)q)->opno);
			if (fx < 0 || fy < 0) {
				if (!null_ok || !dop || strcmp(dop, "=") != 0 || !vx || !vy || (int)vx->varno != rx || (int)vy->varno != ry ||
				    vx->varattno <= 0 || vy->varattno <= 0 || g->nrow == TESSERA_C_MAX_ROW_FILTERS ||
				    !(vx->vartype == INT2OID || vx->vartype == INT4OID) || !(vy->vartype == INT2OID || vy->vartype == INT4OID)) {
					return false;
				}
				g->row_op[g->nrow] = 6;
				g->row_att[g->nrow][0] = vx->varattno;
				g->row_att[g->nrow][1] = vy->varattno;
				g->nrow++;
				continue;
			}
			if (!dop || strcmp(dop, "=") != 0 || !vx || !vy || !bms_is_member(vx->varno, relx) ||
			    !bms_is_member(vy->varno, rely) || fx < 0 || fy < 0 ||
			    g->nfilter == TESSERA_MAXCOLS || !(keys_compatible(vx->vartype, vy->vartype) ||
			      (text_type(vx->vartype) && vx->vartype == vy->vartype && vx->vartypmod == vy->vartypmod)) ||
			    (str_type(vx->vartype) && !(OidIsValid(dc) && get_collation_isdeterministic(dc)))) {
				return false;
			}
			g->fx[g->nfilter] = fx;
			g->fy[g->nfilter] = fy;
			g->fop[g->nfilter] = 5;
			g->fcoll[g->nfilter] = str_type(vx->vartype) ? dc : text_type(vx->vartype) ? C_COLLATION_OID : InvalidOid;
			g->nfilter++;
			continue;
		}
		if (!hx || bms_num_members(rels) != 2 || !binop_sides(q, relx, rely, &op, &x, &y, &coll)) {
			return false;
		}
		const bool text_xy = text_key_ok(x->vartype, x->vartypmod) && x->vartype == y->vartype && x->vartypmod == y->vartypmod;
		if (strcmp(op, "=") == 0) {
			if (g->side[0].nk == TESSERA_MAXCOLS ||
			    (!text_xy && (!key_ok(x->vartype, coll) || !key_ok(y->vartype, coll) || !keys_compatible(x->vartype, y->vartype)))) {
				return false;
			}
			const int c = g->side[0].nk;
			g->side[0].krti[c] = x->varno;
			g->side[1].krti[c] = y->varno;
			g->side[0].katt[c] = x->varattno;
			g->side[0].ktype[c] = x->vartype;
			g->side[1].katt[c] = y->varattno;
			g->side[1].ktype[c] = y->vartype;
			g->side[0].nk = g->side[1].nk = c + 1;
			continue;
		}
		const bool x_left = as_var(linitial(((OpExpr *)q)->args)) == x;
		int o = strcmp(op, "<") == 0 ? 0 : strcmp(op, "<=") == 0 ? 1 : strcmp(op, ">") == 0 ? 2 : strcmp(op, ">=") == 0 ? 3
		        : strcmp(op, "<>") == 0 ? 4 : -1;
		if (o >= 0 && o < 4 && !x_left) {
			o = o ^ 2;
		}
		const int fx = outer ? -1 : general_group(&g->side[0], x), fy = outer ? -1 : general_group(&g->side[1], y);
		if (fx < 0 || fy < 0) {
			const bool fx_float = x->vartype == FLOAT8OID || x->vartype == FLOAT4OID;
			const bool fy_float = y->vartype == FLOAT8OID || y->vartype == FLOAT4OID;
			if (!null_ok || o < 0 || g->nrow == TESSERA_C_MAX_ROW_FILTERS || (int)x->varno != rx || (int)y->varno != ry ||
			    x->varattno <= 0 || y->varattno <= 0 ||
			    !((int_type(x->vartype) && int_type(y->vartype)) || (temporal_type(x->vartype) && x->vartype == y->vartype) ||
			      (fx_float && fy_float))) {
				return false;
			}
			g->row_op[g->nrow] = o + 1;
			g->row_att[g->nrow][0] = x->varattno;
			g->row_att[g->nrow][1] = y->varattno;
			g->nrow++;
			continue;
		}
		if (o < 0 || g->nfilter == TESSERA_MAXCOLS || (!text_xy && !keys_compatible(x->vartype, y->vartype)) ||
		    (text_xy && o != 4) || (str_type(x->vartype) && !(OidIsValid(coll) && get_collation_isdeterministic(coll)))) {
			return false;
		}
		g->fx[g->nfilter] = fx;
		g->fy[g->nfilter] = fy;
		g->fop[g->nfilter] = o;
		g->fcoll[g->nfilter] = str_type(x->vartype) ? coll : text_xy ? C_COLLATION_OID : InvalidOid;
		g->nfilter++;
	}
	if (g->side[0].nk == 0) {
		return false;
	}
	for (int s = 0; s < 2; s++) {
		for (int i = 0; i < g->side[s].ng; i++) {
			if (!g->side[s].gexpr[i] && !att_not_null(rti_relid(parse, g->side[s].grti[i]), g->side[s].gatt[i])) {
				g->side[s].gnull[i] = true;
			}
			if (outer && s == 1) {
				g->side[s].gnull[i] = true;
			}
		}
	}
	Aggref *aggs[TESSERA_MAXSUMS + 1];
	int naggs = 0;
	OutputItems oi = {g, NIL, true};
	foreach (lc, group_tlist(parse, output_rel)) {
		output_items_walker((Node *)lfirst_node(TargetEntry, lc)->expr, &oi);
	}
	if (!oi.ok) {
		return false;
	}
	foreach (lc, oi.items) {
		if (!IsA(lfirst(lc), Aggref)) {
			continue;
		}
		bool seen = false;
		for (int i = 0; i < naggs; i++) {
			seen = seen || equal(lfirst(lc), aggs[i]);
		}
		if (seen) {
			continue;
		}
		if (naggs == TESSERA_MAXSUMS + 1) {
			return false;
		}
		aggs[naggs++] = (Aggref *)lfirst(lc);
	}
	Aggref *first_sum = NULL;
	bool differ = false;
	for (int i = 0; i < naggs; i++) {
		const char *fn = get_func_namespace(aggs[i]->aggfnoid) == PG_CATALOG_NAMESPACE ? get_func_name(aggs[i]->aggfnoid) : NULL;
		if (fn && strcmp(fn, "sum") == 0) {
			differ = differ || (first_sum && !equal(first_sum->args, aggs[i]->args));
			first_sum = first_sum ? first_sum : aggs[i];
		}
	}
	Aggref *by_kind[4] = {NULL, NULL, NULL, NULL};
	g->null_ok = null_ok;
	if (differ || null_ok) {
		if (g->side[0].inh || g->side[1].inh || (outer && (g->side[0].child >= 0 || g->side[1].child >= 0))) {
			return false;
		}
		int fp_from = -1, fp_side = 0, fp_expr = 0;
		for (int i = 0; i < naggs; i++) {
			if (fp_from >= 0 && !many_filter_set(g, fp_from, fp_side, fp_expr)) {
				return false;
			}
			fp_from = -1;
			const char *fn = get_func_namespace(aggs[i]->aggfnoid) == PG_CATALOG_NAMESPACE ? get_func_name(aggs[i]->aggfnoid) : NULL;
			if ((aggs[i]->aggfilter && (!null_ok || aggs[i]->aggdistinct)) || aggs[i]->aggorder ||
			    aggs[i]->aggkind != AGGKIND_NORMAL || aggs[i]->agglevelsup != 0) {
				return false;
			}
			if (aggs[i]->aggfilter) {
				Node *p = (Node *)aggs[i]->aggfilter;
				int rel = 0;
				if (!safe_weight_expr(p, &rel) || (rel != rx && rel != ry) || contain_volatile_functions(p) ||
				    (outer && rel == ry) || g->side[rel == rx ? 0 : 1].child >= 0 || g->nmany == TESSERA_MAXSUMS) {
					return false;
				}
				fp_from = g->nmany;
				fp_side = rel == rx ? 0 : 1;
				fp_expr = many_expr_index(g, fp_side, p);
				g->many_null = true;
				if (fn && strcmp(fn, "count") == 0 && aggs[i]->aggstar) {
					g->many_count[g->nmany++] = true;
					g->many_aggs = lappend(g->many_aggs, aggs[i]);
					continue;
				}
			}
			if (aggs[i]->aggdistinct) {
				const bool dsum = fn && strcmp(fn, "sum") == 0;
				Node *ce = null_ok && fn && (strcmp(fn, "count") == 0 || dsum) && list_length(aggs[i]->args) == 1 &&
				                   list_length(aggs[i]->aggdistinct) == 1
				               ? (Node *)linitial_node(TargetEntry, aggs[i]->args)->expr
				               : NULL;
				ManyLeaf cl;
				const bool leaf = ce && many_leaf(g, ce, rx, ry, &cl);
				Var *cv = leaf && !cl.expr ? as_var(ce) : NULL;
				const Oid ct = leaf ? cl.type : InvalidOid, ccoll = ce ? exprCollation(ce) : InvalidOid;
				const bool ctext = leaf && str_type(ct) && OidIsValid(ccoll) && get_collation_isdeterministic(ccoll);
				if (!leaf || (cv && (cv->varlevelsup != 0 || cv->varattno <= 0)) || (g->outer && cl.side == 1 && cl.expr) ||
				    !(int_type(ct) || temporal_type(ct) || ct == FLOAT8OID || ct == FLOAT4OID || ctext || (cv && dec_scale1(cv))) ||
				    (dsum && !(int_type(ct) && aggs[i]->aggtype == (ct == INT8OID ? NUMERICOID : INT8OID))) ||
				    g->nmany == TESSERA_MAXSUMS) {
					return false;
				}
				const int m = g->nmany++;
				g->many_distinct[m] = cl.side + 1 + (dsum ? 4 : 0);
				g->many_bits[m] = 1;
				g->many_text[m] = ctext ? ccoll : InvalidOid;
				g->many_dec[m] = cv ? dec_scale1(cv) : 0;
				many_add(g, m, &cl);
				g->many_aggs = lappend(g->many_aggs, aggs[i]);
				continue;
			}
			if (fn && strcmp(fn, "count") == 0 && aggs[i]->aggstar) {
				if (by_kind[1]) {
					return false;
				}
				by_kind[1] = aggs[i];
				continue;
			}
			if (null_ok && fn && strcmp(fn, "count") == 0 && list_length(aggs[i]->args) == 1 && g->nmany < TESSERA_MAXSUMS) {
				ManyLeaf l;
				if (!many_leaf(g, (Node *)linitial_node(TargetEntry, aggs[i]->args)->expr, rx, ry, &l)) {
					return false;
				}
				const int m = g->nmany++;
				g->many_count[m] = true;
				many_add(g, m, &l);
				g->many_aggs = lappend(g->many_aggs, aggs[i]);
				continue;
			}
			const int st = null_ok ? stat_op(aggs[i], fn) : 0;
			if (st) {
				const int na = st >= 5 ? 2 : 1, nt = st >= 5 ? 5 : 2;
				Var *sv[2] = {NULL, NULL};
				if (list_length(aggs[i]->args) != na || g->nmany + nt + 1 > TESSERA_MAXSUMS ||
				    (g->nfilter != 0 && many_pair_op(g) == 0) || aggs[i]->aggtype != (st >= 5 ? FLOAT8OID : NUMERICOID)) {
					return false;
				}
				for (int a = 0; a < na; a++) {
					Node *ae = (Node *)list_nth_node(TargetEntry, aggs[i]->args, a)->expr;
					bool cast = false;
					sv[a] = st >= 5 ? cast_var(ae, &cast) : as_var(ae);
					if (!sv[a] || (st >= 5 && !cast) || sv[a]->varlevelsup != 0 || sv[a]->varattno <= 0 ||
					    ((int)sv[a]->varno != rx && (int)sv[a]->varno != ry) ||
					    (sv[a]->vartype != INT2OID && sv[a]->vartype != INT4OID)) {
						return false;
					}
				}
				static const int terms[5][2] = {{1, 0}, {2, 0}, {0, 1}, {0, 2}, {1, 1}};
				int fs[2], fa[2], nf = 0;
				for (int a = 0; a < na; a++) {
					const int sd = (int)sv[a]->varno == rx ? 0 : 1;
					bool seen = false;
					for (int f = 0; f < nf; f++) {
						seen = seen || (fs[f] == sd && fa[f] == sv[a]->varattno);
					}
					if (!seen) {
						fs[nf] = sd;
						fa[nf++] = sv[a]->varattno;
					}
				}
				for (int t = 0; t <= nt; t++) {
					const int m = g->nmany++;
					int pow = 0;
					for (int f = 0; f < nf; f++) {
						const int k = g->many_nf[m][fs[f]]++;
						g->many_att[m][fs[f]][k] = (AttrNumber)fa[f];
						g->many_null = g->many_null || !att_not_null(g->side[fs[f]].relid, (AttrNumber)fa[f]);
						for (int a = 0; t < nt && a < na; a++) {
							if (fs[f] == ((int)sv[a]->varno == rx ? 0 : 1) && fa[f] == sv[a]->varattno) {
								pow += terms[t][a] << (2 * (2 * fs[f] + k));
							}
						}
					}
					if (t < nt) {
						g->many_bits[m] = 1;
						g->many_stat[m] = t == 0 ? st : -1;
						g->many_pow[m] = pow;
					} else {
						g->many_count[m] = true;
					}
					g->many_aggs = lappend(g->many_aggs, t == 0 ? (void *)aggs[i]
					                                          : (void *)makeConst(INT8OID, -1, InvalidOid, 8, Int64GetDatum(0), false, true));
				}
				continue;
			}
			const int mm = !null_ok || !fn ? 0 : strcmp(fn, "min") == 0 ? 1 : strcmp(fn, "max") == 0 ? 2 : 0;
			if (mm) {
				Node *ae = list_length(aggs[i]->args) == 1 ? (Node *)linitial_node(TargetEntry, aggs[i]->args)->expr : NULL;
				if (!ae || g->nmany == TESSERA_MAXSUMS || aggs[i]->aggtype != exprType(ae)) {
					return false;
				}
				const int m = g->nmany++;
				Var *cv[2] = {NULL, NULL};
				Node *co[2] = {NULL, NULL};
				const int how = combine_of(ae, rx, ry, cv, co);
				if (aggs[i]->aggtype == FLOAT8OID) {
					if (how) {
						if (!many_combine_float(g, m, how, co, rx, ry)) {
							return false;
						}
					} else if (!many_factors(g, m, ae, rx, ry)) {
						return false;
					}
				} else {
					Var *iv[2] = {as_var(ae), NULL};
					int bits = 1;
					if (!iv[0] && (is_float8_mul(ae) || how)) {
						iv[0] = how ? cv[0] : as_var((Node *)linitial(((OpExpr *)ae)->args));
						iv[1] = how ? cv[1] : as_var((Node *)lsecond(((OpExpr *)ae)->args));
						bits = exprType(ae) == INT2OID ? 16 : exprType(ae) == INT4OID ? 32 : 64;
						if (!iv[0] || !iv[1] || (iv[0]->varno == rx) == (iv[1]->varno == rx) ||
						    (g->nfilter != 0 && many_pair_op(g) == 0)) {
							return false;
						}
						g->many_combine[m] = how;
					}
					const bool temporal = temporal_type(aggs[i]->aggtype) && !iv[1];
					const bool textual = iv[0] && !iv[1] && aggs[i]->aggtype == TEXTOID && str_type(iv[0]->vartype) &&
					                     OidIsValid(aggs[i]->inputcollid) && get_collation_isdeterministic(aggs[i]->inputcollid);
					const int dec = aggs[i]->aggtype == NUMERICOID && !iv[1] ? dec_scale1(iv[0]) : 0;
					ManyLeaf l;
					if (!iv[0] && !is_float8_mul(ae) && !how && int_type(aggs[i]->aggtype) && many_leaf(g, ae, rx, ry, &l) &&
					    l.expr && int_type(l.type)) {
						many_add(g, m, &l);
						g->many_bits[m] = 1;
						g->many_op[m] = mm;
						g->many_aggs = lappend(g->many_aggs, aggs[i]);
						continue;
					}
					if (!iv[0] && !how && aggs[i]->aggtype == TEXTOID && OidIsValid(aggs[i]->inputcollid) &&
					    get_collation_isdeterministic(aggs[i]->inputcollid) && many_leaf(g, ae, rx, ry, &l) && l.expr &&
					    str_type(l.type) && !(g->outer && l.side == 1)) {
						many_add(g, m, &l);
						g->many_bits[m] = 1;
						g->many_text[m] = aggs[i]->inputcollid;
						g->many_op[m] = mm;
						g->many_aggs = lappend(g->many_aggs, aggs[i]);
						continue;
					}
					if (!iv[0] || !(int_type(aggs[i]->aggtype) || temporal || textual || dec)) {
						return false;
					}
					for (int f = 0; f < 2 && iv[f]; f++) {
						if (iv[f]->varlevelsup != 0 || iv[f]->varattno <= 0 || (iv[f]->varno != rx && iv[f]->varno != ry) ||
						    !(textual || dec || (temporal ? iv[f]->vartype == aggs[i]->aggtype : int_type(iv[f]->vartype)))) {
							return false;
						}
						const int vs = iv[f]->varno == rx ? 0 : 1;
						g->many_att[m][vs][g->many_nf[m][vs]++] = iv[f]->varattno;
						g->many_null = g->many_null || !att_not_null(g->side[vs].relid, iv[f]->varattno);
					}
					g->many_bits[m] = bits;
					g->many_text[m] = textual ? aggs[i]->inputcollid : InvalidOid;
					g->many_dec[m] = dec;
				}
				g->many_op[m] = mm;
				g->many_aggs = lappend(g->many_aggs, aggs[i]);
				continue;
			}
			Node *sum_arg = list_length(aggs[i]->args) == 1 ? (Node *)linitial_node(TargetEntry, aggs[i]->args)->expr : NULL;
			const bool num_avg = fn && strcmp(fn, "avg") == 0;
			if (null_ok && fn && (strcmp(fn, "sum") == 0 || num_avg) && sum_arg && exprType(sum_arg) == NUMERICOID &&
			    aggs[i]->aggtype == NUMERICOID) {
				Var *nv[2] = {as_var(sum_arg), NULL};
				if (!nv[0] && is_float8_mul(sum_arg)) {
					nv[0] = as_var((Node *)linitial(((OpExpr *)sum_arg)->args));
					nv[1] = as_var((Node *)lsecond(((OpExpr *)sum_arg)->args));
					if (!nv[0] || !nv[1]) {
						return false;
					}
				}
				if (!nv[0] || g->nmany + (num_avg ? 3 : 2) > TESSERA_MAXSUMS || (g->nfilter != 0 && many_pair_op(g) == 0) ||
				    (nv[1] && (nv[0]->varno == rx) == (nv[1]->varno == rx))) {
					return false;
				}
				int digits = 0, scale = 0;
				const int m = g->nmany, hn = g->nmany + (num_avg ? 2 : 1);
				for (int f = 0; f < 2 && nv[f]; f++) {
					int pr, sc;
					if (nv[f]->varlevelsup != 0 || nv[f]->varattno <= 0 || (nv[f]->varno != rx && nv[f]->varno != ry) ||
					    nv[f]->vartype != NUMERICOID || !numeric_typmod(nv[f]->vartypmod, &pr, &sc) || sc < 0 || sc > pr) {
						return false;
					}
					digits += pr;
					scale += sc;
				}
				if (digits > 18) {
					return false;
				}
				g->nmany++;
				for (int f = 0; f < 2 && nv[f]; f++) {
					const int vs = nv[f]->varno == rx ? 0 : 1;
					int pr = 0, sc = 0;
					numeric_typmod(nv[f]->vartypmod, &pr, &sc);
					g->many_scale[m][vs] = sc;
					g->many_att[m][vs][g->many_nf[m][vs]++] = nv[f]->varattno;
					g->many_att[hn][vs][g->many_nf[hn][vs]++] = nv[f]->varattno;
				}
				g->many_bits[m] = g->many_bits[hn] = 1;
				g->many_dec[m] = scale + 1;
				g->many_combine[hn] = 1;
				g->many_nan[hn] = m + 1;
				g->many_null = true;
				g->many_aggs = lappend(g->many_aggs, aggs[i]);
				if (num_avg) {
					many_divisor(g, m);
				}
				g->nmany++;
				g->many_aggs = lappend(g->many_aggs, makeConst(INT8OID, -1, InvalidOid, 8, Int64GetDatum(0), false, true));
				continue;
			}
			const bool avg = null_ok && fn && strcmp(fn, "avg") == 0 && aggs[i]->aggtype == NUMERICOID;
			if (null_ok && fn && (strcmp(fn, "sum") == 0 || avg) && list_length(aggs[i]->args) == 1 &&
			    g->nmany + (avg ? 1 : 0) < TESSERA_MAXSUMS && (g->nfilter == 0 || many_pair_op(g) != 0) &&
			    (aggs[i]->aggtype == INT8OID || aggs[i]->aggtype == NUMERICOID)) {
				Node *ae = (Node *)linitial_node(TargetEntry, aggs[i]->args)->expr;
				Var *cv[2] = {NULL, NULL};
				Node *co[2] = {NULL, NULL};
				ManyLeaf lf[2];
				int nl = 0, bits = 1;
				memset(lf, 0, sizeof lf);
				bool prod = false;
				const int how = combine_of(ae, rx, ry, cv, co);
				if ((is_float8_mul(ae) || how) && int_type(exprType(ae))) {
					prod = true;
					Node *o0 = how ? (Node *)cv[0] : (Node *)linitial(((OpExpr *)ae)->args);
					Node *o1 = how ? (Node *)cv[1] : (Node *)lsecond(((OpExpr *)ae)->args);
					nl = many_leaf(g, o0, rx, ry, &lf[0]) && many_leaf(g, o1, rx, ry, &lf[1]) ? 2 : 0;
					bits = exprType(ae) == INT2OID ? 16 : exprType(ae) == INT4OID ? 32 : 64;
					if (!how && (nl < 2 || lf[0].side == lf[1].side)) {
						memset(lf, 0, sizeof lf);
						prod = false;
						bits = 1;
						nl = many_leaf(g, ae, rx, ry, &lf[0]) && lf[0].expr ? 1 : 0;
					}
				} else if (!is_float8_mul(ae) && !how) {
					nl = many_leaf(g, ae, rx, ry, &lf[0]) ? 1 : 0;
				}
				bool ok = nl > 0 && (!prod || lf[0].side != lf[1].side);
				for (int f = 0; f < nl && ok; f++) {
					ok = int_type(lf[f].type);
				}
				if (!ok || (!avg && (aggs[i]->aggtype == INT8OID) != (prod ? exprType(ae) != INT8OID : lf[0].type != INT8OID))) {
					return false;
				}
				const int m = g->nmany++;
				g->many_bits[m] = bits;
				g->many_combine[m] = prod ? how : 0;
				for (int f = 0; f < nl; f++) {
					many_add(g, m, &lf[f]);
				}
				g->many_aggs = lappend(g->many_aggs, aggs[i]);
				if (avg) {
					many_divisor(g, m);
				}
				continue;
			}
			const bool favg = null_ok && fn && strcmp(fn, "avg") == 0 && list_length(aggs[i]->args) == 1 &&
			                  exprType((Node *)linitial_node(TargetEntry, aggs[i]->args)->expr) == FLOAT8OID;
			if (!fn || (strcmp(fn, "sum") != 0 && !favg) || list_length(aggs[i]->args) != 1 ||
			    aggs[i]->aggtype != FLOAT8OID || g->nmany + (favg ? 2 : 1) > TESSERA_MAXSUMS) {
				return false;
			}
			const int m = g->nmany++;
			Node *ae = (Node *)linitial_node(TargetEntry, aggs[i]->args)->expr;
			Var *cv[2] = {NULL, NULL};
			Node *co[2] = {NULL, NULL};
			const int how = null_ok ? combine_of(ae, rx, ry, cv, co) : 0;
			if (how && exprType(ae) == FLOAT8OID) {
				if (!many_combine_float(g, m, how, co, rx, ry)) {
					return false;
				}
			} else if (!many_factors(g, m, ae, rx, ry)) {
				return false;
			}
			g->many_aggs = lappend(g->many_aggs, aggs[i]);
			if (favg) {
				many_divisor(g, m);
			}
		}
		if (fp_from >= 0 && !many_filter_set(g, fp_from, fp_side, fp_expr)) {
			return false;
		}
		bool minmax = false, combined = false, counted = false, chained = g->many_expr[0] || g->many_expr[1], stats = false;
		for (int m = 0; m < g->nmany; m++) {
			stats = stats || g->many_stat[m] != 0;
			minmax = minmax || g->many_op[m] != 0;
			combined = combined || g->many_combine[m] != 0;
			counted = counted || g->many_distinct[m] != 0;
			chained = chained || g->many_nf[m][0] > 1 || g->many_nf[m][1] > 1;
		}
		bool garith = false;
		for (int s = 0; s < 2; s++) {
			for (int c = 0; c < g->side[s].ng; c++) {
				garith = garith || (g->side[s].gexpr[c] && !safe_group_expr(g->side[s].gexpr[c]));
			}
		}
		if (outer || g->nrow || garith) {
			if (g->nmany == 0) {
				g->many_count[g->nmany++] = true;
				g->many_aggs = lappend(g->many_aggs, makeConst(INT8OID, -1, InvalidOid, 8, Int64GetDatum(0), false, true));
				g->many_null = true;
			}
			g->many_null = g->many_null || outer;
		}
		if (null_ok && !g->many_null && !minmax && !g->nrow && !combined && !counted && !chained && !garith && !stats) {
			return false;
		}
		g->agg = by_kind[1];
	} else {
		for (int i = 0; i < naggs; i++) {
			const int k = general_aggregate(parse, g, aggs[i]);
			if (!k || by_kind[k]) {
				return false;
			}
			by_kind[k] = aggs[i];
		}
		if (naggs == 0 || (by_kind[2] && by_kind[3] && !equal(by_kind[2]->args, by_kind[3]->args)) ||
		    (by_kind[3] && g->distinct)) {
			return false;
		}
		g->two = naggs >= 2 || by_kind[3];
		g->agg = g->two ? by_kind[1] : aggs[0];
		g->agg2 = g->two ? by_kind[2] : NULL;
		g->agg3 = by_kind[3];
	}
	g->aggtype = g->agg ? g->agg->aggtype : INT8OID;
	g->aggtype2 = g->agg2 ? g->agg2->aggtype : g->two ? NUMERICOID : InvalidOid;
	g->avgtype = g->agg3 ? g->agg3->aggtype : InvalidOid;
	List *having = (List *)parse->havingQual;
	if (having) {
		GeneralRefs hr = {g, true};
		if (general_refs_walker((Node *)having, &hr) || !hr.ok) {
			return false;
		}
	}
	if (having && g->agg) {
		TesseraMatch tm;
		memset(&tm, 0, sizeof tm);
		tm.agg = g->agg;
		having_prune(having, &tm);
		g->minval = tm.p[P_MINVAL];
	}
	if (g->nfilter == 0 && !parse->hasWindowFuncs && g->agg) {
		TesseraMatch tm;
		memset(&tm, 0, sizeof tm);
		tm.agg = g->agg;
		limit_prune(parse, &tm);
		g->topk = tm.p[P_TOPK];
	}
	if (g->nfilter == 0 && parse->hasWindowFuncs && g->agg && !g->two && g->nmany == 0) {
		List *part = NIL;
		const int64 k = rank_limit(parse, (Node *)g->agg, &part);
		if (k > 0) {
			int side = -1, n = 0;
			ListCell *lp;
			foreach (lp, part) {
				Node *e = (Node *)get_sortgroupclause_expr(lfirst_node(SortGroupClause, lp), parse->targetList);
				const int s0 = general_group_node(&g->side[0], e) >= 0 ? 0 : general_group_node(&g->side[1], e) >= 0 ? 1 : -1;
				if (s0 < 0 || (side >= 0 && s0 != side)) {
					side = -2;
					break;
				}
				side = s0;
				n++;
			}
			if (side >= 0 && n == g->side[side].ng) {
				g->group_topk = k;
				g->group_side = side;
			}
		}
	}
	const TesseraSide *x = &g->side[0], *y = &g->side[1];
	bool sym = g->nmany == 0 && x->child < 0 && y->child < 0 && x->relid == y->relid && x->inh == y->inh && x->nk == y->nk &&
	           x->ng == y->ng && x->vatt == y->vatt && !x->vexpr && !y->vexpr &&
	           x->vcast == y->vcast &&
	           (x->vatt != 0) == g->has_v && memcmp(x->katt, y->katt, sizeof(AttrNumber) * x->nk) == 0 &&
	           memcmp(x->gatt, y->gatt, sizeof(AttrNumber) * x->ng) == 0 && same_computed(x, y);
	if (sym) {
		List *qy = (List *)copyObject(y->quals);
		ChangeVarNodes((Node *)qy, y->rti, x->rti, 0);
		sym = equal(qy, x->quals);
	}
	g->symmetric = sym;
	for (int s = 0; s < 2; s++) {
		const TesseraSide *d = &g->side[s];
		if (!d->inh) {
			continue;
		}
		Bitmapset *att = NULL;
		pull_varattnos((Node *)d->quals, d->rti, &att);
		for (int c = 0; c < d->ng; c++) {
			pull_varattnos(d->gexpr[c], d->rti, &att);
		}
		for (int c = 0; c < d->nk; c++) {
			pull_varattnos(d->kexpr[c], d->rti, &att);
		}
		if (bms_is_member(0 - FirstLowInvalidHeapAttributeNumber, att)) {
			return false;
		}
	}
	return true;
}

static bool general_expands(PlannerInfo *root, const TesseraGeneral *g) {
	const double theta = tessera_min_expansion_cross;
	const TesseraSide *x = &g->side[0], *y = &g->side[1];
	const double na = bms_membership(x->rels) == BMS_MULTIPLE ? input_rel_of(root, x->rels)->rows : rel_rows(root, x->rti);
	const double nb = bms_membership(y->rels) == BMS_MULTIPLE ? input_rel_of(root, y->rels)->rows : rel_rows(root, y->rti);
	const double da = x->kexpr[0] ? -1 : key_distinct(root, x->krti[0], x->katt[0], x->ktype[0]);
	const double db = y->kexpr[0] ? -1 : key_distinct(root, y->krti[0], y->katt[0], y->ktype[0]);
	const double e = na > 0 && da > 0 && nb > 0 && db > 0 ? na * nb / (Max(da, db) * (na + nb)) : -1;
	const bool run = theta <= 0 || e < 0 || e >= theta;
	if (tessera_verbose) {
		elog(LOG, "tessera: %.3g joined rows per input row (estimate), limit %.3g: %s", e, theta,
		     run ? "Tessera" : "PostgreSQL's plan");
	}
	return run;
}

static List *general_to_list(const TesseraGeneral *g) {
	List *scal = NIL, *filt = NIL;
	uint64 rops = 0, ratx = 0, raty = 0;
	for (int c = 0; c < g->nrow; c++) {
		rops |= (uint64)g->row_op[c] << (3 * c);
		ratx |= (uint64)(uint16)g->row_att[c][0] << (16 * c);
		raty |= (uint64)(uint16)g->row_att[c][1] << (16 * c);
	}
	int64 v[] = {g->nfilter, g->has_v,    g->distinct, g->aggtype,   g->minval,
	             g->topk,    g->two,      g->aggtype2, g->symmetric, g->avgtype,
	             g->group_topk, g->group_side, g->outer, g->nrow, (int64)rops, (int64)ratx, (int64)raty};
	List *many = list_make2_int(g->nmany, g->many_null);
	for (int m = 0; m < g->nmany; m++) {
		many = lappend_int(many, g->many_count[m]);
		many = lappend_int(many, g->many_bits[m]);
		many = lappend_int(many, g->many_avg[m]);
		many = lappend_int(many, g->many_op[m]);
		many = lappend_int(many, g->many_combine[m]);
		many = lappend_int(many, g->many_distinct[m]);
		many = lappend_int(many, (int)g->many_text[m]);
		many = lappend_int(many, g->many_dec[m]);
		many = lappend_int(many, g->many_scale[m][0]);
		many = lappend_int(many, g->many_scale[m][1]);
		many = lappend_int(many, g->many_nan[m]);
		many = lappend_int(many, g->many_fside[m]);
		many = lappend_int(many, g->many_fexpr[m]);
		many = lappend_int(many, g->many_stat[m]);
		many = lappend_int(many, g->many_pow[m]);
		for (int s = 0; s < 2; s++) {
			many = lappend_int(many, g->many_nf[m][s]);
			for (int f = 0; f < g->many_nf[m][s]; f++) {
				many = lappend_int(many, g->many_att[m][s][f]);
			}
		}
	}
	for (int i = 0; i < (int)lengthof(v); i++) {
		scal = lappend(scal, makeConst(INT8OID, -1, InvalidOid, 8, Int64GetDatum(v[i]), false, true));
	}
	for (int f = 0; f < g->nfilter; f++) {
		filt = lappend_int(lappend_int(lappend_int(lappend_int(filt, g->fx[f]), g->fy[f]), g->fop[f]), (int)g->fcoll[f]);
	}
	List *out = list_make2(scal, filt);
	for (int s = 0; s < 2; s++) {
		const TesseraSide *d = &g->side[s];
		List *katt = NIL, *gatt = NIL, *ktype = NIL, *gtype = NIL, *gnull = NIL, *gexpr = NIL;
		for (int i = 0; i < d->nk; i++) {
			katt = lappend_int(katt, d->katt[i]);
			ktype = lappend_oid(ktype, d->ktype[i]);
		}
		for (int i = 0; i < d->ng; i++) {
			gatt = lappend_int(gatt, d->gatt[i]);
			gtype = lappend_oid(gtype, d->gtype[i]);
			gnull = lappend_int(gnull, d->gnull[i]);
			gexpr = lappend(gexpr, d->gexpr[i]);
		}
		List *misc = lappend_int(lappend_int(lappend_int(list_make4_int(d->rti, (int)d->relid, d->vatt, (int)d->vtype), d->inh),
		                                     d->vtypmod),
		                         d->vcast);
		misc = lappend_int(lappend_int(lappend_int(misc, d->child), d->vpos), d->vrti);
		List *kpos = NIL, *gpos = NIL, *krti = NIL, *grti = NIL;
		for (int i = 0; i < d->nk; i++) {
			kpos = lappend_int(kpos, d->kpos[i]);
			krti = lappend_int(krti, d->krti[i]);
		}
		for (int i = 0; i < d->ng; i++) {
			gpos = lappend_int(gpos, d->gpos[i]);
			grti = lappend_int(grti, d->grti[i]);
		}
		List *kexpr = NIL;
		for (int i = 0; i < d->nk; i++) {
			kexpr = lappend(kexpr, d->kexpr[i]);
		}
		out = lappend(out, list_make5(misc, katt, ktype, gatt,
		                              lappend(lappend(lappend(lappend(lappend(lappend(list_make4(gtype, d->quals, gnull, gexpr), kpos), gpos),
		                                                              kexpr),
		                                                      krti),
		                                              grti),
		                                      d->vexpr)));
	}
	out = lappend(lappend(lappend(lappend(out, g->many_expr[0]), g->many_expr[1]), many), g->many_aggs);
	return out;
}

static void general_from_list(List *l, TesseraGeneral *g) {
	memset(g, 0, sizeof *g);
	List *scal = linitial(l), *filt = lsecond(l);
	int64 v[17];
	int i = 0;
	ListCell *lc;
	foreach (lc, scal) {
		Assert(i < (int)lengthof(v));
		v[i++] = DatumGetInt64(lfirst_node(Const, lc)->constvalue);
	}
	g->nfilter = (int)v[0];
	g->has_v = v[1] != 0;
	g->distinct = v[2] != 0;
	g->aggtype = (Oid)v[3];
	g->minval = v[4];
	g->topk = v[5];
	g->two = v[6] != 0;
	g->aggtype2 = (Oid)v[7];
	g->symmetric = v[8] != 0;
	g->avgtype = (Oid)v[9];
	g->group_topk = v[10];
	g->group_side = (int)v[11];
	g->outer = v[12] != 0;
	g->nrow = (int)v[13];
	for (int c = 0; c < g->nrow; c++) {
		g->row_op[c] = (int)(((uint64)v[14] >> (3 * c)) & 7);
		g->row_att[c][0] = (AttrNumber)(uint16)((uint64)v[15] >> (16 * c));
		g->row_att[c][1] = (AttrNumber)(uint16)((uint64)v[16] >> (16 * c));
	}
	{
		List *many = list_nth(l, list_length(l) - 2);
		int pos = 0;
		g->nmany = list_nth_int(many, pos++);
		g->many_null = list_nth_int(many, pos++) != 0;
		for (int m = 0; m < g->nmany; m++) {
			g->many_count[m] = list_nth_int(many, pos++) != 0;
			g->many_bits[m] = list_nth_int(many, pos++);
			g->many_avg[m] = list_nth_int(many, pos++) != 0;
			g->many_op[m] = list_nth_int(many, pos++);
			g->many_combine[m] = list_nth_int(many, pos++);
			g->many_distinct[m] = list_nth_int(many, pos++);
			g->many_text[m] = (Oid)list_nth_int(many, pos++);
			g->many_dec[m] = list_nth_int(many, pos++);
			g->many_scale[m][0] = list_nth_int(many, pos++);
			g->many_scale[m][1] = list_nth_int(many, pos++);
			g->many_nan[m] = list_nth_int(many, pos++);
			g->many_fside[m] = list_nth_int(many, pos++);
			g->many_fexpr[m] = list_nth_int(many, pos++);
			g->many_stat[m] = list_nth_int(many, pos++);
			g->many_pow[m] = list_nth_int(many, pos++);
			for (int s = 0; s < 2; s++) {
				g->many_nf[m][s] = list_nth_int(many, pos++);
				for (int f = 0; f < g->many_nf[m][s]; f++) {
					g->many_att[m][s][f] = (AttrNumber)list_nth_int(many, pos++);
				}
			}
		}
		g->many_aggs = llast(l);
		g->many_expr[0] = list_nth(l, list_length(l) - 4);
		g->many_expr[1] = list_nth(l, list_length(l) - 3);
	}
	for (int f = 0; f < g->nfilter; f++) {
		g->fx[f] = list_nth_int(filt, 4 * f);
		g->fy[f] = list_nth_int(filt, 4 * f + 1);
		g->fop[f] = list_nth_int(filt, 4 * f + 2);
		g->fcoll[f] = (Oid)list_nth_int(filt, 4 * f + 3);
	}
	for (int s = 0; s < 2; s++) {
		List *d = list_nth(l, 2 + s), *misc = linitial(d), *katt = lsecond(d), *ktype = lthird(d), *gatt = lfourth(d);
		List *tail = list_nth(d, 4);
		TesseraSide *t = &g->side[s];
		t->rti = list_nth_int(misc, 0);
		t->relid = (Oid)list_nth_int(misc, 1);
		t->vatt = (AttrNumber)list_nth_int(misc, 2);
		t->vtype = (Oid)list_nth_int(misc, 3);
		t->inh = list_nth_int(misc, 4) != 0;
		t->vtypmod = list_nth_int(misc, 5);
		t->vcast = list_nth_int(misc, 6) != 0;
		t->child = list_nth_int(misc, 7);
		t->vpos = (AttrNumber)list_nth_int(misc, 8);
		t->vrti = list_nth_int(misc, 9);
		t->vexpr = (Node *)list_nth(tail, 9);
		t->nk = list_length(katt);
		for (int c = 0; c < t->nk; c++) {
			t->katt[c] = (AttrNumber)list_nth_int(katt, c);
			t->ktype[c] = list_nth_oid(ktype, c);
			t->kpos[c] = (AttrNumber)list_nth_int(list_nth(tail, 4), c);
			t->krti[c] = list_nth_int(list_nth(tail, 7), c);
			t->kexpr[c] = (Node *)list_nth(list_nth(tail, 6), c);
		}
		t->ng = list_length(gatt);
		for (int c = 0; c < t->ng; c++) {
			t->gatt[c] = (AttrNumber)list_nth_int(gatt, c);
			t->gtype[c] = list_nth_oid(linitial(tail), c);
			t->gnull[c] = list_nth_int(lthird(tail), c) != 0;
			t->gexpr[c] = (Node *)list_nth(lfourth(tail), c);
			t->gpos[c] = (AttrNumber)list_nth_int(list_nth(tail, 5), c);
			t->grti[c] = list_nth_int(list_nth(tail, 8), c);
		}
		t->quals = lsecond(tail);
	}
}

static void tessera_path_cost(RelOptInfo *input_rel, RelOptInfo *const *ins, int nin, double out_rows, Cost *startup,
                              Cost *total) {
	Cost scan = 0;
	double in_rows = 0;
	for (int i = 0; i < nin; i++) {
		RelOptInfo *b = ins[i];
		Path *sp = b->cheapest_total_path;
		ListCell *lc;
		if (b->reloptkind == RELOPT_BASEREL) {
			foreach (lc, b->pathlist) {
				if (((Path *)lfirst(lc))->pathtype == T_SeqScan) {
					sp = (Path *)lfirst(lc);
				}
			}
		}
		if (sp) {
			scan += sp->total_cost;
		}
		in_rows += b->rows > 0 ? b->rows : 0;
	}
	const double pairs = input_rel->rows > 0 ? input_rel->rows : 0;
	const double threads = query_threads(tessera_threads);
	const Cost cpu = (tessera_cost_row * in_rows + tessera_cost_pair * pairs) * cpu_operator_cost / threads;
	*startup = tessera_cost_startup + scan + cpu;
	*total = *startup + tessera_cost_group * cpu_tuple_cost * out_rows;
	if (tessera_verbose) {
		elog(LOG, "tessera: path cost %.2f (scan %.2f, %.0f input rows, %.0f joined pairs, %.0f groups, %.0f threads)", *total,
		     scan, in_rows, pairs, out_rows, threads);
	}
}

static void tessera_upper_hook(PlannerInfo *root, UpperRelationKind stage, RelOptInfo *input_rel,
                               RelOptInfo *output_rel, void *extra) {
	if (prev_upper_hook) {
		prev_upper_hook(root, stage, input_rel, output_rel, extra);
	}
	TesseraMatch m;
	TesseraGeneral g;
	List *priv, *children = NIL;
	RelOptInfo *ins[2];
	int nin = 0;
	if (!tessera_enabled || (stage != UPPERREL_GROUP_AGG && stage != UPPERREL_DISTINCT) || !tessera_c_supported()) {
		return;
	}
	if (match_query(root, stage, output_rel, &m)) {
		if (!join_expands(root, &m)) {
			return;
		}
		priv = list_make2(params_list(m.p), makeInteger(m.va));
		ins[nin++] = find_base_rel(root, m.va);
		if (m.p[P_CROSS] != 0) {
			ins[nin++] = find_base_rel(root, m.vb);
		}
	} else if (match_general(root, stage, output_rel, &g, false) || match_general(root, stage, output_rel, &g, true)) {
		if (!general_expands(root, &g)) {
			return;
		}
		for (int s = 0; s < 2; s++) {
			ins[nin++] = bms_membership(g.side[s].rels) == BMS_MULTIPLE ? input_rel_of(root, g.side[s].rels)
			                                                             : find_base_rel(root, g.side[s].rti);
			if (g.side[s].child >= 0) {
				g.side[s].child = list_length(children);
				children = lappend(children, ins[s]->cheapest_total_path);
			}
		}
		memset(m.p, 0, sizeof m.p);
		priv = list_make3(params_list(m.p), makeInteger(g.side[0].rti), general_to_list(&g));
	} else {
		return;
	}
	CustomPath *cp = makeNode(CustomPath);
	cp->path.pathtype = T_CustomScan;
	cp->path.parent = output_rel;
	cp->path.pathtarget = stage == UPPERREL_DISTINCT ? input_rel->reltarget : output_rel->reltarget;
	cp->path.param_info = NULL;
	cp->path.parallel_aware = false;
	cp->path.parallel_safe = false;
	cp->path.parallel_workers = 0;
	double rows = output_rel->rows;
	if (rows <= 0 && output_rel->pathlist != NIL) {
		rows = ((Path *)linitial(output_rel->pathlist))->rows;
	}
	cp->path.rows = rows > 0 ? rows : 1;
	if (tessera_force) {
		cp->path.startup_cost = 0;
		cp->path.total_cost = 1;
	} else {
		tessera_path_cost(input_rel, ins, nin, cp->path.rows, &cp->path.startup_cost, &cp->path.total_cost);
	}
	cp->path.pathkeys = NIL;
	cp->flags = 0;
	cp->custom_paths = children;
	cp->custom_private = priv;
	cp->methods = &tessera_path_methods;
	add_path(output_rel, &cp->path);
}

static AttrNumber tlist_position(List *tl, int rti, AttrNumber att) {
	ListCell *lc;
	foreach (lc, tl) {
		TargetEntry *te = lfirst_node(TargetEntry, lc);
		Var *v = as_var((Node *)te->expr);
		if (v && (int)v->varno == rti && v->varattno == att) {
			return te->resno;
		}
	}
	elog(ERROR, "tessera: a column of an input is missing from its plan's output");
	return 0;
}

static bool agg_is(Expr *e, const char *name) {
	char *fn = get_func_name(((Aggref *)e)->aggfnoid);
	return fn && strcmp(fn, name) == 0;
}

static Plan *tessera_plan_path(PlannerInfo *root, RelOptInfo *rel, struct CustomPath *best_path, List *tlist,
                               List *clauses, List *custom_plans) {
	CustomScan *cs = makeNode(CustomScan);
	List *params = linitial(best_path->custom_private);
	int va = intVal(lsecond(best_path->custom_private));
	const bool general = list_length(best_path->custom_private) == 3;
	TesseraGeneral g;
	if (general) {
		general_from_list(lthird(best_path->custom_private), &g);
	}
	List *scan_tlist = tlist;
	if (general) {
		OutputItems oi = {&g, NIL, true};
		ListCell *li;
		foreach (li, tlist) {
			output_items_walker((Node *)lfirst_node(TargetEntry, li)->expr, &oi);
		}
		output_items_walker(root->parse->havingQual, &oi);
		if (!oi.ok) {
			elog(ERROR, "tessera: unexpected expression in the grouping target");
		}
		scan_tlist = NIL;
		foreach (li, oi.items) {
			scan_tlist = lappend(scan_tlist, makeTargetEntry((Expr *)copyObject(lfirst(li)), list_length(scan_tlist) + 1, NULL, false));
		}
	}
	List *kinds = NIL;
	ListCell *lc;
	foreach (lc, scan_tlist) {
		TargetEntry *te = lfirst_node(TargetEntry, lc);
		Var *v = as_var((Node *)te->expr);
		int kind;
		if (IsA(te->expr, Aggref)) {
			kind = !general || !g.two ? 2 : agg_is(te->expr, "sum") ? 3 : agg_is(te->expr, "avg") ? 4 : 2;
			if (general && g.nmany > 0 &&
			    (agg_is(te->expr, "sum") || !((Aggref *)te->expr)->aggstar || ((Aggref *)te->expr)->aggfilter)) {
				kind = -1;
				for (int m = 0; m < g.nmany; m++) {
					kind = equal(te->expr, list_nth(g.many_aggs, m)) ? 300 + m : kind;
				}
			}
		} else if (general) {
			const int i = general_group_node(&g.side[0], (Node *)te->expr), j = general_group_node(&g.side[1], (Node *)te->expr);
			kind = i >= 0 ? 100 + i : j >= 0 ? 200 + j : -1;
		} else {
			kind = (v && v->varno == va) ? 0 : (v ? 1 : -1);
		}
		if (kind < 0) {
			elog(ERROR, "tessera: unexpected expression in the grouping target");
		}
		kinds = lappend_int(kinds, kind);
	}
	cs->scan.plan.targetlist = tlist;
	cs->scan.plan.qual = (List *)copyObject(root->parse->havingQual);
	cs->scan.scanrelid = 0;
	cs->flags = best_path->flags;
	cs->custom_plans = NIL;
	cs->custom_exprs = NIL;
	List *gl = general ? lthird(best_path->custom_private) : NIL;
	if (general && custom_plans) {
		for (int s = 0; s < 2; s++) {
			TesseraSide *d = &g.side[s];
			if (d->child < 0) {
				continue;
			}
			List *ctl = ((Plan *)list_nth(custom_plans, d->child))->targetlist;
			for (int c = 0; c < d->nk; c++) {
				d->kpos[c] = tlist_position(ctl, d->krti[c], d->katt[c]);
			}
			for (int c = 0; c < d->ng; c++) {
				d->gpos[c] = tlist_position(ctl, d->grti[c], d->gatt[c]);
			}
			d->vpos = d->vatt ? tlist_position(ctl, d->vrti, d->vatt) : 0;
			for (int m = 0; m < g.nmany; m++) {
				for (int f = 0; f < g.many_nf[m][s]; f++) {
					if (g.many_att[m][s][f] <= 0) {
						elog(ERROR, "tessera: a computed factor of an input read through its own plan");
					}
					g.many_att[m][s][f] = tlist_position(ctl, d->rti, g.many_att[m][s][f]);
				}
			}
			for (int c = 0; c < g.nrow; c++) {
				g.row_att[c][s] = tlist_position(ctl, d->rti, g.row_att[c][s]);
			}
		}
		gl = general_to_list(&g);
		cs->custom_plans = custom_plans;
	}
	cs->custom_private = general ? list_make3(params, kinds, gl) : list_make2(params, kinds);
	cs->custom_scan_tlist = (List *)copyObject(scan_tlist);
	cs->custom_relids = NULL;
	cs->methods = &tessera_scan_methods;
	return &cs->scan.plan;
}

typedef struct TesseraState {
	CustomScanState css;
	int64 p[P_NPARAM];
	int *kind;
	bool *zero;
	bool emitted;
	bool general;
	TesseraGeneral g;
	int ncol;
	tessera_query_c *q;
	tessera_dict_c *dk, *dx, *dy;
	tessera_dict_c *dm[TESSERA_MAXSUMS];
	bool ran;
	bool wide;
	bool nonfinite;
	bool many_nonfinite[TESSERA_MAXSUMS];
	int row_err;
	HTAB *nan_keys[2], *nan_cells, *collect;
	int64 *coll_k, *coll_x;
	bool *coll_nan;
	int coll_n, coll_cap;
	int64 *rb_x0, *rb_x1, *rb_vi, *rb_cnt, *rb_hi;
	uint64 *rb_lo;
	double *rb_vd;
	double *rb_many;
	uint64_t *rb_nulls;
	int64_t *rb_isums;
	int rb_n, rb_pos, rb_cap, rb_dict[2];
	bool rb_ready, rb_general;
	MemoryContextCallback release;
} TesseraState;

static void tessera_begin(CustomScanState *node, EState *estate, int eflags);
static TupleTableSlot *tessera_exec(CustomScanState *node);
static void tessera_end(CustomScanState *node);
static void tessera_rescan(CustomScanState *node);
static void tessera_explain(CustomScanState *node, List *ancestors, ExplainState *es);

static const CustomExecMethods tessera_exec_methods = {
    .CustomName = "Tessera",
    .BeginCustomScan = tessera_begin,
    .ExecCustomScan = tessera_exec,
    .EndCustomScan = tessera_end,
    .ReScanCustomScan = tessera_rescan,
    .ExplainCustomScan = tessera_explain,
};

static Node *tessera_create_state(CustomScan *cscan) {
	TesseraState *s = (TesseraState *)newNode(sizeof(TesseraState), T_CustomScanState);
	List *params = linitial(cscan->custom_private), *kinds = lsecond(cscan->custom_private);
	ListCell *lc;
	int i = 0;
	foreach (lc, params) {
		s->p[i++] = DatumGetInt64(lfirst_node(Const, lc)->constvalue);
	}
	s->ncol = 0;
	s->kind = palloc(sizeof(int) * Max(list_length(kinds), 1));
	foreach (lc, kinds) {
		s->kind[s->ncol++] = lfirst_int(lc);
	}
	s->zero = palloc0(sizeof(bool) * Max(list_length(cscan->custom_scan_tlist), 1));
	i = 0;
	foreach (lc, cscan->custom_scan_tlist) {
		Expr *e = lfirst_node(TargetEntry, lc)->expr;
		s->zero[i++] = IsA(e, Aggref) && agg_is(e, "count");
	}
	s->general = list_length(cscan->custom_private) == 3;
	if (s->general) {
		general_from_list(lthird(cscan->custom_private), &s->g);
	}
	s->css.methods = &tessera_exec_methods;
	return (Node *)s;
}

static void tessera_release(void *arg) {
	TesseraState *s = (TesseraState *)arg;
	if (s->q) {
		tessera_c_free(s->q);
		s->q = NULL;
	}
	if (s->dk) {
		tessera_dict_free(s->dk);
		s->dk = NULL;
	}
	if (s->dx) {
		tessera_dict_free(s->dx);
		s->dx = NULL;
	}
	if (s->dy) {
		tessera_dict_free(s->dy);
		s->dy = NULL;
	}
	for (int m = 0; m < TESSERA_MAXSUMS; m++) {
		if (s->dm[m]) {
			tessera_dict_free(s->dm[m]);
			s->dm[m] = NULL;
		}
	}
	s->nan_keys[0] = s->nan_keys[1] = s->nan_cells = s->collect = NULL;
	s->coll_n = 0;
}

static void tessera_begin(CustomScanState *node, EState *estate, int eflags) {
	TesseraState *s = (TesseraState *)node;
	ListCell *lc;
	foreach (lc, ((CustomScan *)node->ss.ps.plan)->custom_plans) {
		node->custom_ps = lappend(node->custom_ps, ExecInitNode((Plan *)lfirst(lc), estate, eflags));
	}
	s->q = NULL;
	s->dk = s->dx = s->dy = NULL;
	s->ran = false;
	s->wide = false;
	s->release.func = tessera_release;
	s->release.arg = s;
	MemoryContextRegisterResetCallback(estate->es_query_cxt, &s->release);
}

static int64 datum_key(Datum d, Oid t, tessera_dict_c *dict) {
	if (str_type(t)) {
		text *v = DatumGetTextPP(d);
		int64 c = tessera_dict_code(dict, VARDATA_ANY(v), VARSIZE_ANY_EXHDR(v));
		if (c < 0) {
			elog(ERROR, "tessera: out of memory");
		}
		return c;
	}
	return datum_int(d, t);
}

static int pg_should_stop(void *ctx) {
	return QueryCancelPending || ProcDiePending;
}

static int64 datum_int(Datum d, Oid t) {
	switch (t) {
	case INT8OID: return DatumGetInt64(d);
	case INT4OID: return DatumGetInt32(d);
	case INT2OID: return DatumGetInt16(d);
	case DATEOID: return DatumGetDateADT(d);
	default: return DatumGetTimestamp(d);
	}
}

static Datum int_datum(int64 x, Oid t) {
	switch (t) {
	case INT8OID: return Int64GetDatum(x);
	case INT4OID: return Int32GetDatum((int32)x);
	case INT2OID: return Int16GetDatum((int16)x);
	case DATEOID: return DateADTGetDatum((DateADT)x);
	default: return TimestampGetDatum((Timestamp)x);
	}
}

static double datum_double(Datum d, Oid t) {
	return t == FLOAT8OID    ? DatumGetFloat8(d)
	       : t == FLOAT4OID  ? (double)DatumGetFloat4(d)
	       : t == NUMERICOID ? DatumGetFloat8(DirectFunctionCall1(numeric_float8, d))
	                         : (double)datum_int(d, t);
}

static int64 numeric_scaled(Datum v, Datum pow) {
	return DatumGetInt64(DirectFunctionCall1(numeric_int8, DirectFunctionCall2(numeric_mul, v, pow)));
}

static void scan_rel(tessera_query_c *q, tessera_dict_c *dk, tessera_dict_c *dxs, Oid relid, AttrNumber ka,
                     AttrNumber xa, AttrNumber vatt, Oid kt, Oid xt, Oid vt, int side, bool int_v, bool *nonfinite) {
	const bool has_v = vatt != 0;
	MemoryContext rowcxt = AllocSetContextCreate(CurrentMemoryContext, "tessera scan", ALLOCSET_DEFAULT_SIZES);
	Relation rel = table_open(relid, AccessShareLock);
	TupleTableSlot *slot = table_slot_create(rel, NULL);
	TableScanDesc sd = table_beginscan(rel, GetActiveSnapshot(), 0, NULL);
	enum { BATCH = 65536 };
	int64 *kb = palloc(sizeof(int64) * BATCH), *xb = palloc(sizeof(int64) * BATCH);
	double *vb = has_v && !int_v ? palloc(sizeof(double) * BATCH) : NULL;
	int64 *vib = has_v && int_v ? palloc(sizeof(int64) * BATCH) : NULL;
	int n = 0;
#define TESSERA_ADD()                                                                                                 \
	(int_v ? (side ? tessera_c_add_y_i64(q, kb, xb, (const int64_t *)vib, n) : tessera_c_add_i64(q, kb, xb, (const int64_t *)vib, n)) \
	       : (side ? tessera_c_add_y(q, kb, xb, vb, n) : tessera_c_add(q, kb, xb, vb, n)))
	while (table_scan_getnextslot(sd, ForwardScanDirection, slot)) {
		bool kn, xn, vn = false;
		Datum kd = slot_getattr(slot, ka, &kn), xd = slot_getattr(slot, xa, &xn), vd = 0;
		if (has_v) {
			vd = slot_getattr(slot, vatt, &vn);
		}
		if (kn) {
			continue;
		}
		if (xn || vn) {
			elog(ERROR, "tessera: NULL group keys or values");
		}
		MemoryContext old = MemoryContextSwitchTo(rowcxt);
		kb[n] = datum_key(kd, kt, dk);
		xb[n] = datum_key(xd, xt, dxs);
		MemoryContextSwitchTo(old);
		if (has_v && int_v) {
			vib[n] = datum_int(vd, vt);
		} else if (has_v) {
			vb[n] = datum_double(vd, vt);
			if (nonfinite && !isfinite(vb[n])) {
				*nonfinite = true;
			}
		}
		if (++n == BATCH) {
			if (TESSERA_ADD() != 0) {
				elog(ERROR, "tessera: out of memory");
			}
			n = 0;
			MemoryContextReset(rowcxt);
		}
		CHECK_FOR_INTERRUPTS();
	}
	if (n && TESSERA_ADD() != 0) {
		elog(ERROR, "tessera: out of memory");
	}
#undef TESSERA_ADD
	table_endscan(sd);
	ExecDropSingleTupleTableSlot(slot);
	table_close(rel, NoLock);
	pfree(kb);
	pfree(xb);
	if (vb) {
		pfree(vb);
	}
	if (vib) {
		pfree(vib);
	}
	MemoryContextDelete(rowcxt);
}

static void set_spill(tessera_query_c *q) {
	char dir[MAXPGPATH];
	PrepareTempTablespaces();
	TempTablespacePath(dir, GetNextTempTableSpace());
	(void)MakePGDirectory(dir);
	tessera_c_set_memory(q, get_hash_memory_limit(), dir);
	if (temp_file_limit >= 0) {
		tessera_c_set_spill_limit(q, (uint64_t)temp_file_limit * 1024);
	}
}

static void run_error(int rc, const char *err) {
	if (rc == TESSERA_C_CANCELLED) {
		CHECK_FOR_INTERRUPTS();
	}
	if (rc == TESSERA_C_OUT_OF_MEMORY) {
		ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("out of memory"), errdetail("%s", err)));
	}
	if (rc == TESSERA_C_SPILL_LIMIT) {
		ereport(ERROR, (errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
		                errmsg("temporary file size exceeds \"temp_file_limit\" (%dkB)", temp_file_limit),
		                errdetail("%s", err)));
	}
	if (rc == TESSERA_C_SPILL_ERROR) {
		ereport(ERROR, (errcode(ERRCODE_IO_ERROR), errmsg("%s", err)));
	}
	elog(ERROR, "%s", err);
}

static int int_bits(Oid t) {
	return t == INT2OID ? 16 : t == INT4OID ? 32 : 64;
}

static Datum numeric_of_i128_scaled(int64_t hi, uint64_t lo, int scale) {
	if (scale == 0 && hi == ((lo >> 63) ? -1 : 0)) {
		return NumericGetDatum(int64_to_numeric((int64)lo));
	}
	__int128 v = (__int128)(((unsigned __int128)(uint64_t)hi << 64) | lo);
	char buf[96], *p = buf + sizeof buf - 1;
	const bool neg = v < 0;
	unsigned __int128 u = neg ? (unsigned __int128)0 - (unsigned __int128)v : (unsigned __int128)v;
	*p = 0;
	int digits = 0;
	do {
		*--p = (char)('0' + (int)(u % 10));
		u /= 10;
		if (++digits == scale) {
			*--p = '.';
		}
	} while (u || digits <= scale);
	if (neg) {
		*--p = '-';
	}
	return DirectFunctionCall3(numeric_in, CStringGetDatum(p), ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1));
}

static Datum numeric_of_i128(int64_t hi, uint64_t lo) {
	return numeric_of_i128_scaled(hi, lo, 0);
}

static void tuple_append(StringInfo b, Datum d, Oid t) {
	if (bytes_type(t)) {
		const char *p;
		uint32 len;
		value_bytes(d, t, &p, &len);
		appendBinaryStringInfo(b, (const char *)&len, sizeof len);
		appendBinaryStringInfo(b, p, len);
	} else {
		const int64 x = datum_int(d, t);
		appendBinaryStringInfo(b, (const char *)&x, sizeof x);
	}
}

static int64 columns_code(TupleTableSlot *slot, int n, const AttrNumber *att, const Oid *type, tessera_dict_c *d,
                          StringInfo buf, bool *null, ExprState **estate, ExprContext *ec) {
	*null = false;
	ec->ecxt_scantuple = slot;
	if (n == 1 && !bytes_type(type[0])) {
		Datum v = estate[0] ? ExecEvalExpr(estate[0], ec, null) : slot_getattr(slot, att[0], null);
		return *null ? 0 : datum_int(v, type[0]);
	}
	resetStringInfo(buf);
	for (int c = 0; c < n; c++) {
		Datum v = estate[c] ? ExecEvalExpr(estate[c], ec, null) : slot_getattr(slot, att[c], null);
		if (*null) {
			return 0;
		}
		if (n == 1) {
			const char *p;
			uint32 len;
			value_bytes(v, type[0], &p, &len);
			appendBinaryStringInfo(buf, p, len);
		} else {
			tuple_append(buf, v, type[c]);
		}
	}
	const int64 code = tessera_dict_code(d, buf->data, buf->len);
	if (code < 0) {
		elog(ERROR, "tessera: out of memory");
	}
	return code;
}

static bool general_dict(int n, const Oid *type) {
	return n > 1 || bytes_type(type[0]);
}

static void scan_one(TesseraState *s, const TesseraSide *d, Relation rel, PlanState *child, int side, bool int_v,
                     tessera_dict_c *dg);

static void nan_collect(TesseraState *s, int64 k, int64 x, bool nan) {
	if (s->coll_n == s->coll_cap) {
		MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.state->es_query_cxt);
		s->coll_cap = s->coll_cap ? 2 * s->coll_cap : 1024;
		s->coll_k = s->coll_k ? repalloc_huge(s->coll_k, sizeof(int64) * s->coll_cap)
		                      : palloc_extended(sizeof(int64) * s->coll_cap, MCXT_ALLOC_HUGE);
		s->coll_x = s->coll_x ? repalloc_huge(s->coll_x, sizeof(int64) * s->coll_cap)
		                      : palloc_extended(sizeof(int64) * s->coll_cap, MCXT_ALLOC_HUGE);
		s->coll_nan = s->coll_nan ? repalloc_huge(s->coll_nan, sizeof(bool) * s->coll_cap)
		                          : palloc_extended(sizeof(bool) * s->coll_cap, MCXT_ALLOC_HUGE);
		MemoryContextSwitchTo(old);
	}
	s->coll_k[s->coll_n] = k;
	s->coll_x[s->coll_n] = x;
	s->coll_nan[s->coll_n] = nan;
	s->coll_n++;
}

static void scan_side(TesseraState *s, const TesseraSide *d, int side, bool int_v, tessera_dict_c *dg) {
	if (d->child >= 0) {
		TesseraSide m = *d;
		for (int c = 0; c < m.nk; c++) {
			m.katt[c] = m.kpos[c];
		}
		for (int c = 0; c < m.ng; c++) {
			m.gatt[c] = m.gpos[c];
		}
		m.vatt = m.vpos;
		m.quals = NIL;
		scan_one(s, &m, NULL, (PlanState *)list_nth(s->css.custom_ps, d->child), side, int_v, dg);
		return;
	}
	List *rels = d->inh ? find_all_inheritors(d->relid, AccessShareLock, NULL) : list_make1_oid(d->relid);
	Relation top = table_open(d->relid, AccessShareLock);
	ListCell *lc;
	foreach (lc, rels) {
		Relation rel = table_open(lfirst_oid(lc), AccessShareLock);
		if (rel->rd_rel->relkind != RELKIND_RELATION || (RelationGetRelid(rel) != d->relid && RELATION_IS_OTHER_TEMP(rel))) {
			table_close(rel, NoLock);
			continue;
		}
		TesseraSide m = *d;
		if (RelationGetRelid(rel) != d->relid) {
			AttrMap *map = build_attrmap_by_name(RelationGetDescr(rel), RelationGetDescr(top), false);
			bool whole_row = false;
			for (int c = 0; c < m.nk; c++) {
				if (m.kexpr[c]) {
					m.kexpr[c] = map_variable_attnos(d->kexpr[c], d->rti, 0, map, InvalidOid, &whole_row);
				} else {
					m.katt[c] = map->attnums[m.katt[c] - 1];
				}
			}
			for (int c = 0; c < m.ng; c++) {
				if (m.gexpr[c]) {
					m.gexpr[c] = map_variable_attnos(d->gexpr[c], d->rti, 0, map, InvalidOid, &whole_row);
				} else {
					m.gatt[c] = map->attnums[m.gatt[c] - 1];
				}
			}
			if (m.vatt) {
				m.vatt = map->attnums[m.vatt - 1];
			}
			if (m.vexpr) {
				m.vexpr = map_variable_attnos(d->vexpr, d->rti, 0, map, InvalidOid, &whole_row);
			}
			m.quals = (List *)map_variable_attnos((Node *)d->quals, d->rti, 0, map, InvalidOid, &whole_row);
			if (whole_row) {
				elog(ERROR, "tessera: a whole-row reference in a filter or group of an inherited table");
			}
		}
		scan_one(s, &m, rel, NULL, side, int_v, dg);
		table_close(rel, NoLock);
	}
	table_close(top, NoLock);
}

static Node *null_vars(Node *n, void *ctx) {
	if (n && IsA(n, Var)) {
		const Var *v = (const Var *)n;
		return (Node *)makeNullConst(v->vartype, v->vartypmod, v->varcollid);
	}
	return expression_tree_mutator(n, null_vars, ctx);
}

static Datum on_nulls(TesseraState *s, Node *e, bool *null) {
	Node *c = null_vars((Node *)copyObject(e), NULL);
	fix_opfuncids(c);
	ExprState *st = ExecInitExpr((Expr *)c, NULL);
	return ExecEvalExprSwitchContext(st, s->css.ss.ps.ps_ExprContext, null);
}

static int64 outer_group_code(TesseraState *s, const TesseraSide *y) {
	StringInfoData buf;
	initStringInfo(&buf);
	for (int c = 0; c < y->ng; c++) {
		bool null = true;
		const Datum v = y->gexpr[c] ? on_nulls(s, y->gexpr[c], &null) : (Datum)0;
		Assert(y->gnull[c]);
		appendStringInfoChar(&buf, null ? 0 : 1);
		if (!null) {
			tuple_append(&buf, v, y->gtype[c]);
		}
	}
	const int64 code = tessera_dict_code(s->dy, buf.data, buf.len);
	pfree(buf.data);
	return code;
}

static int64 float_key(double x) {
	int64 k;
	if (x == 0.0) {
		x = 0.0;
	} else if (isnan(x)) {
		x = (double)NAN;
	}
	memcpy(&k, &x, sizeof k);
	return k;
}

static int64 float_order_key(double x) {
	const int64 k = float_key(x);
	return k >= 0 ? k : k ^ PG_INT64_MAX;
}

typedef struct ArithStep {
	char op;
	bool fl;
	int bits;
	AttrNumber att;
	Oid type;
	int64 c;
	double cd;
	int a, b;
} ArithStep;

typedef struct ArithProg {
	int n;
	Oid type;
	ArithStep s[ARITH_STEPS];
} ArithProg;

enum { ARITH_DIV0 = 1, ARITH_OVERFLOW = 2, ARITH_UNDERFLOW = 3 };

static const char *arith_error(int e) {
	return e == ARITH_DIV0 ? "division by zero" : e == ARITH_OVERFLOW ? "value out of range: overflow"
	       : e == ARITH_UNDERFLOW ? "value out of range: underflow" : e == 16 ? "smallint out of range"
	       : e == 32 ? "integer out of range" : "bigint out of range";
}

static bool name_ends(const char *n, const char *suffix) {
	const size_t a = strlen(n), b = strlen(suffix);
	return a >= b && strcmp(n + a - b, suffix) == 0;
}

static int arith_compile(Node *n, ArithProg *p) {
	if (IsA(n, RelabelType)) {
		return arith_compile((Node *)((RelabelType *)n)->arg, p);
	}
	ArithStep st;
	memset(&st, 0, sizeof st);
	st.fl = exprType(n) == FLOAT8OID;
	st.bits = st.fl ? 0 : int_bits(exprType(n));
	if (IsA(n, Var)) {
		st.op = 'v';
		st.att = ((Var *)n)->varattno;
		st.type = ((Var *)n)->vartype;
	} else if (IsA(n, Const)) {
		st.op = 'c';
		if (st.fl) {
			st.cd = DatumGetFloat8(((Const *)n)->constvalue);
		} else {
			st.c = datum_int(((Const *)n)->constvalue, ((Const *)n)->consttype);
		}
	} else {
		const bool op = IsA(n, OpExpr);
		List *args = op ? ((OpExpr *)n)->args : ((FuncExpr *)n)->args;
		const char *name = get_func_name(op ? ((OpExpr *)n)->opfuncid : ((FuncExpr *)n)->funcid);
		st.a = arith_compile((Node *)linitial(args), p);
		if (list_length(args) == 2) {
			st.b = arith_compile((Node *)lsecond(args), p);
			st.op = name_ends(name, "mul") ? '*' : name_ends(name, "pl") ? '+' : name_ends(name, "mi") ? '-'
			        : name_ends(name, "div") ? '/' : '%';
		} else {
			st.op = name_ends(name, "um") ? 'n' : 't';
		}
	}
	if (p->n == ARITH_STEPS) {
		elog(ERROR, "tessera: a computed factor of too many steps");
	}
	p->s[p->n] = st;
	return p->n++;
}

static void arith_prog(Node *e, ArithProg *p) {
	memset(p, 0, sizeof *p);
	p->type = exprType(e);
	arith_compile(e, p);
}

typedef struct ArithVal {
	__int128 i;
	double d;
} ArithVal;

static ArithVal arith_run(const ArithProg *p, int i, TupleTableSlot *slot, bool *null, int *err) {
	const ArithStep *st = &p->s[i];
	ArithVal r = {0, 0.0};
	*null = false;
	if (st->op == 'v') {
		const Datum d = slot_getattr(slot, st->att, null);
		if (!*null && st->fl) {
			r.d = DatumGetFloat8(d);
		} else if (!*null) {
			r.i = datum_int(d, st->type);
		}
		return r;
	}
	if (st->op == 'c') {
		r.i = st->c;
		r.d = st->cd;
		return r;
	}
	bool na = false, nb = false;
	const bool two = st->op != 'n' && st->op != 't';
	const ArithVal a = arith_run(p, st->a, slot, &na, err);
	ArithVal b = {0, 0.0};
	if (!*err && two) {
		b = arith_run(p, st->b, slot, &nb, err);
	}
	if (*err) {
		return r;
	}
	if (na || nb) {
		*null = true;
		return r;
	}
	if (st->fl) {
		const double x = st->op == 't' ? (double)(int64)a.i : a.d, y = b.d;
		double v = x;
		if (st->op == '+' || st->op == '-') {
			v = st->op == '+' ? x + y : x - y;
			*err = isinf(v) && !isinf(x) && !isinf(y) ? ARITH_OVERFLOW : 0;
		} else if (st->op == '*') {
			v = x * y;
			*err = isinf(v) && !isinf(x) && !isinf(y) ? ARITH_OVERFLOW : v == 0.0 && x != 0.0 && y != 0.0 ? ARITH_UNDERFLOW : 0;
		} else if (st->op == '/') {
			if (y == 0.0 && !isnan(x)) {
				*err = ARITH_DIV0;
				return r;
			}
			v = x / y;
			*err = isinf(v) && !isinf(x) ? ARITH_OVERFLOW : v == 0.0 && x != 0.0 && !isinf(y) ? ARITH_UNDERFLOW : 0;
		} else if (st->op == 'n') {
			v = -x;
		}
		r.d = v;
		return r;
	}
	if ((st->op == '/' || st->op == '%') && b.i == 0) {
		*err = ARITH_DIV0;
		return r;
	}
	const __int128 v = st->op == '+' ? a.i + b.i : st->op == '-' ? a.i - b.i : st->op == '*' ? a.i * b.i
	                   : st->op == '/' ? a.i / b.i : st->op == '%' ? a.i % b.i : st->op == 'n' ? -a.i : a.i;
	const __int128 lim = (__int128)1 << (st->bits - 1);
	if (v < -lim || v >= lim) {
		*err = st->bits;
		return r;
	}
	r.i = v;
	return r;
}

static int64 group_code(TupleTableSlot *slot, const TesseraSide *d, ExprState **gstate, ArithProg *const *garith,
                        ExprContext *ec, tessera_dict_c *dg, StringInfo buf, bool *null, int *err) {
	*null = false;
	if (d->ng == 0) {
		return 0;
	}
	if (!group_dict(d) && !d->gexpr[0]) {
		Datum v = slot_getattr(slot, d->gatt[0], null);
		return *null ? 0 : datum_int(v, d->gtype[0]);
	}
	resetStringInfo(buf);
	ec->ecxt_scantuple = slot;
	for (int c = 0; c < d->ng; c++) {
		bool isnull;
		Datum v;
		if (garith[c]) {
			int e = 0;
			const ArithVal a = arith_run(garith[c], garith[c]->n - 1, slot, &isnull, &e);
			if (e) {
				*err = *err ? *err : e;
				isnull = d->gnull[c];
			}
			v = isnull ? (Datum)0 : int_datum(e ? 0 : (int64)a.i, garith[c]->type);
		} else {
			v = d->gexpr[c] ? ExecEvalExpr(gstate[c], ec, &isnull) : slot_getattr(slot, d->gatt[c], &isnull);
		}
		if (d->gnull[c]) {
			appendStringInfoChar(buf, isnull ? 0 : 1);
			if (isnull) {
				continue;
			}
		} else if (isnull) {
			*null = true;
			return 0;
		}
		if (!group_dict(d)) {
			return datum_int(v, d->gtype[0]);
		}
		if (!group_tuples(d)) {
			const char *p;
			uint32 len;
			value_bytes(v, d->gtype[0], &p, &len);
			appendBinaryStringInfo(buf, p, len);
		} else {
			tuple_append(buf, v, d->gtype[c]);
		}
	}
	const int64 code = tessera_dict_code(dg, buf->data, buf->len);
	if (code < 0) {
		elog(ERROR, "tessera: out of memory");
	}
	return code;
}

typedef struct SideRows {
	const TesseraSide *d;
	int side;
	tessera_dict_c *dg;
	ExprState *gstate[TESSERA_MAXCOLS], *kstate[TESSERA_MAXCOLS], *vstate;
	ArithProg *garith[TESSERA_MAXCOLS];
	int64 *kb, *xb, *vib;
	double *vb;
	double *mb;
	int64 *mib;
	uint64 *nb;
	int64 *fb;
	int nexpr;
	ExprState *mstate[TESSERA_MAXSUMS * TESSERA_MAXFACTORS];
	ArithProg *marith[TESSERA_MAXSUMS * TESSERA_MAXFACTORS];
	Oid mtype[TESSERA_MAXSUMS * TESSERA_MAXFACTORS];
	Datum mval[TESSERA_MAXSUMS * TESSERA_MAXFACTORS];
	bool mnull[TESSERA_MAXSUMS * TESSERA_MAXFACTORS];
	bool dec;
	Datum pow;
	Datum mpow[TESSERA_MAXSUMS];
	int n;
} SideRows;

enum { SCAN_BATCH = 65536 };

static void side_rows_init(TesseraState *s, SideRows *r, const TesseraSide *d, int side, tessera_dict_c *dg, bool int_v) {
	const TesseraGeneral *g = &s->g;
	r->d = d;
	r->side = side;
	r->dg = dg;
	r->n = 0;
	for (int c = 0; c < d->ng; c++) {
		Node *e = d->gexpr[c] ? (Node *)copyObject(d->gexpr[c]) : NULL;
		if (e) {
			fix_opfuncids(e);
		}
		r->gstate[c] = e ? ExecInitExpr((Expr *)e, NULL) : NULL;
		r->garith[c] = e && !safe_group_expr(e) ? palloc(sizeof(ArithProg)) : NULL;
		if (r->garith[c]) {
			arith_prog(e, r->garith[c]);
		}
	}
	for (int c = 0; c < d->nk; c++) {
		Node *e = d->kexpr[c] ? (Node *)copyObject(d->kexpr[c]) : NULL;
		if (e) {
			fix_opfuncids(e);
		}
		r->kstate[c] = e ? ExecInitExpr((Expr *)e, NULL) : NULL;
	}
	{
		Node *e = d->vexpr ? (Node *)copyObject(d->vexpr) : NULL;
		if (e) {
			fix_opfuncids(e);
		}
		r->vstate = e ? ExecInitExpr((Expr *)e, NULL) : NULL;
	}
	r->nexpr = list_length(g->many_expr[side]);
	bool arith = false;
	if (r->nexpr > TESSERA_MAXSUMS * TESSERA_MAXFACTORS) {
		elog(ERROR, "tessera: too many computed factors");
	}
	for (int i = 0; i < r->nexpr; i++) {
		bool used = false;
		for (int m = 0; m < g->nmany; m++) {
			for (int f = 0; f < g->many_nf[m][side]; f++) {
				used = used || g->many_att[m][side][f] == -1 - i;
			}
			used = used || (g->many_fside[m] == side + 1 && g->many_fexpr[m] == i);
		}
		Node *e = (Node *)copyObject(list_nth(g->many_expr[side], i));
		fix_opfuncids(e);
		int rel = 0, trel = 0;
		r->marith[i] = used && !safe_text_expr(e, &trel) && !safe_weight_expr(e, &rel) ? palloc(sizeof(ArithProg)) : NULL;
		if (r->marith[i]) {
			arith_prog(e, r->marith[i]);
		}
		r->mstate[i] = used && !r->marith[i] ? ExecInitExpr((Expr *)e, NULL) : NULL;
		r->mtype[i] = exprType(e);
		arith = arith || r->marith[i] != NULL;
	}
	for (int c = 0; c < d->ng; c++) {
		arith = arith || r->garith[c] != NULL;
	}
	r->kb = palloc(sizeof(int64) * SCAN_BATCH);
	r->xb = palloc(sizeof(int64) * SCAN_BATCH);
	r->vb = g->has_v && !int_v ? palloc(sizeof(double) * SCAN_BATCH) : NULL;
	r->vib = g->has_v && int_v ? palloc(sizeof(int64) * SCAN_BATCH) : NULL;
	r->mb = g->nmany ? palloc(sizeof(double) * SCAN_BATCH * g->nmany) : NULL;
	r->nb = g->many_null || arith ? palloc(sizeof(uint64) * SCAN_BATCH) : NULL;
	r->fb = g->nrow ? palloc(sizeof(int64) * SCAN_BATCH * g->nrow) : NULL;
	bool many_int = false;
	for (int m = 0; m < g->nmany; m++) {
		many_int = many_int || g->many_bits[m] > 0;
	}
	r->mib = many_int ? palloc0(sizeof(int64) * SCAN_BATCH * g->nmany) : NULL;
	r->dec = d->vatt && d->vtype == NUMERICOID && !d->vcast;
	int64 pow10 = 1;
	for (int i = 0; i < weight_scale(d); i++) {
		pow10 *= 10;
	}
	r->pow = r->dec ? NumericGetDatum(int64_to_numeric(pow10)) : 0;
	for (int m = 0; m < g->nmany; m++) {
		const int sc = g->many_dec[m] && !g->many_op[m] && !g->many_distinct[m] ? g->many_scale[m][r->side] : g->many_dec[m] - 1;
		int64 p10 = 1;
		for (int i = 0; i < sc; i++) {
			p10 *= 10;
		}
		r->mpow[m] = g->many_dec[m] ? NumericGetDatum(int64_to_numeric(p10)) : 0;
	}
}

static void side_rows_add(TesseraState *s, SideRows *r, bool int_v) {
	if (r->n == 0) {
		return;
	}
	const int rc = s->g.nmany ? tessera_c_add_many2(s->q, r->side, r->kb, r->xb, r->mb, (const int64_t *)r->mib,
	                                                (const uint64_t *)r->nb, r->n)
	               : int_v ? (r->side ? tessera_c_add_y_i64(s->q, r->kb, r->xb, (const int64_t *)r->vib, r->n)
	                                : tessera_c_add_i64(s->q, r->kb, r->xb, (const int64_t *)r->vib, r->n))
	                     : (r->side ? tessera_c_add_y(s->q, r->kb, r->xb, r->vb, r->n) : tessera_c_add(s->q, r->kb, r->xb, r->vb, r->n));
	if (rc != 0 || (s->g.nrow && tessera_c_add_many_filter(s->q, r->side, (const int64_t *)r->fb, r->n) != 0)) {
		elog(ERROR, "tessera: out of memory");
	}
	r->n = 0;
}

static void side_rows_tuple(TesseraState *s, SideRows *r, TupleTableSlot *slot, ExprContext *ec, MemoryContext rowcxt,
                            StringInfo buf, bool int_v) {
	const TesseraGeneral *g = &s->g;
	const TesseraSide *d = r->d;
	const int n = r->n;
	MemoryContext old = MemoryContextSwitchTo(rowcxt);
	bool kn, xn, vn = false;
	r->kb[n] = columns_code(slot, d->nk, d->katt, d->ktype, s->dk, buf, &kn, r->kstate, ec);
	for (int c = 0; c < g->nrow; c++) {
		bool fn;
		const AttrNumber at = g->row_att[c][r->side];
		const Datum fd = slot_getattr(slot, at, &fn);
		const Oid ft = TupleDescAttr(slot->tts_tupleDescriptor, at - 1)->atttypid;
		const bool dist = g->row_op[c] == 6;
		r->fb[(size_t)n * g->nrow + c] = fn && dist            ? PG_INT64_MIN
		                                 : fn                  ? 0
		                                 : ft == FLOAT8OID     ? float_order_key(DatumGetFloat8(fd))
		                                 : ft == FLOAT4OID     ? float_order_key((double)DatumGetFloat4(fd))
		                                                       : datum_int(fd, ft);
		kn = kn || (fn && !dist);
	}
	if (kn && !(g->outer && r->side == 0)) {
		ResetExprContext(ec);
		MemoryContextSwitchTo(old);
		return;
	}
	int gerr = 0;
	r->xb[n] = group_code(slot, d, r->gstate, r->garith, ec, r->dg, buf, &xn, &gerr);
	ResetExprContext(ec);
	if (r->nb) {
		r->nb[n] = 0;
	}
	if (gerr) {
		r->nb[n] |= TESSERA_C_ROW_ERROR_MARK;
		s->row_err = s->row_err ? s->row_err : gerr;
	}
	if (r->nexpr) {
		ec->ecxt_scantuple = slot;
		for (int i = 0; i < r->nexpr; i++) {
			r->mnull[i] = true;
			if (r->marith[i]) {
				const ArithProg *p = r->marith[i];
				int err = 0;
				const ArithVal v = arith_run(p, p->n - 1, slot, &r->mnull[i], &err);
				if (err) {
					r->nb[n] |= TESSERA_C_ROW_ERROR_MARK;
					s->row_err = s->row_err ? s->row_err : err;
					r->mnull[i] = false;
				}
				r->mval[i] = p->type == FLOAT8OID ? Float8GetDatum(err ? 0.0 : v.d) : int_datum(err ? 0 : (int64)v.i, p->type);
			} else {
				r->mval[i] = r->mstate[i] ? ExecEvalExpr(r->mstate[i], ec, &r->mnull[i]) : 0;
			}
		}
	}
	for (int m = 0; m < g->nmany; m++) {
		if (g->many_nan[m]) {
			int64 iv = 0;
			if (g->many_nf[m][r->side] == 1) {
				bool null = true;
				const Datum dv = slot_getattr(slot, g->many_att[m][r->side][0], &null);
				if (null) {
					r->nb[n] |= (uint64)1 << m;
				} else {
					iv = numeric_is_nan(DatumGetNumeric(dv)) ? 1 : 0;
				}
			}
			r->mib[(size_t)n * g->nmany + m] = iv;
			r->mb[(size_t)n * g->nmany + m] = 0;
			continue;
		}
		if (g->many_bits[m] > 0 && g->many_stat[m]) {
			int64 iv = 1;
			for (int f = 0; f < g->many_nf[m][r->side]; f++) {
				bool null = true;
				const AttrNumber at = g->many_att[m][r->side][f];
				const Datum dv = slot_getattr(slot, at, &null);
				if (null) {
					r->nb[n] |= (uint64)1 << m;
					iv = 0;
					break;
				}
				const int pw = g->many_pow[m] >> (2 * (2 * r->side + f)) & 3;
				const int64 v = pw ? datum_int(dv, TupleDescAttr(slot->tts_tupleDescriptor, at - 1)->atttypid) : 1;
				iv *= pw == 2 ? v * v : v;
			}
			r->mib[(size_t)n * g->nmany + m] = iv;
			r->mb[(size_t)n * g->nmany + m] = 0;
			continue;
		}
		if (g->many_bits[m] > 0) {
			int64 iv = 1;
			if (g->many_nf[m][r->side] == 1) {
				bool null = true;
				const AttrNumber at = g->many_att[m][r->side][0];
				const Datum dv = at > 0 ? slot_getattr(slot, at, &null) : r->mval[-1 - at];
				const Oid t = at > 0 ? TupleDescAttr(slot->tts_tupleDescriptor, at - 1)->atttypid : r->mtype[-1 - at];
				null = at > 0 ? null : r->mnull[-1 - at];
				if (null) {
					if (!g->many_null) {
						elog(ERROR, "tessera: NULL group keys or values");
					}
					r->nb[n] |= (uint64)1 << m;
					iv = 0;
				} else {
					if (OidIsValid(g->many_text[m])) {
						text *tv = DatumGetTextPP(dv);
						iv = tessera_dict_code(s->dm[m], VARDATA_ANY(tv), VARSIZE_ANY_EXHDR(tv));
						if (iv < 0) {
							elog(ERROR, "tessera: out of memory");
						}
					} else if (g->many_dec[m] && !g->many_op[m] && !g->many_distinct[m]) {
						if (numeric_is_nan(DatumGetNumeric(dv))) {
							r->nb[n] |= (uint64)1 << m;
							iv = 0;
						} else {
							iv = numeric_scaled(dv, r->mpow[m]);
						}
					} else if (g->many_dec[m]) {
						iv = numeric_is_nan(DatumGetNumeric(dv)) ? PG_INT64_MAX : numeric_scaled(dv, r->mpow[m]);
					} else if (t == FLOAT8OID || t == FLOAT4OID) {
						iv = float_key(t == FLOAT8OID ? DatumGetFloat8(dv) : (double)DatumGetFloat4(dv));
					} else {
						iv = datum_int(dv, t);
					}
				}
			}
			r->mib[(size_t)n * g->nmany + m] = iv;
			r->mb[(size_t)n * g->nmany + m] = 0;
			continue;
		}
		double p = 1.0;
		uint64 mark = 0;
		bool is_null = false;
		for (int f = 0; f < g->many_nf[m][r->side]; f++) {
			bool null = true;
			const AttrNumber at = g->many_att[m][r->side][f];
			const Datum dv = at > 0 ? slot_getattr(slot, at, &null) : r->mval[-1 - at];
			null = at > 0 ? null : r->mnull[-1 - at];
			if (null) {
				if (!g->many_null) {
					elog(ERROR, "tessera: NULL group keys or values");
				}
				is_null = true;
				break;
			}
			if (g->many_count[m]) {
				continue;
			}
			const double fv = DatumGetFloat8(dv), q = p * fv;
			s->many_nonfinite[m] = s->many_nonfinite[m] || !isfinite(fv);
			if (!mark && isinf(q) && !isinf(p) && !isinf(fv)) {
				mark = TESSERA_C_ROW_VALUE_OVERFLOW;
			} else if (!mark && q == 0 && p != 0 && fv != 0) {
				mark = TESSERA_C_ROW_VALUE_UNDERFLOW;
			}
			p = q;
		}
		if (isnan(p)) {
			p = (double)NAN;
		}
		if (is_null) {
			r->nb[n] |= (uint64)1 << m;
			p = g->many_count[m] ? 1.0 : 0.0;
		}
		if (mark) {
			memcpy(&p, &mark, sizeof p);
		}
		r->mb[(size_t)n * g->nmany + m] = p;
	}
	for (int m = 0; m < g->nmany; m++) {
		if (g->many_fside[m] == r->side + 1 && (r->mnull[g->many_fexpr[m]] || !DatumGetBool(r->mval[g->many_fexpr[m]]))) {
			const bool ints = g->many_bits[m] > 0 || g->many_nan[m];
			r->nb[n] |= (uint64)1 << m;
			r->mb[(size_t)n * g->nmany + m] = !ints && g->many_count[m] ? 1.0 : 0.0;
			if (r->mib) {
				r->mib[(size_t)n * g->nmany + m] = 0;
			}
		}
	}
	if (kn) {
		MemoryContextSwitchTo(old);
		if (xn) {
			elog(ERROR, "tessera: NULL group keys or values");
		}
		if (tessera_c_add_many_null_key(s->q, &r->xb[n], &r->mb[(size_t)n * g->nmany],
		                                r->mib ? (const int64_t *)&r->mib[(size_t)n * g->nmany] : NULL,
		                                (const uint64_t *)&r->nb[n], 1) != 0 ||
		    (g->nrow && tessera_c_add_many_filter(s->q, 0, (const int64_t *)&r->fb[(size_t)n * g->nrow], 1) != 0)) {
			elog(ERROR, "tessera: out of memory");
		}
		return;
	}
	Datum vd = 0;
	if (r->vstate) {
		ec->ecxt_scantuple = slot;
		vd = ExecEvalExpr(r->vstate, ec, &vn);
	} else if (d->vatt) {
		vd = slot_getattr(slot, d->vatt, &vn);
	}
	const bool nan = r->dec && !vn && numeric_is_nan(DatumGetNumeric(vd));
	if (s->collect) {
		bool found;
		hash_search(s->collect, &r->kb[n], HASH_FIND, &found);
		MemoryContextSwitchTo(old);
		if (found) {
			nan_collect(s, r->kb[n], r->xb[n], nan);
		}
		return;
	}
	if (nan) {
		r->vib[n] = 0;
		MemoryContext k = MemoryContextSwitchTo(s->css.ss.ps.state->es_query_cxt);
		if (!s->nan_keys[r->side]) {
			HASHCTL ctl = {.keysize = sizeof(int64), .entrysize = sizeof(int64)};
			s->nan_keys[r->side] = hash_create("tessera NaN keys", 64, &ctl, HASH_ELEM | HASH_BLOBS);
		}
		hash_search(s->nan_keys[r->side], &r->kb[n], HASH_ENTER, NULL);
		MemoryContextSwitchTo(k);
	} else if (r->dec && !vn) {
		r->vib[n] = numeric_scaled(vd, r->pow);
	}
	double fv = 1.0;
	if (g->has_v && !int_v && (d->vatt || d->vexpr) && !vn) {
		fv = datum_double(vd, d->vtype);
		s->nonfinite = s->nonfinite || !isfinite(fv);
	}
	MemoryContextSwitchTo(old);
	if (xn || vn) {
		elog(ERROR, "tessera: NULL group keys or values");
	}
	if (g->has_v && int_v) {
		r->vib[n] = r->dec ? r->vib[n] : d->vatt || d->vexpr ? datum_int(vd, d->vtype) : 1;
	} else if (g->has_v) {
		r->vb[n] = fv;
	}
	if (++r->n == SCAN_BATCH) {
		side_rows_add(s, r, int_v);
	}
}

static void scan_rows(TesseraState *s, const TesseraSide *const *ds, const int *sides, tessera_dict_c *const *dgs, int nr,
                      Relation rel, PlanState *child, bool int_v) {
	MemoryContext rowcxt = AllocSetContextCreate(CurrentMemoryContext, "tessera scan", ALLOCSET_DEFAULT_SIZES);
	TupleTableSlot *slot = rel ? table_slot_create(rel, NULL) : NULL;
	TableScanDesc sd = rel ? table_beginscan(rel, GetActiveSnapshot(), 0, NULL) : NULL;
	ExprContext *ec = CreateExprContext(s->css.ss.ps.state);
	ExprState *qual = NULL;
	if (ds[0]->quals) {
		List *q = (List *)copyObject(ds[0]->quals);
		fix_opfuncids((Node *)q);
		qual = ExecInitQual(q, NULL);
	}
	SideRows rs[2];
	for (int i = 0; i < nr; i++) {
		side_rows_init(s, &rs[i], ds[i], sides[i], dgs[i], int_v);
	}
	StringInfoData buf;
	initStringInfo(&buf);
	int rows = 0;
	for (;;) {
		if (rel) {
			if (!table_scan_getnextslot(sd, ForwardScanDirection, slot)) {
				break;
			}
		} else {
			slot = ExecProcNode(child);
			if (TupIsNull(slot)) {
				break;
			}
		}
		CHECK_FOR_INTERRUPTS();
		if (qual) {
			ec->ecxt_scantuple = slot;
			const bool keep = ExecQual(qual, ec);
			ResetExprContext(ec);
			if (!keep) {
				continue;
			}
		}
		for (int i = 0; i < nr; i++) {
			side_rows_tuple(s, &rs[i], slot, ec, rowcxt, &buf, int_v);
		}
		if (++rows == SCAN_BATCH) {
			rows = 0;
			MemoryContextReset(rowcxt);
		}
	}
	for (int i = 0; i < nr; i++) {
		if (!s->collect) {
			side_rows_add(s, &rs[i], int_v);
		}
		pfree(rs[i].kb);
		pfree(rs[i].xb);
		if (rs[i].vb) {
			pfree(rs[i].vb);
		}
		if (rs[i].vib) {
			pfree(rs[i].vib);
		}
		if (rs[i].mb) {
			pfree(rs[i].mb);
		}
		if (rs[i].nb) {
			pfree(rs[i].nb);
		}
		if (rs[i].mib) {
			pfree(rs[i].mib);
		}
	}
	FreeExprContext(ec, true);
	if (rel) {
		table_endscan(sd);
		ExecDropSingleTupleTableSlot(slot);
	}
	pfree(buf.data);
	MemoryContextDelete(rowcxt);
}

static void scan_one(TesseraState *s, const TesseraSide *d, Relation rel, PlanState *child, int side, bool int_v,
                     tessera_dict_c *dg) {
	scan_rows(s, &d, &side, &dg, 1, rel, child, int_v);
}

typedef struct {
	int64 k, x;
	bool nan;
} NanRow;

static int nan_row_cmp(const void *a, const void *b) {
	const int64 ka = ((const NanRow *)a)->k, kb = ((const NanRow *)b)->k;
	return ka < kb ? -1 : ka > kb ? 1 : 0;
}

static void nan_cell(TesseraState *s, int64 x, int64 y) {
	int64 c[2] = {x, y};
	hash_search(s->nan_cells, c, HASH_ENTER, NULL);
}

static void nan_cells_build(TesseraState *s, bool int_v) {
	const TesseraGeneral *g = &s->g;
	MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.state->es_query_cxt);
	HASHCTL kc = {.keysize = sizeof(int64), .entrysize = sizeof(int64)};
	HTAB *keys = hash_create("tessera NaN read keys", 64, &kc, HASH_ELEM | HASH_BLOBS);
	for (int i = 0; i < 2; i++) {
		if (s->nan_keys[i]) {
			HASH_SEQ_STATUS st;
			int64 *k;
			hash_seq_init(&st, s->nan_keys[i]);
			while ((k = (int64 *)hash_seq_search(&st)) != NULL) {
				hash_search(keys, k, HASH_ENTER, NULL);
			}
		}
	}
	HASHCTL cc = {.keysize = 2 * sizeof(int64), .entrysize = 2 * sizeof(int64)};
	s->nan_cells = hash_create("tessera NaN cells", 64, &cc, HASH_ELEM | HASH_BLOBS);
	const int nsides = g->symmetric ? 1 : 2;
	NanRow *rows[2] = {NULL, NULL};
	int nrows[2] = {0, 0};
	for (int side = 0; side < nsides; side++) {
		const TesseraSide *d = &g->side[side];
		if (d->child >= 0) {
			ExecReScan((PlanState *)list_nth(s->css.custom_ps, d->child));
		}
		s->coll_n = 0;
		s->collect = keys;
		scan_side(s, d, side, int_v, side ? s->dy : s->dx);
		s->collect = NULL;
		rows[side] = palloc_extended(sizeof(NanRow) * Max(s->coll_n, 1), MCXT_ALLOC_HUGE);
		for (int i = 0; i < s->coll_n; i++) {
			rows[side][i] = (NanRow){s->coll_k[i], s->coll_x[i], s->coll_nan[i]};
		}
		nrows[side] = s->coll_n;
		qsort(rows[side], nrows[side], sizeof(NanRow), nan_row_cmp);
	}
	MemoryContextSwitchTo(old);
	const int o = g->symmetric ? 0 : 1;
	int a = 0, b = 0;
	while (a < nrows[0] && b < nrows[o]) {
		const int64 k = rows[0][a].k;
		if (rows[o][b].k < k) {
			b++;
			continue;
		}
		if (rows[o][b].k > k) {
			a++;
			continue;
		}
		int ae = a, be = b;
		while (ae < nrows[0] && rows[0][ae].k == k) {
			ae++;
		}
		while (be < nrows[o] && rows[o][be].k == k) {
			be++;
		}
		for (int i = a; i < ae; i++) {
			for (int j = b; j < be; j++) {
				if (rows[0][i].nan || rows[o][j].nan) {
					nan_cell(s, rows[0][i].x, rows[o][j].x);
					if (g->symmetric) {
						nan_cell(s, rows[o][j].x, rows[0][i].x);
					}
				}
			}
			CHECK_FOR_INTERRUPTS();
		}
		a = ae;
		b = be;
	}
}

static int pair_pass(void *ctx, int64_t a, int64_t b);

static bool same_rows(const TesseraSide *x, const TesseraSide *y) {
	if (x->child >= 0 || y->child >= 0 || x->inh || y->inh || x->relid != y->relid) {
		return false;
	}
	List *qy = (List *)copyObject(y->quals);
	ChangeVarNodes((Node *)qy, y->rti, x->rti, 0);
	return equal(qy, x->quals);
}

static void raise_float_errors(const TesseraState *s) {
	const int e = tessera_c_float_errors(s->q);
	if (e & 1) {
		ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("value out of range: overflow")));
	}
	if (e & 2) {
		ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("value out of range: underflow")));
	}
}

static void tessera_run_general(TesseraState *s) {
	const TesseraGeneral *g = &s->g;
	const TesseraSide *x = &g->side[0], *y = &g->side[1];
	s->q = g->symmetric ? tessera_c_new(g->has_v) : tessera_c_new_cross(g->has_v);
	if (s->q && g->nmany > 0) {
		tessera_c_set_many(s->q, (size_t)g->nmany, many_pair_op(g));
		if (g->nrow) {
			int ops[TESSERA_C_MAX_ROW_FILTERS];
			for (int c = 0; c < g->nrow; c++) {
				ops[c] = g->row_op[c] == 6 ? 5 : g->row_op[c];
			}
			tessera_c_set_many_row_filters(s->q, ops, (size_t)g->nrow);
		}
		for (int m = 0; m < g->nmany; m++) {
			if (g->many_bits[m] > 0) {
				tessera_c_set_many_int(s->q, (size_t)m, 1);
			}
			if (g->many_op[m]) {
				tessera_c_set_many_op(s->q, (size_t)m, g->many_op[m]);
			}
			if (g->many_combine[m]) {
				tessera_c_set_many_combine(s->q, (size_t)m, g->many_combine[m]);
			}
			if (g->many_distinct[m]) {
				tessera_c_set_many_distinct(s->q, (size_t)m, g->many_distinct[m]);
			}
			if (g->many_avg[m] && g->many_bits[m] == 0) {
				tessera_c_set_many_accum(s->q, (size_t)m, 1);
			}
		}
	}
	if (!s->q || (general_dict(x->nk, x->ktype) && !(s->dk = tessera_dict_new())) ||
	    (group_dict(x) && !(s->dx = tessera_dict_new())) || (!g->symmetric && group_dict(y) && !(s->dy = tessera_dict_new()))) {
		elog(ERROR, "tessera: out of memory");
	}
	for (int m = 0; m < g->nmany; m++) {
		if (OidIsValid(g->many_text[m]) && !(s->dm[m] = tessera_dict_new())) {
			elog(ERROR, "tessera: out of memory");
		}
	}
	const bool int_v = g->has_v && (!(x->vatt || x->vexpr) || ((int_type(x->vtype) || x->vtype == NUMERICOID) && !x->vcast)) &&
	                   (!(y->vatt || y->vexpr) || ((int_type(y->vtype) || y->vtype == NUMERICOID) && !y->vcast));
	instr_time t_read, t_run;
	INSTR_TIME_SET_CURRENT(t_read);
	if (!g->symmetric && same_rows(x, y)) {
		Relation rel = table_open(x->relid, AccessShareLock);
		if (rel->rd_rel->relkind == RELKIND_RELATION) {
			const TesseraSide *ds[2] = {x, y};
			const int sides[2] = {0, 1};
			tessera_dict_c *dgs[2] = {s->dx, s->dy};
			scan_rows(s, ds, sides, dgs, 2, rel, NULL, int_v);
		}
		table_close(rel, NoLock);
	} else {
		scan_side(s, x, 0, int_v, s->dx);
		if (!g->symmetric) {
			scan_side(s, y, 1, int_v, s->dy);
		}
	}
	INSTR_TIME_SET_CURRENT(t_run);
	INSTR_TIME_SUBTRACT(t_run, t_read);
	if (g->outer) {
		const int64 code = y->ng == 0 ? 0 : outer_group_code(s, y);
		uint64 nulls = 0;
		double ov[TESSERA_MAXSUMS];
		int64 oiv[TESSERA_MAXSUMS];
		bool given = false;
		for (int m = 0; m < g->nmany; m++) {
			bool valued = g->many_nf[m][1] > 0 && !g->many_distinct[m];
			ov[m] = 1.0;
			oiv[m] = 1;
			for (int f = 0; valued && f < g->many_nf[m][1]; f++) {
				const AttrNumber at = g->many_att[m][1][f];
				Node *e = at < 0 ? (Node *)list_nth(g->many_expr[1], -1 - at) : NULL;
				bool null = true;
				const Datum d = e ? on_nulls(s, e, &null) : 0;
				valued = !null;
				if (valued && !g->many_count[m] && g->many_bits[m] > 0) {
					oiv[m] = datum_int(d, exprType(e));
				} else if (valued && !g->many_count[m]) {
					ov[m] *= DatumGetFloat8(d);
					s->many_nonfinite[m] = s->many_nonfinite[m] || !isfinite(DatumGetFloat8(d));
				}
			}
			if (!valued) {
				ov[m] = 1.0;
				oiv[m] = 1;
			}
			if (g->many_nan[m] && g->many_nf[m][1] == 0) {
				oiv[m] = 0;
				valued = true;
			}
			given = given || valued;
			nulls |= g->many_nf[m][1] > 0 && !valued ? (uint64)1 << m : 0;
		}
		if (code < 0) {
			elog(ERROR, "tessera: out of memory");
		}
		tessera_c_set_many_outer(s->q, code, nulls);
		if (given) {
			tessera_c_set_many_outer_values(s->q, ov, (const int64_t *)oiv);
		}
	}
	if (s->dx) {
		tessera_c_set_xdict(s->q, s->dx);
	}
	if (s->dy) {
		tessera_c_set_ydict(s->q, s->dy);
	}
	for (int m = 0; m < g->nmany; m++) {
		if (s->dm[m] && !g->many_distinct[m]) {
			order_dict(s->dm[m], g->many_text[m]);
			tessera_c_set_many_dict(s->q, (size_t)m, s->dm[m], g->many_nf[m][0] == 1 ? 1 : 2);
		}
	}
	set_spill(s->q);
	tessera_c_set_stop(s->q, pg_should_stop, NULL);
	tessera_c_set_distinct_keys(s->q, g->distinct);
	tessera_c_set_two(s->q, g->two);
	const bool dec = (x->vatt && x->vtype == NUMERICOID) || (y->vatt && y->vtype == NUMERICOID);
	const int pb = dec ? 0 : Max(x->vatt || x->vexpr ? int_bits(x->vtype) : 16, y->vatt || y->vexpr ? int_bits(y->vtype) : 16);
	const bool float_v = !int_v && (g->has_v || g->nmany > 0);
	if (((int_v && pb) || float_v) && g->nfilter > 0) {
		tessera_c_set_pair_filter(s->q, pair_pass, s, float_v ? 64 : pb);
	}
	if (float_v) {
		tessera_c_set_float_errors(s->q, 1);
		tessera_c_set_float_accum(s->q, g->avgtype == FLOAT8OID);
	}
	if (s->row_err) {
		tessera_c_set_many_row_errors(s->q, 1);
	}
	const bool no_prune = s->nan_keys[0] || s->nan_keys[1];
	char err[256];
	instr_time t0;
	INSTR_TIME_SET_CURRENT(t0);
	if (g->group_topk > 0 && !no_prune) {
		tessera_c_set_group_top(s->q, g->group_topk, g->symmetric ? 0 : g->group_side == 0 ? 3 : 4);
	}
	int rc = tessera_c_run(s->q, 0, 1, no_prune ? 0 : (uint64_t)Max(g->minval, 0), !no_prune && g->topk > 0 ? g->topk : -1,
	                       query_threads(tessera_threads), tessera_frontier, tessera_verbose, err, sizeof err);
	if (rc != TESSERA_C_OK) {
		run_error(rc, err);
	}
	if (s->row_err && (tessera_c_float_errors(s->q) & 4)) {
		ereport(ERROR, (errcode(s->row_err == ARITH_DIV0 ? ERRCODE_DIVISION_BY_ZERO : ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
		                errmsg("%s", arith_error(s->row_err))));
	}
	if (float_v) {
		raise_float_errors(s);
	}
	for (int m = 0; m < g->nmany; m++) {
		if (g->many_bits[m] > 0 && !g->many_nan[m] && !g->many_stat[m]) {
			const int bits = g->many_bits[m] >= 16 ? g->many_bits[m] : 0;
			const int ov = tessera_c_many_overflow(s->q, (size_t)m, bits,
			                                       !g->many_avg[m] && ((Aggref *)list_nth(g->many_aggs, m))->aggtype == INT8OID ? 64 : 0);
			if (ov & 1) {
				ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				                errmsg(bits == 16 ? "smallint out of range" : bits == 32 ? "integer out of range" : "bigint out of range")));
			}
			if (ov & 2) {
				ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
			}
		}
	}
	if (tessera_verbose) {
		instr_time t1;
		INSTR_TIME_SET_CURRENT(t1);
		INSTR_TIME_SUBTRACT(t1, t0);
		elog(LOG, "tessera: general form: read %.3f s, run %.3f s", INSTR_TIME_GET_DOUBLE(t_run), INSTR_TIME_GET_DOUBLE(t1));
	}
	if (int_v) {
		const int ov = tessera_c_overflow(s->q, pb,
		                                  (g->two ? g->aggtype2 : g->aggtype) == INT8OID && g->nfilter == 0 ? 64 : 0);
		if (ov & 1) {
			ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
			                errmsg(pb == 16 ? "smallint out of range" : pb == 32 ? "integer out of range" : "bigint out of range")));
		}
		if (ov & 2) {
			ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
		}
		s->wide = tessera_c_wide(s->q) != 0;
	}
	if (s->nan_keys[0] || s->nan_keys[1]) {
		nan_cells_build(s, int_v);
	}
	s->ran = true;
}

typedef struct GroupVal {
	int64 i;
	const char *p;
	uint32 len;
	bool null;
} GroupVal;

static void float_result(bool nonfinite, double v) {
	if (!nonfinite && !isfinite(v)) {
		ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("value out of range: overflow")));
	}
}

static void group_values(TesseraState *s, int side, int64 v, GroupVal *out) {
	const TesseraSide *d = &s->g.side[side];
	for (int c = 0; c < d->ng; c++) {
		out[c].null = false;
	}
	if (!group_dict(d)) {
		out[0].i = v;
		return;
	}
	size_t len;
	const char *b = side && !s->g.symmetric ? tessera_c_ystr(s->q, v, &len) : tessera_c_xstr(s->q, v, &len);
	if (!group_tuples(d)) {
		out[0].p = b;
		out[0].len = (uint32)len;
		return;
	}
	size_t q = 0;
	for (int c = 0; c < d->ng; c++) {
		if (d->gnull[c] && b[q++] == 0) {
			out[c].null = true;
			continue;
		}
		if (bytes_type(d->gtype[c])) {
			memcpy(&out[c].len, b + q, sizeof(uint32));
			q += sizeof(uint32);
			out[c].p = b + q;
			q += out[c].len;
		} else {
			memcpy(&out[c].i, b + q, sizeof(int64));
			q += sizeof(int64);
		}
	}
}

static bool filter_pass(const GroupVal *a, const GroupVal *b, Oid coll, int op) {
	if (a->null || b->null) {
		return op == 5 && a->null != b->null;
	}
	int c;
	if (OidIsValid(coll)) {
		c = varstr_cmp(a->p, (int)a->len, b->p, (int)b->len, coll);
	} else {
		c = a->i < b->i ? -1 : a->i > b->i ? 1 : 0;
	}
	return op == 0 ? c < 0 : op == 1 ? c <= 0 : op == 2 ? c > 0 : op == 3 ? c >= 0 : c != 0;
}

static int pair_pass(void *ctx, int64_t a, int64_t b) {
	TesseraState *s = (TesseraState *)ctx;
	const TesseraGeneral *g = &s->g;
	GroupVal xv[TESSERA_MAXCOLS], yv[TESSERA_MAXCOLS];
	for (int o = 0; o < (g->symmetric ? 2 : 1); o++) {
		group_values(s, 0, o ? b : a, xv);
		group_values(s, 1, o ? a : b, yv);
		bool ok = true;
		for (int f = 0; f < g->nfilter && ok; f++) {
			ok = filter_pass(&xv[g->fx[f]], &yv[g->fy[f]], g->fcoll[f], g->fop[f]);
		}
		if (ok) {
			return 1;
		}
	}
	return 0;
}

static int read_ahead_rows(void) {
	long l1 = -1;
#ifdef _SC_LEVEL1_DCACHE_SIZE
	l1 = sysconf(_SC_LEVEL1_DCACHE_SIZE);
#endif
	if (l1 <= 0) {
		l1 = 48 * 1024;
	}
	return (int)Max(l1 / (2 * 2 * 64), 1);
}

static int read_ahead(TesseraState *s) {
	if (!s->rb_ready) {
		if (!s->rb_x0) {
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.state->es_query_cxt);
			s->rb_cap = read_ahead_rows();
			s->rb_x0 = palloc(sizeof(int64) * s->rb_cap);
			s->rb_x1 = palloc(sizeof(int64) * s->rb_cap);
			s->rb_vi = palloc(sizeof(int64) * s->rb_cap);
			s->rb_cnt = palloc(sizeof(int64) * s->rb_cap);
			s->rb_hi = palloc(sizeof(int64) * s->rb_cap);
			s->rb_lo = palloc(sizeof(uint64) * s->rb_cap);
			s->rb_vd = palloc(sizeof(double) * s->rb_cap);
			s->rb_many = s->general && s->g.nmany ? palloc(sizeof(double) * s->rb_cap * s->g.nmany) : NULL;
			s->rb_nulls = s->general && s->g.many_null ? palloc(sizeof(uint64_t) * s->rb_cap) : NULL;
			s->rb_isums = s->general && s->g.nmany ? palloc(sizeof(int64_t) * 2 * s->rb_cap * s->g.nmany) : NULL;
			MemoryContextSwitchTo(old);
		}
		s->rb_general = tessera_c_general(s->q) != 0;
		for (int i = 0; i < 2; i++) {
			if (s->general) {
				s->rb_dict[i] = group_dict(&s->g.side[i]) ? (i && !s->g.symmetric ? 2 : 1) : 0;
			} else {
				const bool second = s->p[P_CROSS] && i == 1;
				s->rb_dict[i] = str_type((Oid)s->p[second ? P_XTYPE2 : P_XTYPE]) ? (second ? 2 : 1) : 0;
			}
		}
		s->rb_ready = true;
	}
	size_t n;
	if (s->general && s->g.nmany > 0) {
		n = tessera_c_next_many2(s->q, s->rb_x0, s->rb_x1, s->rb_cnt, s->rb_many, s->rb_isums, s->rb_nulls, (size_t)s->rb_cap);
	} else if (s->general && s->g.two) {
		n = tessera_c_next_batch2(s->q, s->rb_x0, s->rb_x1, s->rb_cnt, s->rb_hi, s->rb_lo, s->rb_vd, (size_t)s->rb_cap);
	} else if (s->wide) {
		n = tessera_c_next_batch128(s->q, s->rb_x0, s->rb_x1, s->rb_hi, s->rb_lo, (size_t)s->rb_cap);
		for (size_t i = 0; i < n; i++) {
			s->rb_vi[i] = (int64_t)s->rb_lo[i];
			s->rb_vd[i] = (double)(__int128)(((unsigned __int128)(uint64_t)s->rb_hi[i] << 64) | s->rb_lo[i]);
		}
	} else {
		n = tessera_c_next_batch(s->q, s->rb_x0, s->rb_x1, s->rb_vi, s->rb_vd, (size_t)s->rb_cap);
	}
	for (size_t i = 0; i < n; i++) {
		for (int c = 0; c < 2; c++) {
			if (s->rb_dict[c]) {
				size_t len;
				const int64 x = c ? s->rb_x1[i] : s->rb_x0[i];
				const char *b = s->rb_dict[c] == 2 ? tessera_c_ystr(s->q, x, &len) : tessera_c_xstr(s->q, x, &len);
				if (b && len) {
					__builtin_prefetch(b);
					__builtin_prefetch(b + len - 1);
				}
			}
		}
	}
	s->rb_n = (int)n;
	s->rb_pos = 0;
	return (int)n;
}

static TupleTableSlot *tessera_next_general(TesseraState *s, TupleTableSlot *slot) {
	const TesseraGeneral *g = &s->g;
	GroupVal xv[TESSERA_MAXCOLS], yv[TESSERA_MAXCOLS];
	int64_t x0, x1, vi = 0, hi = 0, cnt = 0;
	uint64_t lo = 0;
	double vd = 0;
	const double *many_row = NULL;
	const int64_t *many_irow = NULL;
	uint64_t many_nulls = 0;
	int general = 0;
	for (;;) {
		if (s->rb_pos == s->rb_n && read_ahead(s) == 0) {
			if (g->side[0].ng == 0 && g->side[1].ng == 0 && !s->emitted) {
				s->emitted = true;
				for (int c = 0; c < s->ncol; c++) {
					slot->tts_values[c] = Int64GetDatum(0);
					slot->tts_isnull[c] = !s->zero[c];
				}
				return ExecStoreVirtualTuple(slot);
			}
			return slot;
		}
		const int r = s->rb_pos++;
		x0 = s->rb_x0[r];
		x1 = s->rb_x1[r];
		vd = s->rb_vd[r];
		if (g->nmany > 0) {
			cnt = s->rb_cnt[r];
			many_row = s->rb_many + (size_t)r * g->nmany;
			many_nulls = s->rb_nulls ? s->rb_nulls[r] : 0;
			many_irow = s->rb_isums + (size_t)r * g->nmany * 2;
		} else if (g->two) {
			cnt = s->rb_cnt[r];
			hi = s->rb_hi[r];
			lo = s->rb_lo[r];
		} else if (s->wide) {
			hi = s->rb_hi[r];
			lo = s->rb_lo[r];
			vi = s->rb_vi[r];
		} else {
			vi = s->rb_vi[r];
			general = s->rb_general;
		}
		group_values(s, 0, x0, xv);
		group_values(s, 1, x1, yv);
		bool ok = true;
		for (int f = 0; f < g->nfilter && ok; f++) {
			ok = filter_pass(&xv[g->fx[f]], &yv[g->fy[f]], g->fcoll[f], g->fop[f]);
		}
		if (ok) {
			break;
		}
		CHECK_FOR_INTERRUPTS();
	}
	s->emitted = true;
	if (g->nfilter > 0 && (g->two ? g->aggtype2 : g->aggtype) == INT8OID && (g->two || s->wide)) {
		const __int128 v = (__int128)(((unsigned __int128)(uint64_t)hi << 64) | lo);
		if (v < PG_INT64_MIN || v > PG_INT64_MAX) {
			ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
		}
	}
	const int vs = weight_scale(&g->side[0]) + weight_scale(&g->side[1]);
	bool nan = false;
	if (s->nan_cells) {
		int64 cell[2] = {x0, x1};
		hash_search(s->nan_cells, cell, HASH_FIND, &nan);
	}
	Datum nan_d = (Datum)0;
	if (nan) {
		MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
		nan_d = DirectFunctionCall3(numeric_in, CStringGetDatum("NaN"), ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1));
		MemoryContextSwitchTo(old);
	}
	for (int c = 0; c < s->ncol; c++) {
		int nh;
		const int k = s->kind[c];
		Datum d;
		if (k >= 300 && g->many_distinct[k - 300] && !(g->many_distinct[k - 300] & 4)) {
			d = Int64GetDatum(many_irow[2 * (k - 300)]);
		} else if (k >= 300 && g->many_count[k - 300]) {
			d = Int64GetDatum(many_nulls >> (k - 300) & 1 ? 0 : (int64)many_row[k - 300]);
		} else if (k >= 300 && (nh = nan_of(g, k - 300)) >= 0 && (many_irow[2 * nh] != 0 || many_irow[2 * nh + 1] != 0)) {
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			d = DirectFunctionCall3(numeric_in, CStringGetDatum("NaN"), ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1));
			MemoryContextSwitchTo(old);
		} else if (k >= 300 && many_nulls >> (k - 300) & 1) {
			slot->tts_values[c] = (Datum)0;
			slot->tts_isnull[c] = true;
			continue;
		} else if (k >= 300 && g->many_stat[k - 300] > 0) {
			const int m = k - 300, op = g->many_stat[m];
			const int64 n = (int64)many_row[m + (op >= 5 ? 5 : 2)];
			bool null = false;
			d = (Datum)0;
			if (op <= 4) {
#if defined(HAVE_INT128)
				static const PGFunction fin[] = {numeric_poly_var_pop, numeric_poly_var_samp, numeric_poly_stddev_pop,
				                                 numeric_poly_stddev_samp};
				null = (op == 2 || op == 4) && n <= 1;
				if (!null) {
					StatInt128State st;
					memset(&st, 0, sizeof st);
					st.calcSumX2 = true;
					st.N = n;
					st.sumX = (int128)(((uint128)(uint64)many_irow[2 * m + 1] << 64) | (uint64)many_irow[2 * m]);
					st.sumX2 = (int128)(((uint128)(uint64)many_irow[2 * m + 3] << 64) | (uint64)many_irow[2 * m + 2]);
					MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
					d = DirectFunctionCall1(fin[op - 1], PointerGetDatum(&st));
					MemoryContextSwitchTo(old);
				}
#else
				elog(ERROR, "tessera: a variance without 128-bit integers");
#endif
			} else {
				int64_t w[10];
				double v = 0;
				for (int j = 0; j < 5; j++) {
					w[2 * j] = many_irow[2 * (m + j)];
					w[2 * j + 1] = many_irow[2 * (m + j) + 1];
				}
				null = tessera_c_stat(op, n, w, &v) != 0;
				d = Float8GetDatum(v);
			}
			if (null) {
				slot->tts_values[c] = (Datum)0;
				slot->tts_isnull[c] = true;
				continue;
			}
		} else if (k >= 300 && g->many_avg[k - 300] && g->many_bits[k - 300] == 0) {
			float_result(s->many_nonfinite[k - 300], many_row[k - 300]);
			d = Float8GetDatum(many_row[k - 300] / many_row[k - 299]);
		} else if (k >= 300 && g->many_avg[k - 300] && g->many_dec[k - 300]) {
			const int m = k - 300;
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			d = DirectFunctionCall2(numeric_div,
			                        numeric_of_i128_scaled(many_irow[2 * m + 1], (uint64_t)many_irow[2 * m], g->many_dec[m] - 1),
			                        NumericGetDatum(int64_to_numeric((int64)many_row[m + 1])));
			MemoryContextSwitchTo(old);
		} else if (k >= 300 && g->many_avg[k - 300]) {
			const int m = k - 300;
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			d = DirectFunctionCall2(numeric_div, numeric_of_i128(many_irow[2 * m + 1], (uint64_t)many_irow[2 * m]),
			                        NumericGetDatum(int64_to_numeric((int64)many_row[m + 1])));
			MemoryContextSwitchTo(old);
		} else if (k >= 300 && OidIsValid(g->many_text[k - 300])) {
			size_t len = 0;
			const char *str = tessera_c_many_str(s->q, (size_t)(k - 300), many_irow[2 * (k - 300)], &len);
			if (!str) {
				elog(ERROR, "tessera: a minimum or maximum is no code of its strings");
			}
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			d = PointerGetDatum(cstring_to_text_with_len(str, (int)len));
			MemoryContextSwitchTo(old);
		} else if (k >= 300 && g->many_op[k - 300] && g->many_dec[k - 300]) {
			const int64 v = many_irow[2 * (k - 300)];
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			d = v == PG_INT64_MAX ? DirectFunctionCall3(numeric_in, CStringGetDatum("NaN"), ObjectIdGetDatum(InvalidOid),
			                                            Int32GetDatum(-1))
			                      : numeric_of_i128_scaled(v < 0 ? -1 : 0, (uint64_t)v, g->many_dec[k - 300] - 1);
			MemoryContextSwitchTo(old);
		} else if (k >= 300 && g->many_dec[k - 300] && !g->many_op[k - 300] && !g->many_distinct[k - 300]) {
			const int64_t lo = many_irow[2 * (k - 300)], hi = many_irow[2 * (k - 300) + 1];
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			d = numeric_of_i128_scaled(hi, (uint64_t)lo, g->many_dec[k - 300] - 1);
			MemoryContextSwitchTo(old);
		} else if (k >= 300 && g->many_op[k - 300] && g->many_bits[k - 300] > 0) {
			d = int_datum(many_irow[2 * (k - 300)], ((Aggref *)list_nth(g->many_aggs, k - 300))->aggtype);
		} else if (k >= 300 && g->many_bits[k - 300] > 0) {
			const int64_t lo = many_irow[2 * (k - 300)], hi = many_irow[2 * (k - 300) + 1];
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			d = ((Aggref *)list_nth(g->many_aggs, k - 300))->aggtype == INT8OID ? Int64GetDatum(lo)
			                                                                   : numeric_of_i128(hi, (uint64_t)lo);
			MemoryContextSwitchTo(old);
		} else if (k >= 300) {
			float_result(s->many_nonfinite[k - 300], many_row[k - 300]);
			d = Float8GetDatum(many_row[k - 300]);
		} else if (k == 2 && g->nmany > 0) {
			d = Int64GetDatum(cnt);
		} else if (nan && ((k == 4 && g->avgtype == NUMERICOID) || (k == 3 && g->aggtype2 == NUMERICOID) ||
		            (k == 2 && !g->two && g->aggtype == NUMERICOID))) {
			d = nan_d;
		} else if (k == 2 && g->two) {
			d = Int64GetDatum(cnt);
		} else if (k == 4) {
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			if (g->avgtype != NUMERICOID) {
				float_result(s->nonfinite, vd);
			}
			d = g->avgtype == NUMERICOID ? DirectFunctionCall2(numeric_div, numeric_of_i128_scaled(hi, lo, vs),
			                                                   NumericGetDatum(int64_to_numeric(cnt)))
			                             : Float8GetDatum(vd / (double)cnt);
			MemoryContextSwitchTo(old);
		} else if (k == 3) {
			if (g->aggtype2 == NUMERICOID) {
				MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
				d = numeric_of_i128_scaled(hi, lo, vs);
				MemoryContextSwitchTo(old);
			} else {
				if (g->aggtype2 == FLOAT8OID) {
					float_result(s->nonfinite, vd);
				}
				d = g->aggtype2 == FLOAT8OID ? Float8GetDatum(vd) : Int64GetDatum((int64)lo);
			}
		} else if (k == 2) {
			if (g->aggtype == NUMERICOID) {
				MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
				d = s->wide ? numeric_of_i128_scaled(hi, lo, vs) : numeric_of_i128_scaled(vi < 0 ? -1 : 0, (uint64_t)vi, vs);
				MemoryContextSwitchTo(old);
			} else {
				if (g->aggtype == FLOAT8OID) {
					float_result(s->nonfinite, general || s->wide ? vd : (double)vi);
				}
				d = g->aggtype == FLOAT8OID ? Float8GetDatum(general || s->wide ? vd : (double)vi) : Int64GetDatum(vi);
			}
		} else {
			const int side = k >= 200, i = k - (side ? 200 : 100);
			const Oid t = g->side[side].gtype[i];
			const GroupVal *v = side ? &yv[i] : &xv[i];
			if (v->null) {
				slot->tts_values[c] = (Datum)0;
				slot->tts_isnull[c] = true;
				continue;
			}
			if (str_type(t)) {
				MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
				d = PointerGetDatum(cstring_to_text_with_len(v->p, (int)v->len));
				MemoryContextSwitchTo(old);
			} else if (text_type(t)) {
				MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
				Oid in, ioparam;
				getTypeInputInfo(t, &in, &ioparam);
				d = OidInputFunctionCall(in, pnstrdup(v->p, v->len), ioparam, -1);
				MemoryContextSwitchTo(old);
			} else {
				d = int_datum(v->i, t);
			}
		}
		slot->tts_values[c] = d;
		slot->tts_isnull[c] = false;
	}
	return ExecStoreVirtualTuple(slot);
}

typedef struct DictSort {
	tessera_dict_c *d;
	Oid coll;
} DictSort;

static int dict_cmp(const void *a, const void *b, void *arg) {
	DictSort *ds = (DictSort *)arg;
	size_t la, lb;
	const char *sa = tessera_dict_str(ds->d, *(const int64 *)a, &la), *sb = tessera_dict_str(ds->d, *(const int64 *)b, &lb);
	return varstr_cmp(sa, (int)la, sb, (int)lb, ds->coll);
}

static void order_dict(tessera_dict_c *d, Oid coll) {
	const size_t n = tessera_dict_size(d);
	int64 *codes = palloc(sizeof(int64) * Max(n, 1)), *rank = palloc(sizeof(int64) * Max(n, 1));
	for (size_t c = 0; c < n; c++) {
		codes[c] = (int64)c;
	}
	DictSort ds = {d, coll};
	qsort_arg(codes, n, sizeof(int64), dict_cmp, &ds);
	for (size_t i = 0; i < n; i++) {
		rank[codes[i]] = (int64)i;
	}
	if (tessera_dict_set_order(d, (const int64_t *)rank, n) != 0) {
		elog(ERROR, "tessera: the collation's order of the group keys is not a permutation");
	}
	pfree(codes);
	pfree(rank);
}

static void tessera_run(TesseraState *s) {
	if (s->general) {
		tessera_run_general(s);
		return;
	}
	const bool has_v = s->p[P_VATT] != 0, cross = s->p[P_CROSS] != 0;
	const Oid kt = (Oid)s->p[P_KTYPE], xt = (Oid)s->p[P_XTYPE], yt = (Oid)s->p[P_XTYPE2];
	s->q = cross ? tessera_c_new_cross(has_v) : tessera_c_new(has_v);
	if (!s->q || (str_type(kt) && !(s->dk = tessera_dict_new())) || (str_type(xt) && !(s->dx = tessera_dict_new())) ||
	    (cross && str_type(yt) && !(s->dy = tessera_dict_new()))) {
		elog(ERROR, "tessera: out of memory");
	}
	const bool int_v = has_v && int_type((Oid)s->p[P_VTYPE]) && (!cross || int_type((Oid)s->p[P_VTYPE2]));
	scan_rel(s->q, s->dk, s->dx, (Oid)s->p[P_RELID], (AttrNumber)s->p[P_KATT], (AttrNumber)s->p[P_XATT],
	         (AttrNumber)s->p[P_VATT], kt, xt, (Oid)s->p[P_VTYPE], 0, int_v, &s->nonfinite);
	if (cross) {
		scan_rel(s->q, s->dk, s->dy, (Oid)s->p[P_RELID2], (AttrNumber)s->p[P_KATT2], (AttrNumber)s->p[P_XATT2],
		         (AttrNumber)s->p[P_VATT2], (Oid)s->p[P_KTYPE2], yt, (Oid)s->p[P_VTYPE2], 1, int_v, &s->nonfinite);
	}
	if (s->dx && s->p[P_XCOLL]) {
		order_dict(s->dx, (Oid)s->p[P_XCOLL]);
	}
	if (s->dx) {
		tessera_c_set_xdict(s->q, s->dx);
	}
	if (s->dy) {
		tessera_c_set_ydict(s->q, s->dy);
	}
	set_spill(s->q);
	tessera_c_set_stop(s->q, pg_should_stop, NULL);
	tessera_c_set_distinct_keys(s->q, s->p[P_DISTINCT] != 0);
	char err[256];
	if (s->p[P_GROUP_TOPK] > 0) {
		tessera_c_set_group_top(s->q, s->p[P_GROUP_TOPK], (int)s->p[P_GROUP_OF]);
	}
	if (has_v && !int_v) {
		tessera_c_set_float_errors(s->q, 1);
	}
	int rc = tessera_c_run(s->q, (int)s->p[P_MODE], (int)s->p[P_COL0_SMALLER], (uint64_t)s->p[P_MINVAL],
	                       s->p[P_TOPK] > 0 ? s->p[P_TOPK] : -1,
	                       query_threads(tessera_threads), tessera_frontier, tessera_verbose, err, sizeof err);
	if (rc != TESSERA_C_OK) {
		run_error(rc, err);
	}
	if (has_v && !int_v) {
		raise_float_errors(s);
	}
	if (int_v) {
		const int pb = Max(int_bits((Oid)s->p[P_VTYPE]), int_bits(cross ? (Oid)s->p[P_VTYPE2] : (Oid)s->p[P_VTYPE]));
		const int ov = tessera_c_overflow(s->q, pb, (Oid)s->p[P_AGGTYPE] == INT8OID ? 64 : 0);
		if (ov & 1) {
			ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
			                errmsg(pb == 16 ? "smallint out of range" : pb == 32 ? "integer out of range" : "bigint out of range")));
		}
		if (ov & 2) {
			ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
		}
		s->wide = tessera_c_wide(s->q) != 0;
	}
	s->ran = true;
}

static Datum key_datum(TesseraState *s, int64 x, Oid t, int side) {
	if (str_type(t)) {
		size_t len;
		const char *p = side ? tessera_c_ystr(s->q, x, &len) : tessera_c_xstr(s->q, x, &len);
		MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
		Datum d = PointerGetDatum(cstring_to_text_with_len(p, (int)len));
		MemoryContextSwitchTo(old);
		return d;
	}
	return int_datum(x, t);
}

static TupleTableSlot *tessera_next(ScanState *ss) {
	TesseraState *s = (TesseraState *)ss;
	TupleTableSlot *slot = ss->ss_ScanTupleSlot;
	ExecClearTuple(slot);
	if (!s->ran) {
		tessera_run(s);
	}
	if (s->general) {
		return tessera_next_general(s, slot);
	}
	int64_t x0, x1, vi, hi = 0;
	uint64_t lo = 0;
	double vd = 0;
	int general = 0;
	if (s->rb_pos == s->rb_n && read_ahead(s) == 0) {
		return slot;
	}
	const int r = s->rb_pos++;
	x0 = s->rb_x0[r];
	x1 = s->rb_x1[r];
	vi = s->rb_vi[r];
	vd = s->rb_vd[r];
	if (s->wide) {
		hi = s->rb_hi[r];
		lo = s->rb_lo[r];
	} else {
		general = s->rb_general;
	}
	const Oid xt = (Oid)s->p[P_XTYPE], at = (Oid)s->p[P_AGGTYPE];
	for (int c = 0; c < s->ncol; c++) {
		Datum d;
		if (s->kind[c] == 2 && at == NUMERICOID) {
			MemoryContext old = MemoryContextSwitchTo(s->css.ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
			d = s->wide ? numeric_of_i128(hi, lo) : NumericGetDatum(int64_to_numeric(vi));
			MemoryContextSwitchTo(old);
		} else if (s->kind[c] == 2) {
			if (at == FLOAT8OID) {
				float_result(s->nonfinite, general || s->wide ? vd : (double)vi);
			}
			d = at == FLOAT8OID ? Float8GetDatum(general || s->wide ? vd : (double)vi) : Int64GetDatum(vi);
		} else {
			const int side = s->p[P_CROSS] && s->kind[c] == 1;
			d = key_datum(s, s->kind[c] == 0 ? x0 : x1, side ? (Oid)s->p[P_XTYPE2] : xt, side);
		}
		slot->tts_values[c] = d;
		slot->tts_isnull[c] = false;
	}
	return ExecStoreVirtualTuple(slot);
}

static bool tessera_recheck(ScanState *ss, TupleTableSlot *slot) {
	return true;
}

static TupleTableSlot *tessera_exec(CustomScanState *node) {
	return ExecScan(&node->ss, (ExecScanAccessMtd)tessera_next, (ExecScanRecheckMtd)tessera_recheck);
}

static void tessera_end(CustomScanState *node) {
	ListCell *lc;
	foreach (lc, node->custom_ps) {
		ExecEndNode((PlanState *)lfirst(lc));
	}
	tessera_release(node);
}

static void tessera_rescan(CustomScanState *node) {
	TesseraState *s = (TesseraState *)node;
	bool again = false;
	ListCell *lc;
	foreach (lc, node->custom_ps) {
		PlanState *c = (PlanState *)lfirst(lc);
		if (node->ss.ps.chgParam != NULL) {
			UpdateChangedParamSet(c, node->ss.ps.chgParam);
		}
		again = again || c->chgParam != NULL;
	}
	s->rb_n = s->rb_pos = 0;
	s->emitted = false;
	if (!again) {
		if (s->q) {
			tessera_c_rewind(s->q);
		}
		return;
	}
	foreach (lc, node->custom_ps) {
		PlanState *c = (PlanState *)lfirst(lc);
		if (c->chgParam == NULL) {
			ExecReScan(c);
		}
	}
	tessera_release(s);
	s->ran = false;
	s->rb_ready = false;
	s->nonfinite = false;
	memset(s->many_nonfinite, 0, sizeof s->many_nonfinite);
	s->row_err = 0;
}

static void tessera_explain(CustomScanState *node, List *ancestors, ExplainState *es) {
	TesseraState *s = (TesseraState *)node;
	static const char *modes[] = {"all ordered pairs", "x_a < x_b", "x_a <= x_b", "x_a <> x_b"};
	if (s->general) {
		const TesseraGeneral *g = &s->g;
		ExplainPropertyText("Tessera pairs", g->symmetric ? "self-join, both orders"
		                                     : g->outer ? "left join of two inputs" : "cross product of two inputs", es);
		if (g->two) {
			bool has[5] = {false, false, false, false, false};
			for (int c = 0; c < s->ncol; c++) {
				if (s->kind[c] >= 2 && s->kind[c] <= 4) {
					has[s->kind[c]] = true;
				}
			}
			char agg[96] = "";
			if (has[2]) {
				strlcat(agg, g->distinct ? "COUNT(DISTINCT a.k)" : "COUNT(*)", sizeof agg);
			}
			if (has[3]) {
				strlcat(agg, has[2] ? ", SUM(a.v * b.w)" : "SUM(a.v * b.w)", sizeof agg);
			}
			if (has[4]) {
				strlcat(agg, has[2] || has[3] ? ", AVG(a.v * b.w)" : "AVG(a.v * b.w)", sizeof agg);
			}
			ExplainPropertyText("Tessera aggregate", agg, es);
		} else {
			ExplainPropertyText("Tessera aggregate",
			                    g->has_v ? "SUM(a.v * b.w)" : g->distinct ? "COUNT(DISTINCT a.k)" : "COUNT(*)", es);
		}
		ExplainPropertyInteger("Tessera key columns", NULL, g->side[0].nk, es);
		ExplainPropertyInteger("Tessera group columns", NULL, g->side[0].ng + g->side[1].ng, es);
		ExplainPropertyInteger("Tessera input filters", NULL, list_length(g->side[0].quals) + list_length(g->side[1].quals), es);
		if (g->nfilter > 0) {
			ExplainPropertyInteger("Tessera row filters", NULL, g->nfilter, es);
		}
		if (g->minval > 0) {
			ExplainPropertyInteger("Tessera HAVING prune below", NULL, g->minval, es);
		}
		if (g->topk > 0) {
			ExplainPropertyInteger("Tessera top-k prune", NULL, g->topk, es);
		}
		if (g->group_topk > 0) {
			ExplainPropertyInteger("Tessera rank prune", NULL, g->group_topk, es);
		}
		ExplainPropertyText("Tessera core", psprintf("%s (%s)", tessera_c_version(), tessera_c_isa()), es);
		return;
	}
	ExplainPropertyText("Tessera pairs", s->p[P_CROSS] ? "cross product of two inputs" : modes[s->p[P_MODE] % 4], es);
	ExplainPropertyText("Tessera aggregate",
	                    s->p[P_VATT] ? "SUM(a.v * b.v)" : s->p[P_DISTINCT] ? "COUNT(DISTINCT a.k)" : "COUNT(*)", es);
	if (s->p[P_MINVAL] > 0) {
		ExplainPropertyInteger("Tessera HAVING prune below", NULL, s->p[P_MINVAL], es);
	}
	if (s->p[P_TOPK] > 0) {
		ExplainPropertyInteger("Tessera top-k prune", NULL, s->p[P_TOPK], es);
	}
	if (s->p[P_GROUP_TOPK] > 0) {
		ExplainPropertyInteger("Tessera rank prune", NULL, s->p[P_GROUP_TOPK], es);
	}
	ExplainPropertyText("Tessera core", psprintf("%s (%s)", tessera_c_version(), tessera_c_isa()), es);
}

PG_FUNCTION_INFO_V1(tessera_sim);
PG_FUNCTION_INFO_V1(tessera_sim_text);

static AttrNumber sim_column(Oid relid, int arg, FunctionCallInfo fcinfo, Oid *type, Oid *coll) {
	if (PG_ARGISNULL(arg)) {
		elog(ERROR, "tessera_sim: argument %d is NULL", arg + 1);
	}
	char *name = text_to_cstring(PG_GETARG_TEXT_PP(arg));
	AttrNumber att = get_attnum(relid, name);
	if (att <= 0) {
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_COLUMN),
		                errmsg("tessera_sim: column \"%s\" of relation \"%s\" does not exist", name, get_rel_name(relid))));
	}
	if (pg_class_aclcheck(relid, GetUserId(), ACL_SELECT) != ACLCHECK_OK &&
	    pg_attribute_aclcheck(relid, att, GetUserId(), ACL_SELECT) != ACLCHECK_OK) {
		aclcheck_error(ACLCHECK_NO_PRIV, get_relkind_objtype(get_rel_relkind(relid)), get_rel_name(relid));
	}
	if (check_enable_rls(relid, InvalidOid, true) != RLS_NONE) {
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
		                errmsg("tessera_sim: relation \"%s\" has row-level security, which tessera_sim does not apply",
		                       get_rel_name(relid))));
	}
	if (get_attgenerated(relid, att) == ATTRIBUTE_GENERATED_VIRTUAL) {
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
		                errmsg("tessera_sim: column \"%s\" is a virtual generated column, which has no stored values", name)));
	}
	Oid typmod_coll;
	int32 typmod;
	get_atttypetypmodcoll(relid, att, type, &typmod, &typmod_coll);
	*coll = typmod_coll;
	return att;
}

static Datum sim_run(FunctionCallInfo fcinfo, bool text_items) {
	const char *fn = text_items ? "tessera_sim_text" : "tessera_sim";
	for (int a = 0; a < 5; a++) {
		if (PG_ARGISNULL(a)) {
			elog(ERROR, "%s: argument %d is NULL", fn, a + 1);
		}
	}
	if (!tessera_c_supported()) {
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
		                errmsg("%s: this CPU lacks x86-64-v3 (AVX2, BMI2, FMA), which Tessera needs", fn)));
	}
	const Oid relid = PG_GETARG_OID(0);
	LockRelationOid(relid, AccessShareLock);
	const char relkind = get_rel_relkind(relid);
	if ((relkind != RELKIND_RELATION && relkind != RELKIND_MATVIEW) || has_subclass(relid)) {
		elog(ERROR, "%s: \"%s\" is not a table without inheritance children", fn, get_rel_name(relid));
	}
	if (relkind == RELKIND_MATVIEW) {
		Relation r = table_open(relid, NoLock);
		const bool populated = RelationIsPopulated(r);
		table_close(r, NoLock);
		if (!populated) {
			ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
			                errmsg("materialized view \"%s\" has not been populated", get_rel_name(relid)),
			                errhint("Use the REFRESH MATERIALIZED VIEW command.")));
		}
	}
	Oid kt, xt, vt = InvalidOid, kc, xc, vc;
	const AttrNumber ka = sim_column(relid, 1, fcinfo, &kt, &kc), xa = sim_column(relid, 2, fcinfo, &xt, &xc);
	const AttrNumber va = PG_ARGISNULL(5) ? 0 : sim_column(relid, 5, fcinfo, &vt, &vc);
	if (!key_ok(kt, kc)) {
		elog(ERROR, "%s: k must be an integer, or text or varchar with a deterministic collation", fn);
	}
	if (text_items ? !(str_type(xt) && key_ok(xt, xc)) : !int_type(xt)) {
		if (text_items) {
			elog(ERROR, "%s: x must be text or varchar with a deterministic collation (tessera_sim takes integers)", fn);
		}
		elog(ERROR, "%s: x must be an integer (tessera_sim_text takes strings)", fn);
	}
	if (va && !(int_type(vt) || vt == FLOAT4OID || vt == FLOAT8OID)) {
		elog(ERROR, "%s: v must be an integer or a float", fn);
	}
	const char *ms = text_to_cstring(PG_GETARG_TEXT_PP(3));
	const int measure = !strcmp(ms, "cosine") ? 1 : !strcmp(ms, "jaccard") ? 2 : !strcmp(ms, "dice") ? 3
	                    : !strcmp(ms, "overlap") ? 4 : 0;
	if (!measure) {
		elog(ERROR, "%s: measure is 'cosine', 'jaccard', 'dice' or 'overlap'", fn);
	}
	const char *md = PG_ARGISNULL(6) ? "lt" : text_to_cstring(PG_GETARG_TEXT_PP(6));
	const int mode = !strcmp(md, "full") ? 0 : !strcmp(md, "lt") ? 1 : !strcmp(md, "le") ? 2 : !strcmp(md, "ne") ? 3 : -1;
	if (mode < 0) {
		elog(ERROR, "%s: mode is 'lt', 'le', 'full' or 'ne'", fn);
	}
	const int threads = query_threads(!PG_ARGISNULL(7) && PG_GETARG_INT32(7) > 0 ? PG_GETARG_INT32(7) : tessera_threads);
	InitMaterializedSRF(fcinfo, 0);
	ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
	tessera_query_c *q = tessera_c_new(va != 0);
	tessera_dict_c *volatile dk = NULL, *volatile dx = NULL;
	PG_TRY();
	{
		if (!q || (str_type(kt) && !(dk = tessera_dict_new())) || (text_items && !(dx = tessera_dict_new()))) {
			elog(ERROR, "%s: out of memory", fn);
		}
		scan_rel(q, dk, dx, relid, ka, xa, va, kt, xt, vt, 0, false, NULL);
		if (dx) {
			tessera_c_set_xdict(q, dx);
		}
		tessera_c_set_similarity(q, measure, PG_GETARG_FLOAT8(4));
		set_spill(q);
		tessera_c_set_stop(q, pg_should_stop, NULL);
		char err[256];
		const int rc = tessera_c_run(q, mode, 1, 0, -1, threads, tessera_frontier, tessera_verbose, err, sizeof err);
		if (rc != TESSERA_C_OK) {
			run_error(rc, err);
		}
		int64_t x0, x1, vi;
		double vd;
		int general;
		Datum values[3];
		bool nulls[3] = {false, false, false};
		MemoryContext rowcxt = AllocSetContextCreate(CurrentMemoryContext, "tessera_sim rows", ALLOCSET_DEFAULT_SIZES);
		while (tessera_c_next(q, &x0, &x1, &vi, &vd, &general)) {
			MemoryContext old = MemoryContextSwitchTo(rowcxt);
			if (text_items) {
				size_t l0, l1;
				const char *p0 = tessera_c_xstr(q, x0, &l0), *p1 = tessera_c_xstr(q, x1, &l1);
				values[0] = PointerGetDatum(cstring_to_text_with_len(p0, (int)l0));
				values[1] = PointerGetDatum(cstring_to_text_with_len(p1, (int)l1));
			} else {
				values[0] = Int64GetDatum(x0);
				values[1] = Int64GetDatum(x1);
			}
			values[2] = Float8GetDatum(vd);
			tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
			MemoryContextSwitchTo(old);
			MemoryContextReset(rowcxt);
			CHECK_FOR_INTERRUPTS();
		}
		MemoryContextDelete(rowcxt);
	}
	PG_FINALLY();
	{
		if (q) {
			tessera_c_free(q);
		}
		if (dk) {
			tessera_dict_free(dk);
		}
		if (dx) {
			tessera_dict_free(dx);
		}
	}
	PG_END_TRY();
	return (Datum)0;
}

Datum tessera_sim(PG_FUNCTION_ARGS) {
	return sim_run(fcinfo, false);
}

Datum tessera_sim_text(PG_FUNCTION_ARGS) {
	return sim_run(fcinfo, true);
}

static void
enabled_assign(bool newval, void *extra)
{
	(void)extra;
	if (newval != tessera_enabled) {
		ResetPlanCache();
	}
}

static void
force_assign(bool newval, void *extra)
{
	(void)extra;
	if (newval != tessera_force) {
		ResetPlanCache();
	}
}

void _PG_init(void) {
	if (tessera_c_api_version() != TESSERA_API_VERSION) {
		elog(ERROR, "tessera: the core library has interface version %d, this module needs %d", tessera_c_api_version(),
		     TESSERA_API_VERSION);
	}
	DefineCustomBoolVariable("tessera.enabled", "Plan self-join aggregates with the Tessera operator", NULL,
	                         &tessera_enabled, true, PGC_USERSET, 0, NULL, enabled_assign, NULL);
	DefineCustomIntVariable("tessera.threads", "Threads of the Tessera operator (0: max_parallel_workers_per_gather + 1)",
	                        NULL, &tessera_threads, 0, 0, 1024,
	                        PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomIntVariable("tessera.frontier", "Items on the matrix engine (-1: cost model)", NULL, &tessera_frontier,
	                        -1, -1, INT_MAX, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomBoolVariable("tessera.trace", "Tessera phase times to the server log (stderr)", NULL, &tessera_verbose,
	                         false, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomRealVariable("tessera.min_expansion",
	                         "PostgreSQL's plan keeps self-joins with fewer estimated joined rows per input row (0: never)",
	                         NULL, &tessera_min_expansion, 0, 0, DBL_MAX, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomRealVariable("tessera.min_expansion_cross", "The same limit for joins of two relations (0: never)",
	                         NULL, &tessera_min_expansion_cross, 0, 0, DBL_MAX, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomRealVariable("tessera.cost_startup", "Planner cost of starting the Tessera operator, in cost units", NULL,
	                         &tessera_cost_startup, TESSERA_COST_STARTUP_DEFAULT, 0, DBL_MAX, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomRealVariable("tessera.cost_group",
	                         "Planner cost of one output group of the Tessera operator, in units of cpu_tuple_cost",
	                         NULL, &tessera_cost_group, TESSERA_COST_GROUP_DEFAULT, 0, DBL_MAX, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomRealVariable("tessera.cost_row",
	                         "Planner cost of one input row of the Tessera operator, in units of cpu_operator_cost on one thread",
	                         NULL, &tessera_cost_row, TESSERA_COST_ROW_DEFAULT, 0, DBL_MAX, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomRealVariable("tessera.cost_pair",
	                         "Planner cost of one joined pair of the Tessera operator, in units of cpu_operator_cost on one thread",
	                         NULL, &tessera_cost_pair, TESSERA_COST_PAIR_DEFAULT, 0, DBL_MAX, PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomBoolVariable("tessera.force", "Give the Tessera path a cost below every other plan's", NULL, &tessera_force,
	                         false, PGC_USERSET, 0, NULL, force_assign, NULL);
	MarkGUCPrefixReserved("tessera");
	RegisterCustomScanMethods(&tessera_scan_methods);
	prev_upper_hook = create_upper_paths_hook;
	create_upper_paths_hook = tessera_upper_hook;
}
