#define DUCKDB_EXTENSION_MAIN
#include "tessera_extension.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_distinct.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/table_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "tessera_operator.hpp"
#include "tessera.hpp"

#include <array>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>

namespace duckdb {

static idx_t BaseColumn(LogicalGet &get, const ColumnBinding &b) {
	if (b.table_index != get.table_index) {
		return DConstants::INVALID_INDEX;
	}
	auto &ids = get.GetColumnIds();
	if (b.column_index >= ids.size()) {
		return DConstants::INVALID_INDEX;
	}
	return ids[b.column_index].GetPrimaryIndex();
}

static bool IsStringKey(const LogicalType &t) {
	return t.id() == LogicalTypeId::VARCHAR && StringType::GetCollation(t).empty();
}

static bool IsTemporalKey(const LogicalType &t) {
	switch (t.id()) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
		return true;
	default:
		return false;
	}
}

static bool IsIntegerKey(const LogicalType &t);
static Expression &WithoutDecimalWidening(Expression &e) {
	if (BoundCastExpression::IsCast(e)) {
		auto &f = e.Cast<BoundFunctionExpression>();
		auto &child = const_cast<Expression &>(BoundCastExpression::Child(f));
		const auto &from = child.GetReturnType(), &to = e.GetReturnType();
		if (from.id() == LogicalTypeId::DECIMAL && to.id() == LogicalTypeId::DECIMAL &&
		    DecimalType::GetScale(from) == DecimalType::GetScale(to) &&
		    DecimalType::GetWidth(from) <= DecimalType::GetWidth(to) && !BoundCastExpression::IsTryCast(f)) {
			return child;
		}
	}
	return e;
}

static Expression *WithoutIntegerWidening(Expression *e) {
	if (!BoundCastExpression::IsCast(*e)) {
		return e;
	}
	auto &f = e->Cast<BoundFunctionExpression>();
	auto &child = const_cast<Expression &>(BoundCastExpression::Child(f));
	const auto &from = child.GetReturnType(), &to = e->GetReturnType();
	if (!IsIntegerKey(from) || !IsIntegerKey(to) || BoundCastExpression::IsTryCast(f)) {
		return e;
	}
	const auto unsigned_type = [](const LogicalType &t) {
		return t.id() == LogicalTypeId::UTINYINT || t.id() == LogicalTypeId::USMALLINT || t.id() == LogicalTypeId::UINTEGER;
	};
	const idx_t fb = GetTypeIdSize(from.InternalType()), tb = GetTypeIdSize(to.InternalType());
	const bool widens = unsigned_type(from) == unsigned_type(to) ? tb >= fb : unsigned_type(from) && tb > fb;
	return widens ? &child : e;
}

static bool IsDecimalWeight(const LogicalType &t) {
	return t.id() == LogicalTypeId::DECIMAL && DecimalType::GetWidth(t) <= 18;
}
static bool IsExactWeight(const LogicalType &t) {
	return IsIntegerKey(t) || IsDecimalWeight(t);
}
static bool IsOrderedKey(const LogicalType &t) {
	return IsIntegerKey(t) || IsTemporalKey(t);
}

static bool IsTextKey(const LogicalType &t) {
	switch (t.id()) {
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::UUID:
	case LogicalTypeId::BOOLEAN:
		return true;
	default:
		return false;
	}
}

static bool IsIntegerKey(const LogicalType &t) {
	switch (t.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		return true;
	default:
		return false;
	}
}

struct SidePair {
	ColumnBinding l, r;
};

static bool SideOf(Expression &e, LogicalGet &gl, LogicalGet &gr, int &side, idx_t &base, ColumnBinding &b) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	b = e.Cast<BoundColumnRefExpression>().Binding();
	base = BaseColumn(gl, b);
	if (base != DConstants::INVALID_INDEX) {
		side = 0;
		return true;
	}
	base = BaseColumn(gr, b);
	if (base != DConstants::INVALID_INDEX) {
		side = 1;
		return true;
	}
	return false;
}

static bool SameColumnBothSides(Expression &a, Expression &b, LogicalGet &gl, LogicalGet &gr, SidePair &out,
                                ColumnBinding *a_binding = nullptr) {
	int sa, sb;
	idx_t ca, cb;
	ColumnBinding ba, bb;
	if (!SideOf(a, gl, gr, sa, ca, ba) || !SideOf(b, gl, gr, sb, cb, bb) || sa == sb || ca != cb) {
		return false;
	}
	out.l = sa == 0 ? ba : bb;
	out.r = sa == 0 ? bb : ba;
	if (a_binding) {
		*a_binding = ba;
	}
	return true;
}

struct Layer {
	TableIndex index;
	const vector<unique_ptr<Expression>> *exprs;
};

static Layer LayerOf(LogicalProjection &p) {
	return {p.table_index, &p.expressions};
}

static Expression *ThroughProjections(Expression &e, const vector<Layer> &layers, int64_t *offset,
                                      shared_ptr<Expression> *str_compress = nullptr, bool raw = false) {
	Expression *cur = &e;
	idx_t str_decompressed = 0;
	for (auto &layer : layers) {
		if (cur->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return nullptr;
		}
		auto &b = cur->Cast<BoundColumnRefExpression>().Binding();
		if (b.table_index != layer.index || b.column_index >= layer.exprs->size()) {
			return nullptr;
		}
		cur = (*layer.exprs)[b.column_index].get();
		if (cur->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			continue;
		}
		auto &f = cur->Cast<BoundFunctionExpression>();
		auto &name = f.Function().GetName();
		if (name == "__internal_compressed_materialization_cast" && f.GetChildren().size() == 1 &&
		    IsIntegerKey(f.GetReturnType()) && IsIntegerKey(f.GetChildren()[0]->GetReturnType())) {
			cur = f.GetChildren()[0].get();
		} else if (name == "__internal_decompress_string" && f.GetChildren().size() == 1) {
			str_decompressed++;
			cur = f.GetChildren()[0].get();
		} else if (name.StartsWith("__internal_compress_string_") && str_decompressed > 0 &&
		           f.GetChildren().size() == 1) {
			str_decompressed--;
			cur = f.GetChildren()[0].get();
		} else if (name.StartsWith("__internal_compress_string_")) {
			if (!str_compress || *str_compress || f.GetChildren().size() != 1) {
				return nullptr;
			}
			auto c = f.Copy();
			auto &cf = c->Cast<BoundFunctionExpression>();
			cf.GetChildrenMutable()[0] = make_uniq<BoundReferenceExpression>(f.GetChildren()[0]->GetReturnType(), 0);
			*str_compress = shared_ptr<Expression>(c.release());
			cur = f.GetChildren()[0].get();
		} else {
			const bool comp = name.StartsWith("__internal_compress_integral_");
			const bool decomp = name.StartsWith("__internal_decompress_integral_");
			if (!offset || !(comp || decomp) || f.GetChildren().size() != 2 ||
			    f.GetChildren()[1]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return nullptr;
			}
			if (!raw) {
				auto min = f.GetChildren()[1]->Cast<BoundConstantExpression>().GetValue().DefaultTryCastAs(LogicalType::BIGINT);
				if (!min || min->IsNull()) {
					return nullptr;
				}
				*offset += comp ? min->GetValue<int64_t>() : -min->GetValue<int64_t>();
			}
			cur = f.GetChildren()[0].get();
		}
	}
	return cur->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF && str_decompressed == 0 ? cur : nullptr;
}

static bool Step(const Expression *&cur, const Layer &layer) {
	if (cur->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	auto &b = cur->Cast<BoundColumnRefExpression>().Binding();
	if (b.table_index != layer.index || b.column_index >= layer.exprs->size()) {
		return false;
	}
	cur = (*layer.exprs)[b.column_index].get();
	return true;
}

static Expression *Defined(Expression &e, const vector<Layer> &layers, vector<Layer> &rest) {
	const Expression *cur = &e;
	idx_t i = 0;
	while (i < layers.size() && Step(cur, layers[i])) {
		i++;
	}
	rest.assign(layers.begin() + i, layers.end());
	return const_cast<Expression *>(cur);
}

struct ScanSide {
	vector<Layer> layers;
	idx_t depth = 0;
	LogicalAggregate *eager = nullptr;
	LogicalFilter *filter = nullptr;
	LogicalGet *get = nullptr;
	LogicalOperator *bottom = nullptr;
	bool whole = false;
	bool padded = false;
	LogicalFilter *pushed_from = nullptr;
	vector<shared_ptr<Expression>> pushed;
};

static unique_ptr<Expression> OnScan(const Expression &e, const vector<Layer> &layers, idx_t at, LogicalGet &get) {
	if (e.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &b = e.Cast<BoundColumnRefExpression>().Binding();
		if (at == layers.size()) {
			return BaseColumn(get, b) == DConstants::INVALID_INDEX ? nullptr : e.Copy();
		}
		if (b.table_index != layers[at].index || b.column_index >= layers[at].exprs->size()) {
			return nullptr;
		}
		return OnScan(*(*layers[at].exprs)[b.column_index], layers, at + 1, get);
	}
	if (e.GetExpressionClass() == ExpressionClass::BOUND_REF || e.IsVolatile() || e.HasSubquery() || e.HasParameter() ||
	    e.IsAggregate() || e.IsWindow()) {
		return nullptr;
	}
	auto copy = e.Copy();
	bool ok = true;
	ExpressionIterator::EnumerateChildren(*copy, [&](unique_ptr<Expression> &child) {
		if (!ok) {
			return;
		}
		auto c = OnScan(*child, layers, at, get);
		if (!c) {
			ok = false;
			return;
		}
		child = std::move(c);
	});
	if (!ok) {
		return nullptr;
	}
	return copy;
}

static bool ScanBelow(LogicalOperator &child, ScanSide &s, bool opaque = false, bool eager = true, bool filters = false) {
	LogicalOperator *cur = &child;
	idx_t pushed_at = 0;
	while (cur->children.size() == 1) {
		if (cur->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			s.layers.push_back(LayerOf(cur->Cast<LogicalProjection>()));
		} else if (cur->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY && !s.eager && eager) {
			s.eager = &cur->Cast<LogicalAggregate>();
			s.layers.push_back({s.eager->group_index, &s.eager->groups});
		} else if (filters && !s.pushed_from && cur->type == LogicalOperatorType::LOGICAL_FILTER &&
		           !cur->HasProjectionMap() && cur->children[0]->type != LogicalOperatorType::LOGICAL_GET) {
			s.pushed_from = &cur->Cast<LogicalFilter>();
			pushed_at = s.layers.size();
		} else {
			break;
		}
		s.depth++;
		cur = cur->children[0].get();
	}
	auto without_filters = [&]() {
		s = ScanSide();
		return ScanBelow(child, s, opaque, eager, false);
	};
	LogicalOperator *below = cur;
	if (cur->type == LogicalOperatorType::LOGICAL_FILTER && cur->children.size() == 1 &&
	    cur->children[0]->type == LogicalOperatorType::LOGICAL_GET) {
		s.filter = &cur->Cast<LogicalFilter>();
		cur = cur->children[0].get();
	}
	if (cur->type == LogicalOperatorType::LOGICAL_GET) {
		s.get = &cur->Cast<LogicalGet>();
		for (idx_t i = 0; s.pushed_from && i < s.pushed_from->expressions.size(); i++) {
			auto p = OnScan(*s.pushed_from->expressions[i], s.layers, pushed_at, *s.get);
			if (!p) {
				return without_filters();
			}
			s.pushed.push_back(shared_ptr<Expression>(p.release()));
		}
		return true;
	}
	if (s.pushed_from) {
		return without_filters();
	}
	if (!opaque) {
		return false;
	}
	s.filter = nullptr;
	s.bottom = below;
	return true;
}

static unique_ptr<LogicalOperator> TakeBelow(unique_ptr<LogicalOperator> &child, idx_t depth) {
	unique_ptr<LogicalOperator> *cur = &child;
	for (idx_t i = 0; i < depth; i++) {
		cur = &(*cur)->children[0];
	}
	return std::move(*cur);
}

static Expression *ToScan(Expression *e, ScanSide &l, ScanSide &r, bool key, int64_t *off = nullptr) {
	if (!e || e->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return e;
	}
	auto &b = e->Cast<BoundColumnRefExpression>().Binding();
	for (auto *s : {&l, &r}) {
		if (!s->layers.empty() && b.table_index == s->layers[0].index) {
			int64_t offset = 0;
			shared_ptr<Expression> str_compress;
			return key ? ThroughProjections(*e, s->layers, &offset, &str_compress, true)
			           : ThroughProjections(*e, s->layers, off);
		}
	}
	return e;
}

static bool IsCountStar(const Expression &e, AggregateStateExportMode mode) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
		return false;
	}
	auto &a = e.Cast<BoundAggregateExpression>();
	return a.Function().GetName() == "count_star" && a.GetChildren().empty() && !a.IsDistinct() && !a.GetFilter() &&
	       !a.GetOrderBys() && a.StateExportMode() == mode;
}

static bool Declined(int line) {
	static const bool trace = std::getenv("TESSERA_TRACE") != nullptr;
	if (trace) {
		fprintf(stderr, "tessera: no match at line %d\n", line);
	}
	return false;
}

static bool ExportsState(const LogicalAggregate &agg) {
	for (auto &e : agg.expressions) {
		if (e->GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE &&
		    e->Cast<BoundAggregateExpression>().StateExportMode() != AggregateStateExportMode::NONE) {
			return true;
		}
	}
	return false;
}

struct EagerAgg {
	bool ok = false;
	bool sum = false;
	int minmax = 0;
	bool avg = false;
	LogicalType avg_input;
	Expression *arg = nullptr;
	Expression *def = nullptr;
	vector<Layer> below;
	int whole = -1;
	ColumnBinding mult;
	LogicalType mult_type;
	int stat = 0;
	const BoundAggregateExpression *stat_agg = nullptr;
};

static vector<Layer> UnderEager(const ScanSide &s) {
	idx_t i = 0;
	while (i < s.layers.size() && s.layers[i].exprs != &s.eager->groups) {
		i++;
	}
	return vector<Layer>(s.layers.begin() + MinValue<idx_t>(i + 1, s.layers.size()), s.layers.end());
}

static Expression *BelowEager(Expression &e, const ScanSide &s) {
	int64_t off = 0;
	auto out = ThroughProjections(e, UnderEager(s), &off);
	return off == 0 ? out : nullptr;
}

static bool CountColumn(LogicalOperator *op, ColumnBinding b);
static EagerAgg EagerCount(const BoundAggregateExpression &ae, const vector<Layer> &above, const ScanSide &l,
                           const ScanSide &r, bool computed = false, bool stats = false) {
	EagerAgg res;
	const int whole = l.whole ? 0 : r.whole ? 1 : -1;
	const bool halves = whole < 0 ? l.eager && r.eager : (whole == 0 ? r.eager && !l.eager : l.eager && !r.eager);
	if (!halves || (l.whole && r.whole) || ae.Function().GetName() != "combine_aggr" || ae.GetChildren().size() != 2 ||
	    ae.IsDistinct() || ae.GetFilter() || ae.GetOrderBys()) {
		return res;
	}
	for (auto *s : {&l, &r}) {
		if (s->eager && (s->eager->grouping_sets.size() > 1 || !s->eager->grouping_functions.empty())) {
			return res;
		}
	}
	auto output = [&](const Expression &arg, int &side) -> const Expression * {
		const Expression *cur = &arg;
		for (auto &layer : above) {
			if (!Step(cur, layer)) {
				return nullptr;
			}
		}
		for (side = 0; side < 2; side++) {
			auto &s = side == 0 ? l : r;
			if (!s.eager) {
				continue;
			}
			const Expression *c = cur;
			for (auto &layer : s.layers) {
				if (layer.exprs == &s.eager->groups) {
					if (c->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
						auto &b = c->Cast<BoundColumnRefExpression>().Binding();
						if (b.table_index == s.eager->aggregate_index && b.column_index < s.eager->expressions.size()) {
							return s.eager->expressions[b.column_index].get();
						}
					}
					break;
				}
				if (!Step(c, layer)) {
					break;
				}
			}
		}
		return nullptr;
	};
	int s0, s1 = -1;
	auto state = output(*ae.GetChildren()[0], s0);
	const Expression *count = nullptr;
	if (whole < 0) {
		count = output(*ae.GetChildren()[1], s1);
	} else {
		const Expression *cur = ae.GetChildren()[1].get();
		for (auto &layer : above) {
			if (!Step(cur, layer)) {
				return res;
			}
		}
		auto &ws = whole == 0 ? l : r;
		if (!ws.bottom || cur->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    !IsIntegerKey(cur->GetReturnType())) {
			return res;
		}
		const auto b = cur->Cast<BoundColumnRefExpression>().Binding();
		bool of_whole = false;
		for (auto &cb : ws.bottom->GetColumnBindings()) {
			of_whole = of_whole || cb == b;
		}
		if (!of_whole || !CountColumn(ws.bottom, b)) {
			return res;
		}
		res.whole = whole;
		res.mult = b;
		res.mult_type = cur->GetReturnType();
		s1 = whole;
	}
	if (!state || s0 == s1 || (whole < 0 && (!count || !IsCountStar(*count, AggregateStateExportMode::NONE))) ||
	    state->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
		return res;
	}
	if (IsCountStar(*state, AggregateStateExportMode::STATE_EXPORT)) {
		res.ok = true;
		return res;
	}
	auto &a = state->Cast<BoundAggregateExpression>();
	const auto &name = a.Function().GetName();
	const int stat = name == "var_pop"                         ? 1
	                 : name == "var_samp" || name == "variance"  ? 2
	                 : name == "stddev_pop"                      ? 3
	                 : name == "stddev_samp" || name == "stddev" ? 4
	                                                             : 0;
	if (stat) {
		if (!stats || whole >= 0 || a.GetChildren().size() != 1 || a.IsDistinct() || a.GetFilter() || a.GetOrderBys() ||
		    a.StateExportMode() != AggregateStateExportMode::STATE_EXPORT) {
			return res;
		}
		res.stat = stat;
		res.stat_agg = &a;
		res.below = UnderEager(s0 == 0 ? l : r);
		res.ok = true;
		return res;
	}
	if ((name != "count" && name != "sum" && name != "avg" && name != "min" && name != "max") || a.GetChildren().size() != 1 ||
	    a.IsDistinct() || a.GetFilter() || a.GetOrderBys() || a.StateExportMode() != AggregateStateExportMode::STATE_EXPORT) {
		return res;
	}
	res.arg = BelowEager(*a.GetChildren()[0], s0 == 0 ? l : r);
	res.minmax = name == "min" ? 1 : name == "max" ? 2 : 0;
	res.sum = name == "sum" || name == "avg";
	res.avg = name == "avg";
	res.avg_input = a.GetChildren()[0]->GetReturnType();
	res.ok = res.arg && res.arg->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
	         (whole < 0 || (!res.minmax && !res.avg));
	if (!res.ok && computed && !res.arg && whole < 0) {
		res.def = a.GetChildren()[0].get();
		res.below = UnderEager(s0 == 0 ? l : r);
		res.ok = true;
	}
	return res;
}

static LogicalType SumOutType(const TesseraSum &ts) {
	return ts.kind == TesseraSum::AVG || ts.kind == TesseraSum::STAT ? LogicalType::DOUBLE
	       : ts.kind == TesseraSum::COUNT                           ? LogicalType::BIGINT
	                                                                : ts.sum_type;
}

static LogicalAggregate *DistinctBelow(unique_ptr<LogicalOperator> *&slot, vector<Layer> &projs, idx_t &below) {
	if ((*slot)->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return nullptr;
	}
	auto &d = (*slot)->Cast<LogicalAggregate>();
	if (!d.expressions.empty() || d.groups.size() != 3 || d.grouping_sets.size() > 1 || !d.grouping_functions.empty()) {
		return nullptr;
	}
	projs.push_back({d.group_index, &d.groups});
	below = projs.size();
	slot = &(*slot)->children[0];
	while ((*slot)->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		projs.push_back(LayerOf((*slot)->Cast<LogicalProjection>()));
		slot = &(*slot)->children[0];
	}
	return &d;
}

static bool DistinctGroups(LogicalAggregate &d, const vector<Layer> &projs, idx_t below, ScanSide &l, ScanSide &r,
                           const vector<ColumnBinding> &groups, const vector<ColumnBinding> &keys) {
	vector<Layer> rest(projs.begin() + below, projs.end());
	idx_t nk = 0, ng = 0;
	for (auto &g : d.groups) {
		int64_t off = 0;
		shared_ptr<Expression> str_compress;
		auto e = ToScan(ThroughProjections(*g, rest, &off, &str_compress), l, r, true);
		int side;
		idx_t base;
		ColumnBinding b;
		if (!e || !SideOf(*e, *l.get, *r.get, side, base, b)) {
			return false;
		}
		if (std::find(keys.begin(), keys.end(), b) != keys.end()) {
			nk++;
		} else if (std::find(groups.begin(), groups.end(), b) != groups.end()) {
			ng++;
		} else {
			return false;
		}
	}
	return nk == 1 && ng == 2;
}

static unique_ptr<LogicalOperator> TakeScan(unique_ptr<LogicalOperator> &child, const ScanSide *side = nullptr) {
	unique_ptr<LogicalOperator> *cur = &child;
	while ((*cur)->type == LogicalOperatorType::LOGICAL_PROJECTION ||
	       (*cur)->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
	       (side && (*cur).get() == side->pushed_from)) {
		cur = &(*cur)->children[0];
	}
	if (!side || side->pushed.empty()) {
		return std::move(*cur);
	}
	auto f = make_uniq<LogicalFilter>();
	for (auto &e : side->pushed) {
		f->expressions.push_back(e->Copy());
	}
	f->children.push_back(std::move(*cur));
	return std::move(f);
}

static unique_ptr<BaseStatistics> ColumnStats(ClientContext &context, LogicalGet &get, idx_t base_column) {
	if (base_column == DConstants::INVALID_INDEX) {
		return nullptr;
	}
	if (get.function.statistics_extended) {
		TableFunctionGetStatisticsInput input(get.bind_data.get(), ColumnIndex(base_column));
		return get.function.statistics_extended(context, input);
	}
	return get.function.statistics ? get.function.statistics(context, get.bind_data.get(), base_column) : nullptr;
}

static bool NoNulls(ClientContext &context, LogicalGet &get, idx_t base_column) {
	auto stats = ColumnStats(context, get, base_column);
	return stats && !stats->CanHaveNull();
}

static bool AllComparisons(const LogicalComparisonJoin &join) {
	for (auto &cond : join.conditions) {
		if (!cond.IsComparison()) {
			return false;
		}
	}
	return true;
}

struct TesseraPushdown {
	uint64_t min_value = 0;
	int64_t topk = -1;
	int64_t group_topk = -1;
	vector<idx_t> group_cols;
};

static bool SameTableFilters(LogicalGet &a, LogicalGet &b) {
	auto &fa = a.table_filters, &fb = b.table_filters;
	if (fa.HasMultiColumnFilters() || fb.HasMultiColumnFilters()) {
		auto &ia = a.GetColumnIds(), &ib = b.GetColumnIds();
		bool same = ia.size() == ib.size();
		for (idx_t i = 0; same && i < ia.size(); i++) {
			same = ia[i].GetPrimaryIndex() == ib[i].GetPrimaryIndex() && !ia[i].HasChildren() && !ib[i].HasChildren();
		}
		return same && TableFilterSet::Equals(&fa, &fb);
	}
	if (fa.FilterCount() != fb.FilterCount()) {
		return false;
	}
	auto base = [](LogicalGet &g, idx_t p) {
		auto &ids = g.GetColumnIds();
		return p < ids.size() && !ids[p].HasChildren() ? ids[p].GetPrimaryIndex() : DConstants::INVALID_INDEX;
	};
	for (auto &ea : fa) {
		const idx_t col = base(a, ea.GetIndex());
		bool same = false;
		for (auto &eb : fb) {
			if (base(b, eb.GetIndex()) == col) {
				same = col != DConstants::INVALID_INDEX &&
				       ea.Filter().Cast<ExpressionFilter>().Equals(eb.Filter().Cast<ExpressionFilter>());
				break;
			}
		}
		if (!same) {
			return false;
		}
	}
	return true;
}

static bool TryTessera(ClientContext &context, unique_ptr<LogicalOperator> &plan, const TesseraPushdown &push,
                       bool *limited = nullptr);

static bool IsFinalize(const Expression &e) {
	return e.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	       e.Cast<BoundFunctionExpression>().Function().GetName() == "finalize" &&
	       e.Cast<BoundFunctionExpression>().GetChildren().size() == 1;
}

static bool IsCompressFunction(const Expression &e) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || e.Cast<BoundFunctionExpression>().GetChildren().empty()) {
		return false;
	}
	auto &name = e.Cast<BoundFunctionExpression>().Function().GetName();
	return name == "__internal_compressed_materialization_cast" || name == "__internal_decompress_string" ||
	       name.StartsWith("__internal_compress_string_") || name.StartsWith("__internal_compress_integral_") ||
	       name.StartsWith("__internal_decompress_integral_");
}

static bool ThrowsOnCell(const Expression &e) {
	bool kids = false, kids_duck = false;
	ExpressionIterator::EnumerateChildren(e, [&](const Expression &c) {
		kids = kids || ThrowsOnCell(c);
		kids_duck = kids_duck || c.CanThrow();
	});
	if (kids) {
		return true;
	}
	if (e.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &f = e.Cast<BoundFunctionExpression>();
		const auto &name = f.Function().GetName();
		if (name == "finalize" || name == "__internal_compressed_materialization_cast" ||
		    name == "__internal_decompress_string" || name.StartsWith("__internal_compress_string_") || name.StartsWith("__internal_compress_integral_") ||
		    name.StartsWith("__internal_decompress_integral_")) {
			return false;
		}
		if (f.Function().GetErrorMode() == FunctionErrors::CAN_THROW_RUNTIME_ERROR || f.Function().HasBindLambdaCallback()) {
			return true;
		}
	}
	return e.CanThrow() && !kids_duck;
}

static bool AnyThrows(const vector<unique_ptr<Expression>> &exprs) {
	for (auto &e : exprs) {
		if (ThrowsOnCell(*e)) {
			return true;
		}
	}
	return false;
}

static unique_ptr<LogicalOperator> *AggregateBelow(LogicalOperator &op, ColumnBinding b, bool &is_value) {
	is_value = false;
	unique_ptr<LogicalOperator> *slot = &op.children[0];
	bool track = true;
	while ((*slot)->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &proj = (*slot)->Cast<LogicalProjection>();
		if (AnyThrows(proj.expressions)) {
			return nullptr;
		}
		if (track) {
			const Expression *e = b.table_index == proj.table_index && b.column_index < proj.expressions.size()
			                          ? proj.expressions[b.column_index].get()
			                          : nullptr;
			if (e && IsFinalize(*e)) {
				e = e->Cast<BoundFunctionExpression>().GetChildren()[0].get();
			}
			if (!e || e->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				track = false;
			} else {
				b = e->Cast<BoundColumnRefExpression>().Binding();
			}
		}
		slot = &(*slot)->children[0];
	}
	if ((*slot)->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return nullptr;
	}
	auto &agg = (*slot)->Cast<LogicalAggregate>();
	is_value = track && b.table_index == agg.aggregate_index && b.column_index == 0;
	return slot;
}

static unique_ptr<LogicalOperator> *HavingBelow(LogicalFilter &filter, TesseraPushdown &push) {
	unique_ptr<LogicalOperator> *slot = nullptr;
	if (AnyThrows(filter.expressions)) {
		return nullptr;
	}
	for (auto &e : filter.expressions) {
		if (!BoundComparisonExpression::IsComparison(*e)) {
			continue;
		}
		auto &cmp = e->Cast<BoundFunctionExpression>();
		const Expression *col = &BoundComparisonExpression::Left(cmp), *cst = &BoundComparisonExpression::Right(cmp);
		ExpressionType t = cmp.GetExpressionType();
		if (col->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			std::swap(col, cst);
			t = FlipComparisonExpression(t);
		}
		if (col->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    cst->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			continue;
		}
		bool is_value;
		auto s = AggregateBelow(filter, col->Cast<BoundColumnRefExpression>().Binding(), is_value);
		if (!s || !is_value) {
			continue;
		}
		auto &v = cst->Cast<BoundConstantExpression>().GetValue();
		if (v.IsNull() || !v.type().IsNumeric()) {
			continue;
		}
		if (t != ExpressionType::COMPARE_GREATERTHANOREQUALTO && t != ExpressionType::COMPARE_GREATERTHAN) {
			continue;
		}
		const double lo = std::floor(v.GetValue<double>());
		if (lo >= 1 && lo < 0x1p53) {
			push.min_value = std::max<uint64_t>(push.min_value, (uint64_t)lo);
			slot = s;
		}
	}
	return slot;
}

static unique_ptr<LogicalOperator> *TopNBelow(LogicalTopN &top, TesseraPushdown &push) {
	if (top.orders.empty() || top.orders[0].type != OrderType::DESCENDING ||
	    top.orders[0].expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	for (auto &o : top.orders) {
		if (ThrowsOnCell(*o.expression)) {
			return nullptr;
		}
	}
	bool is_value;
	auto s = AggregateBelow(top, top.orders[0].expression->Cast<BoundColumnRefExpression>().Binding(), is_value);
	const idx_t imax = (idx_t)NumericLimits<int64_t>::Maximum();
	if (!s || !is_value || top.limit == 0 || top.offset > imax || top.limit > imax - top.offset) {
		return nullptr;
	}
	push.topk = (int64_t)(top.limit + top.offset);
	return s;
}

static idx_t GroupBelow(LogicalOperator &op, const Expression &e) {
	const Expression *cur = &e;
	LogicalOperator *child = op.children[0].get();
	auto plain = [](const Expression *x) {
		while (x->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			auto &f = x->Cast<BoundFunctionExpression>();
			const string &name = f.Function().GetName().GetIdentifierName();
			if ((!StringUtil::StartsWith(name, "__internal_decompress_integral_") && name != "__internal_decompress_string" &&
			     name != "__internal_compressed_materialization_cast") ||
			    f.GetChildren().empty()) {
				return x;
			}
			x = f.GetChildren()[0].get();
		}
		return x;
	};
	while (child->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		cur = plain(cur);
		if (cur->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return DConstants::INVALID_INDEX;
		}
		auto &proj = child->Cast<LogicalProjection>();
		auto &b = cur->Cast<BoundColumnRefExpression>().Binding();
		if (b.table_index != proj.table_index || b.column_index >= proj.expressions.size()) {
			return DConstants::INVALID_INDEX;
		}
		cur = proj.expressions[b.column_index].get();
		child = child->children[0].get();
	}
	cur = plain(cur);
	if (child->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
	    cur->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return DConstants::INVALID_INDEX;
	}
	auto &agg = child->Cast<LogicalAggregate>();
	auto &b = cur->Cast<BoundColumnRefExpression>().Binding();
	return b.table_index == agg.group_index && b.column_index < agg.groups.size() ? idx_t(b.column_index)
	                                                                              : DConstants::INVALID_INDEX;
}

static bool GroupsBelow(LogicalOperator &op, const vector<unique_ptr<Expression>> &partition, vector<idx_t> &cols) {
	for (auto &p : partition) {
		const idx_t c = GroupBelow(op, *p);
		if (c == DConstants::INVALID_INDEX) {
			return false;
		}
		cols.push_back(c);
	}
	return !cols.empty();
}

static unique_ptr<LogicalOperator> *WindowTopBelow(LogicalFilter &filter, TesseraPushdown &push) {
	if (AnyThrows(filter.expressions)) {
		return nullptr;
	}
	for (auto &e : filter.expressions) {
		if (!BoundComparisonExpression::IsComparison(*e)) {
			continue;
		}
		auto &cmp = e->Cast<BoundFunctionExpression>();
		const Expression *col = &BoundComparisonExpression::Left(cmp), *cst = &BoundComparisonExpression::Right(cmp);
		ExpressionType t = cmp.GetExpressionType();
		if (col->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			std::swap(col, cst);
			t = FlipComparisonExpression(t);
		}
		if (col->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    cst->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			continue;
		}
		auto &v = cst->Cast<BoundConstantExpression>().GetValue();
		if (v.IsNull() || !v.type().IsNumeric()) {
			continue;
		}
		const double c = v.GetValue<double>();
		double limit = -1;
		if (t == ExpressionType::COMPARE_LESSTHANOREQUALTO) {
			limit = std::floor(c);
		} else if (t == ExpressionType::COMPARE_LESSTHAN) {
			limit = std::ceil(c) - 1;
		} else if (t == ExpressionType::COMPARE_EQUAL && c == 1) {
			limit = 1;
		}
		if (limit < 1 || limit >= 0x1p53) {
			continue;
		}
		ColumnBinding b = col->Cast<BoundColumnRefExpression>().Binding();
		LogicalOperator *op = filter.children[0].get();
		while (op->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			auto &proj = op->Cast<LogicalProjection>();
			if (AnyThrows(proj.expressions) || b.table_index != proj.table_index ||
			    b.column_index >= proj.expressions.size() ||
			    proj.expressions[b.column_index]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return nullptr;
			}
			b = proj.expressions[b.column_index]->Cast<BoundColumnRefExpression>().Binding();
			op = op->children[0].get();
		}
		if (op->type != LogicalOperatorType::LOGICAL_WINDOW) {
			continue;
		}
		auto &win = op->Cast<LogicalWindow>();
		if (b.table_index != win.window_index || win.expressions.size() != 1 ||
		    (win.expressions[0]->GetExpressionType() != ExpressionType::WINDOW_ROW_NUMBER &&
		     win.expressions[0]->GetExpressionType() != ExpressionType::WINDOW_RANK)) {
			continue;
		}
		auto &w = win.expressions[0]->Cast<BoundWindowExpression>();
		if (w.Filter() || !w.ArgOrders().empty() || w.OrderBy().empty() || w.OrderBy()[0].type != OrderType::DESCENDING ||
		    w.OrderBy()[0].expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			continue;
		}
		bool later_throws = false;
		for (auto &o : w.OrderBy()) {
			later_throws = later_throws || ThrowsOnCell(*o.expression);
		}
		if (later_throws) {
			continue;
		}
		bool is_value;
		auto s = AggregateBelow(win, w.OrderBy()[0].expression->Cast<BoundColumnRefExpression>().Binding(), is_value);
		vector<idx_t> cols;
		if (!s || !is_value || !GroupsBelow(win, w.Partitions(), cols)) {
			continue;
		}
		push.group_topk = (int64_t)limit;
		push.group_cols = std::move(cols);
		return s;
	}
	return nullptr;
}

static unique_ptr<LogicalOperator> *ArgMaxTopBelow(LogicalAggregate &top, TesseraPushdown &push) {
	if (top.expressions.size() != 1 || top.groups.empty() || top.grouping_sets.size() > 1 ||
	    !top.grouping_functions.empty() || top.expressions[0]->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
		return nullptr;
	}
	auto &a = top.expressions[0]->Cast<BoundAggregateExpression>();
	const string &name = a.Function().GetName().GetIdentifierName();
	const bool arg = name == "arg_max" || name == "arg_max_nulls_last";
	auto &args = a.GetChildren();
	if ((!arg && name != "max") || a.IsDistinct() || a.GetFilter() || a.GetOrderBys() || args.size() < 2 ||
	    args.size() > (arg ? 3u : 2u)) {
		return nullptr;
	}
	if (name == "arg_max") {
		if (args[0]->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
		    args[0]->Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName() != "struct_pack") {
			return nullptr;
		}
	}
	if (arg && ThrowsOnCell(*args[0])) {
		return nullptr;
	}
	const Expression &order = *args[arg ? 1 : 0];
	double limit = 1;
	if (args.size() == (arg ? 3u : 2u)) {
		if (args.back()->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return nullptr;
		}
		auto &v = args.back()->Cast<BoundConstantExpression>().GetValue();
		if (v.IsNull() || !v.type().IsNumeric()) {
			return nullptr;
		}
		limit = v.GetValue<double>();
	}
	if (limit < 1 || limit >= 0x1p53 || order.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	bool is_value;
	auto s = AggregateBelow(top, order.Cast<BoundColumnRefExpression>().Binding(), is_value);
	vector<idx_t> cols;
	if (!s || !is_value || !GroupsBelow(top, top.groups, cols)) {
		return nullptr;
	}
	push.group_topk = (int64_t)limit;
	push.group_cols = std::move(cols);
	return s;
}

static constexpr double MIN_EXPANSION = 6.0;
static constexpr double MIN_EXPANSION_CROSS = 6.0;
static constexpr idx_t SAMPLE_ROWS = idx_t(1) << 18;
static constexpr idx_t PANDAS_MORSEL_ROWS = 50 * STANDARD_VECTOR_SIZE;
static constexpr double MIN_EXPANSION_MEASURED = 6.0;
static double TableRows(ClientContext &context, LogicalGet &g) {
	if (!g.function.cardinality) {
		return -1;
	}
	auto st = g.function.cardinality(context, g.bind_data.get());
	return st && st->has_estimated_cardinality ? (double)st->estimated_cardinality : -1;
}
static double ColumnDistinct(ClientContext &context, LogicalGet &g, idx_t c) {
	auto st = ColumnStats(context, g, c);
	return st && st->GetDistinctCount() > 0 ? (double)st->GetDistinctCount() : -1;
}
static double Expansion(ClientContext &context, LogicalGet &ga, idx_t ka, LogicalGet *gb, idx_t kb) {
	auto rows = [&](LogicalGet &g) {
		return TableRows(context, g);
	};
	auto distinct = [&](LogicalGet &g, idx_t c) {
		return ColumnDistinct(context, g, c);
	};
	const double na = rows(ga), va = distinct(ga, ka);
	if (na < 0 || va < 0) {
		return -1;
	}
	if (!gb) {
		return na / va;
	}
	const double nb = rows(*gb), vb = distinct(*gb, kb);
	if (nb < 0 || vb < 0 || na + nb <= 0) {
		return -1;
	}
	return na * nb / (std::max(va, vb) * (na + nb));
}

static double ExpansionLimit(ClientContext &context, bool cross) {
	Value v;
	double theta = cross ? MIN_EXPANSION_CROSS : MIN_EXPANSION;
	if (context.TryGetCurrentSetting(cross ? "tessera_min_expansion_cross" : "tessera_min_expansion", v) && !v.IsNull()) {
		theta = v.GetValue<double>();
	}
	return theta;
}

static bool MeasuredExpands(ClientContext &context, double expansion) {
	Value v;
	double theta = MIN_EXPANSION_MEASURED;
	if (context.TryGetCurrentSetting("tessera_min_expansion_measured", v) && !v.IsNull()) {
		theta = v.GetValue<double>();
	}
	const bool run = expansion >= theta;
	if (getenv("TESSERA_VERBOSE")) {
		fprintf(stderr, "tessera: %.3g joined rows per input row (measured), limit %.3g: %s\n", expansion, theta,
		        run ? "Tessera" : "the engine's plan");
	}
	return run;
}

static bool JoinExpands(ClientContext &context, double expansion, bool cross) {
	const double theta = ExpansionLimit(context, cross);
	const bool run = theta <= 0 || expansion < 0 || expansion >= theta;
	if (getenv("TESSERA_VERBOSE")) {
		fprintf(stderr, "tessera: %.3g joined rows per input row (estimate), limit %.3g: %s\n", expansion, theta,
		        run ? "Tessera" : "the engine's plan");
	}
	return run;
}

static bool TryTessera(ClientContext &context, unique_ptr<LogicalOperator> &plan, const TesseraPushdown &push,
                       bool *limited) {
	auto &agg = plan->Cast<LogicalAggregate>();
	if (agg.groups.size() != 2 || agg.expressions.size() > 1 || agg.grouping_sets.size() > 1 ||
	    !agg.grouping_functions.empty() || ExportsState(agg)) {
		return Declined(__LINE__);
	}
	vector<Layer> projs;
	unique_ptr<LogicalOperator> *slot = &plan->children[0];
	while ((*slot)->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		projs.push_back(LayerOf((*slot)->Cast<LogicalProjection>()));
		slot = &(*slot)->children[0];
	}
	idx_t dist_below = 0;
	LogicalAggregate *dist = DistinctBelow(slot, projs, dist_below);
	if ((*slot)->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return Declined(__LINE__);
	}
	auto &join = (*slot)->Cast<LogicalComparisonJoin>();
	ScanSide scan_l, scan_r;
	if (join.join_type != JoinType::INNER || !AllComparisons(join) || !join.duplicate_eliminated_columns.empty() ||
	    join.children.size() != 2 || !ScanBelow(*join.children[0], scan_l) || !ScanBelow(*join.children[1], scan_r) ||
	    scan_l.filter || scan_r.filter) {
		return Declined(__LINE__);
	}
	auto &gl = *scan_l.get;
	auto &gr = *scan_r.get;
	auto tl = gl.GetTable(), tr = gr.GetTable();
	if (!tl || !tr || tl.get() != tr.get() || !SameTableFilters(gl, gr)) {
		return Declined(__LINE__);
	}
	if (gl.extra_info.sample_options || gr.extra_info.sample_options) {
		return Declined(__LINE__);
	}
	TesseraPlanInfo info;
	auto g0e = ToScan(ThroughProjections(*agg.groups[0], projs, &info.x_off[0], &info.x_compress[0]), scan_l, scan_r, false,
	                  &info.x_off[0]);
	auto g1e = ToScan(ThroughProjections(*agg.groups[1], projs, &info.x_off[1], &info.x_compress[1]), scan_l, scan_r, false,
	                  &info.x_off[1]);
	SidePair x;
	if (!g0e || !g1e || !SameColumnBothSides(*g0e, *g1e, gl, gr, x)) {
		return Declined(__LINE__);
	}
	ColumnBinding g0 = g0e->Cast<BoundColumnRefExpression>().Binding();
	info.x_bind = x.l;
	const LogicalType x_type = agg.groups[0]->GetReturnType();
	info.x_str = IsStringKey(g0e->GetReturnType());
	if (info.x_str ? !(info.x_compress[0] || x_type == g0e->GetReturnType()) || info.x_off[0] || info.x_off[1] ||
	                     (bool)info.x_compress[0] != (bool)info.x_compress[1]
	               : !IsOrderedKey(x_type) || !IsOrderedKey(g0e->GetReturnType()) || info.x_compress[0] ||
	                     info.x_compress[1]) {
		return Declined(__LINE__);
	}
	Expression *distinct_key = nullptr;
	const bool distinct_only = agg.expressions.empty();
	if (distinct_only) {
		info.has_value = false;
		if (push.min_value > 0 || push.topk > 0) {
			return Declined(__LINE__);
		}
	} else if (agg.expressions[0]->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
		return Declined(__LINE__);
	}
	const bool eager = scan_l.eager || scan_r.eager;
	if (eager) {
		auto ea = distinct_only ? EagerAgg()
		                             : EagerCount(agg.expressions[0]->Cast<BoundAggregateExpression>(), projs, scan_l, scan_r);
		if (!ea.ok || ea.sum || ea.minmax) {
			return Declined(__LINE__);
		}
		int side;
		idx_t base;
		ColumnBinding b;
		if (ea.arg && (!SideOf(*ea.arg, gl, gr, side, base, b) || !NoNulls(context, side == 0 ? gl : gr, base))) {
			return Declined(__LINE__);
		}
	}
	if (eager) {
		info.has_value = false;
		info.eager = true;
		info.agg_type = LogicalType::BIGINT;
	} else if (!distinct_only) {
		auto &ae = agg.expressions[0]->Cast<BoundAggregateExpression>();
		if (ae.GetFilter() || ae.GetOrderBys() ||
		    (ae.IsDistinct() && (ae.Function().GetName() != "count" || ae.GetChildren().size() != 1))) {
			return Declined(__LINE__);
		}
		info.agg_type = ae.GetReturnType();
		vector<Layer> below;
		Expression *prod = ae.GetChildren().size() == 1 ? Defined(*ae.GetChildren()[0], projs, below) : nullptr;
		if (ae.IsDistinct()) {
			int64_t off = 0;
			shared_ptr<Expression> str_compress;
			distinct_key = ToScan(ThroughProjections(*ae.GetChildren()[0], projs, &off, &str_compress), scan_l, scan_r, true);
			if (!distinct_key) {
				return Declined(__LINE__);
			}
			info.has_value = false;
			info.distinct_keys = true;
		} else if (ae.Function().GetName() == "count_star" && ae.GetChildren().empty()) {
			info.has_value = false;
		} else if (ae.Function().GetName() == "sum" && prod &&
		           prod->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			auto &mul = prod->Cast<BoundFunctionExpression>();
			if (mul.Function().GetName() != "*" || mul.GetChildren().size() != 2) {
				return Declined(__LINE__);
			}
			int64_t voff[2] = {0, 0};
			auto v0 = ToScan(ThroughProjections(WithoutDecimalWidening(*mul.GetChildren()[0]), below, &voff[0]), scan_l,
			                 scan_r, false, &voff[0]);
			auto v1 = ToScan(ThroughProjections(WithoutDecimalWidening(*mul.GetChildren()[1]), below, &voff[1]), scan_l,
			                 scan_r, false, &voff[1]);
			if (voff[0] != 0 || voff[1] != 0) {
				return Declined(__LINE__);
			}
			SidePair v;
			if (!v0 || !v1 || !SameColumnBothSides(*v0, *v1, gl, gr, v)) {
				return Declined(__LINE__);
			}
			info.has_value = true;
			info.v_bind = v.l;
			const LogicalType v_type = v0->GetReturnType();
			if (!IsExactWeight(v_type) && v_type.id() != LogicalTypeId::DOUBLE && v_type.id() != LogicalTypeId::FLOAT) {
				return Declined(__LINE__);
			}
			info.v_int = IsExactWeight(v_type);
			info.prod_type = mul.GetReturnType();
		} else {
			return Declined(__LINE__);
		}
		auto at = info.agg_type.InternalType();
		if (at != PhysicalType::INT64 && at != PhysicalType::INT128 && at != PhysicalType::DOUBLE) {
			return Declined(__LINE__);
		}
	}
	bool have_eq = false, have_cmp = false;
	ColumnBinding k_l, k_r;
	for (auto &cond : join.conditions) {
		if (cond.GetComparisonType() == ExpressionType::COMPARE_EQUAL && !have_eq) {
			SidePair k;
			auto kl = ToScan(&cond.GetLHS(), scan_l, scan_r, true), kr = ToScan(&cond.GetRHS(), scan_l, scan_r, true);
			if (!kl || !kr || !SameColumnBothSides(*kl, *kr, gl, gr, k)) {
				return Declined(__LINE__);
			}
			info.k_bind = k.l;
			k_l = k.l;
			k_r = k.r;
			info.k_str = IsStringKey(kl->GetReturnType());
			if (!info.k_str && !IsOrderedKey(kl->GetReturnType())) {
				return Declined(__LINE__);
			}
			have_eq = true;
			continue;
		}
		bool lt = cond.GetComparisonType() == ExpressionType::COMPARE_LESSTHAN ||
		          cond.GetComparisonType() == ExpressionType::COMPARE_LESSTHANOREQUALTO;
		bool gt = cond.GetComparisonType() == ExpressionType::COMPARE_GREATERTHAN ||
		          cond.GetComparisonType() == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
		if ((lt || gt) && !have_cmp) {
			SidePair c;
			ColumnBinding left_b;
			auto cl = ToScan(&cond.GetLHS(), scan_l, scan_r, true), cr = ToScan(&cond.GetRHS(), scan_l, scan_r, true);
			if (!cl || !cr || !SameColumnBothSides(*cl, *cr, gl, gr, c, &left_b) || !(c.l == x.l)) {
				return Declined(__LINE__);
			}
			ColumnBinding u = left_b;
			if (gt) {
				u = (left_b == c.l) ? c.r : c.l;
			}
			bool eq = cond.GetComparisonType() == ExpressionType::COMPARE_LESSTHANOREQUALTO ||
			          cond.GetComparisonType() == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
			info.mode = eq ? TesseraPairMode::LE : TesseraPairMode::LT;
			info.col0_smaller = (u == g0);
			have_cmp = true;
			continue;
		}
		if ((cond.GetComparisonType() == ExpressionType::COMPARE_NOTEQUAL ||
		     cond.GetComparisonType() == ExpressionType::COMPARE_DISTINCT_FROM) &&
		    !have_cmp) {
			SidePair c;
			auto cl = ToScan(&cond.GetLHS(), scan_l, scan_r, true), cr = ToScan(&cond.GetRHS(), scan_l, scan_r, true);
			if (!cl || !cr || !SameColumnBothSides(*cl, *cr, gl, gr, c) || !(c.l == x.l)) {
				return Declined(__LINE__);
			}
			info.mode = TesseraPairMode::NE;
			have_cmp = true;
			continue;
		}
		return Declined(__LINE__);
	}
	if (!have_eq || info.k_bind == info.x_bind || (info.has_value && (info.v_bind == info.k_bind))) {
		return Declined(__LINE__);
	}
	if (distinct_key) {
		int side;
		idx_t base;
		ColumnBinding b;
		if (!SideOf(*distinct_key, gl, gr, side, base, b) || base != BaseColumn(gl, info.k_bind)) {
			return Declined(__LINE__);
		}
	}
	if (dist) {
		if (info.has_value || distinct_only || info.eager || info.distinct_keys ||
		    !DistinctGroups(*dist, projs, dist_below, scan_l, scan_r, {x.l, x.r}, {k_l, k_r})) {
			return Declined(__LINE__);
		}
		info.distinct_keys = true;
	}
	if (!NoNulls(context, gl, BaseColumn(gl, info.x_bind)) ||
	    (info.has_value && !NoNulls(context, gl, BaseColumn(gl, info.v_bind)))) {
		return Declined(__LINE__);
	}
	if (!JoinExpands(context, Expansion(context, gl, BaseColumn(gl, info.k_bind), nullptr, 0), false)) {
		if (limited) {
			*limited = true;
		}
		return Declined(__LINE__);
	}
	auto join_owned = std::move(*slot);
	auto agg_owned = unique_ptr_cast<LogicalOperator, LogicalAggregate>(std::move(plan));
	agg_owned->children.clear();
	auto child = TakeScan(join_owned->children[0]);
	child->Cast<LogicalGet>().dynamic_filters = nullptr;
	if (info.eager) {
		agg_owned->expressions[0] = make_uniq<BoundConstantExpression>(Value(LogicalType::BIGINT));
	}
	info.min_value = push.min_value;
	info.topk = push.topk;
	if (push.group_topk > 0 && push.group_cols.size() == 1 && push.group_cols[0] < 2 && !distinct_only) {
		info.group_topk = push.group_topk;
		if (info.mode == TesseraPairMode::FULL || info.mode == TesseraPairMode::NE) {
			info.group_of = TesseraGroupOf::EACH;
		} else {
			info.group_of = (push.group_cols[0] == 0) == info.col0_smaller ? TesseraGroupOf::LOWER : TesseraGroupOf::HIGHER;
		}
	}
	plan = make_uniq<LogicalTessera>(std::move(agg_owned), std::move(child), std::move(info));
	plan->ResolveOperatorTypes();
	return true;
}

struct Input {
	LogicalGet *get = nullptr;
	LogicalOperator *op = nullptr;
	vector<ColumnBinding> binds;
	bool whole = false;
};

static idx_t InputColumn(const Input &in, const ColumnBinding &b) {
	if (in.get) {
		return BaseColumn(*in.get, b);
	}
	for (idx_t i = 0; i < in.binds.size(); i++) {
		if (in.binds[i] == b) {
			return i;
		}
	}
	return DConstants::INVALID_INDEX;
}

static bool SideOf(Expression &e, const Input &l, const Input &r, int &side, idx_t &base, ColumnBinding &b) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	b = e.Cast<BoundColumnRefExpression>().Binding();
	for (side = 0; side < 2; side++) {
		base = InputColumn(side == 0 ? l : r, b);
		if (base != DConstants::INVALID_INDEX) {
			return true;
		}
	}
	return false;
}

static LogicalGet *ScanColumnOf(LogicalOperator *op, ColumnBinding b, idx_t &base, bool casts = false) {
	while (op) {
		switch (op->type) {
		case LogicalOperatorType::LOGICAL_GET: {
			auto &g = op->Cast<LogicalGet>();
			base = BaseColumn(g, b);
			return base == DConstants::INVALID_INDEX ? nullptr : &g;
		}
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			if (op->Cast<LogicalComparisonJoin>().join_type != JoinType::INNER || op->children.size() != 2) {
				return nullptr;
			}
			LogicalOperator *from = nullptr;
			for (auto &c : op->children) {
				for (auto &cb : c->GetColumnBindings()) {
					if (cb == b) {
						from = c.get();
					}
				}
			}
			if (!from) {
				return nullptr;
			}
			op = from;
			continue;
		}
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			const bool proj = op->type == LogicalOperatorType::LOGICAL_PROJECTION;
			if (!proj && op->Cast<LogicalAggregate>().grouping_sets.size() > 1) {
				return nullptr;
			}
			auto &exprs = proj ? op->expressions : op->Cast<LogicalAggregate>().groups;
			const TableIndex index = proj ? op->Cast<LogicalProjection>().table_index : op->Cast<LogicalAggregate>().group_index;
			if (b.table_index != index || b.column_index >= exprs.size()) {
				return nullptr;
			}
			const Expression *e = exprs[b.column_index].get();
			while (proj && casts) {
				if (BoundCastExpression::IsCast(*e) && !BoundCastExpression::IsTryCast(e->Cast<BoundFunctionExpression>())) {
					e = &BoundCastExpression::Child(e->Cast<BoundFunctionExpression>());
				} else if (IsCompressFunction(*e)) {
					e = e->Cast<BoundFunctionExpression>().GetChildren()[0].get();
				} else {
					break;
				}
			}
			if (e->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return nullptr;
			}
			b = e->Cast<BoundColumnRefExpression>().Binding();
			break;
		}
		case LogicalOperatorType::LOGICAL_WINDOW:
			if (b.table_index == op->Cast<LogicalWindow>().window_index) {
				return nullptr;
			}
			break;
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_DISTINCT:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_TOP_N:
			break;
		default:
			return nullptr;
		}
		op = op->children.size() == 1 ? op->children[0].get() : nullptr;
	}
	return nullptr;
}

static bool CountColumn(LogicalOperator *op, ColumnBinding b) {
	while (op) {
		switch (op->type) {
		case LogicalOperatorType::LOGICAL_PROJECTION: {
			auto &p = op->Cast<LogicalProjection>();
			if (b.table_index != p.table_index || b.column_index >= p.expressions.size()) {
				return false;
			}
			const Expression *e = p.expressions[b.column_index].get();
			if (IsFinalize(*e)) {
				e = e->Cast<BoundFunctionExpression>().GetChildren()[0].get();
			}
			if (e->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return false;
			}
			b = e->Cast<BoundColumnRefExpression>().Binding();
			break;
		}
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &a = op->Cast<LogicalAggregate>();
			if (b.table_index != a.aggregate_index || b.column_index >= a.expressions.size() ||
			    a.expressions[b.column_index]->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
				return false;
			}
			auto &e = a.expressions[b.column_index]->Cast<BoundAggregateExpression>();
			const auto &name = e.Function().GetName();
			if (name == "count_star" || name == "count") {
				return true;
			}
			if (name != "combine_aggr" || e.GetChildren().empty() ||
			    e.GetChildren()[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return false;
			}
			b = e.GetChildren()[0]->Cast<BoundColumnRefExpression>().Binding();
			break;
		}
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			if (op->Cast<LogicalComparisonJoin>().join_type != JoinType::INNER || op->children.size() != 2) {
				return false;
			}
			LogicalOperator *from = nullptr;
			for (auto &c : op->children) {
				for (auto &cb : c->GetColumnBindings()) {
					if (cb == b) {
						from = c.get();
					}
				}
			}
			op = from;
			continue;
		}
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_TOP_N:
			break;
		default:
			return false;
		}
		op = op->children.size() == 1 ? op->children[0].get() : nullptr;
	}
	return false;
}

static bool NoNulls(ClientContext &context, const Input &in, idx_t base) {
	if (in.get) {
		return NoNulls(context, *in.get, base);
	}
	if (!in.op || base >= in.binds.size()) {
		return false;
	}
	idx_t at;
	LogicalGet *g = ScanColumnOf(in.op, in.binds[base], at, in.whole);
	return (g && NoNulls(context, *g, at)) || (in.whole && CountColumn(in.op, in.binds[base]));
}

static bool InputStats(ClientContext &context, const Input &in, const ColumnBinding &k, double &n, double &v) {
	if (in.get) {
		n = TableRows(context, *in.get);
		v = ColumnDistinct(context, *in.get, BaseColumn(*in.get, k));
	} else {
		idx_t base;
		LogicalGet *g = in.op->has_estimated_cardinality ? ScanColumnOf(in.op, k, base, in.whole) : nullptr;
		if (!g) {
			return false;
		}
		n = (double)in.op->estimated_cardinality;
		v = ColumnDistinct(context, *g, base);
	}
	return n >= 0 && v > 0;
}

static bool ScanReadsAgain(ClientContext &context, const LogicalGet &g) {
	if (!g.function.function || g.function.in_out_function || !g.children.empty() || g.extra_info.sample_options) {
		return false;
	}
	if (g.GetTable()) {
		return true;
	}
	const string name = g.function.GetDefinition()->GetName().GetIdentifierName();
	if (name == "pandas_scan" || name == "parquet_scan" || name == "read_parquet") {
		return true;
	}
	if (name != "read_csv" && name != "read_csv_auto") {
		return false;
	}
	for (auto &p : g.named_parameters) {
		if (StringUtil::Contains(StringUtil::Lower(p.first.GetIdentifierName()), "rejects")) {
			return false;
		}
	}
	auto &fs = FileSystem::GetFileSystem(context);
	auto no_pipe = [&](const Value &v) {
		return v.type().id() == LogicalTypeId::VARCHAR && !v.IsNull() && !fs.IsPipe(StringValue::Get(v));
	};
	if (g.parameters.size() != 1) {
		return false;
	}
	if (g.parameters[0].type().id() != LogicalTypeId::LIST) {
		return no_pipe(g.parameters[0]);
	}
	for (auto &v : ListValue::GetChildren(g.parameters[0])) {
		if (!no_pipe(v)) {
			return false;
		}
	}
	return true;
}

struct KeyCounter {
	struct Cell {
		hash_t hash = 0;
		uint32_t n[2][2] = {{0, 0}, {0, 0}};
		bool Used() const {
			return n[0][0] || n[0][1] || n[1][0] || n[1][1];
		}
	};
	vector<Cell> cells = vector<Cell>(idx_t(1) << 12);
	idx_t used = 0;
	Cell &Find(hash_t h) {
		const idx_t mask = cells.size() - 1;
		idx_t i = h & mask;
		while (cells[i].Used() && cells[i].hash != h) {
			i = (i + 1) & mask;
		}
		return cells[i];
	}
	void Add(hash_t h, idx_t input, idx_t half) {
		if ((used + 1) * 2 > cells.size()) {
			vector<Cell> old(cells.size() * 2);
			old.swap(cells);
			for (auto &c : old) {
				if (c.Used()) {
					Find(c.hash) = c;
				}
			}
		}
		Cell &c = Find(h);
		used += c.Used() ? 0 : 1;
		c.hash = h;
		c.n[input][half]++;
	}
};

struct ScanSize {
	double rows = -1;
	vector<idx_t> parts;
};

struct OptimizedPlan {
	explicit OptimizedPlan(unique_ptr<LogicalOperator> &plan_p) : plan(plan_p) {
	}
	unique_ptr<LogicalOperator> &plan;
	std::unordered_map<const LogicalGet *, ScanSize> sizes;
};
static thread_local OptimizedPlan *optimized_plan = nullptr;
struct OptimizedPlanScope {
	explicit OptimizedPlanScope(unique_ptr<LogicalOperator> &plan) : state(plan), outer(optimized_plan) {
		optimized_plan = &state;
	}
	~OptimizedPlanScope() {
		optimized_plan = outer;
	}
	OptimizedPlan state;
	OptimizedPlan *outer;
};

static ScanSize SizeOfScan(ClientContext &context, LogicalGet &g) {
	if (optimized_plan) {
		auto it = optimized_plan->sizes.find(&g);
		if (it != optimized_plan->sizes.end()) {
			return it->second;
		}
	}
	ScanSize size;
	size.rows = TableRows(context, g);
	const string name = g.function.GetDefinition()->GetName().GetIdentifierName();
	auto local_path = [](const Value &v) {
		return v.type().id() == LogicalTypeId::VARCHAR && !v.IsNull() && !FileSystem::IsRemoteFile(StringValue::Get(v));
	};
	bool local = g.parameters.size() == 1;
	if (local && g.parameters[0].type().id() == LogicalTypeId::LIST) {
		for (auto &v : ListValue::GetChildren(g.parameters[0])) {
			local = local && local_path(v);
		}
	} else if (local) {
		local = local_path(g.parameters[0]);
	}
	if (name == "pandas_scan" && size.rows > 0) {
		size.parts.assign(idx_t(size.rows) / PANDAS_MORSEL_ROWS, PANDAS_MORSEL_ROWS);
		size.parts.push_back(idx_t(size.rows) % PANDAS_MORSEL_ROWS);
	} else if (((name == "parquet_scan" || name == "read_parquet") && g.function.get_partition_stats && local) ||
	           (g.GetTable() && g.function.get_partition_stats && g.function.set_partitions_to_scan)) {
		GetPartitionStatsInput input(g.function, g.bind_data.get());
		for (auto &stats : g.function.get_partition_stats(context, input)) {
			size.parts.push_back(stats.count);
		}
	}
	idx_t total = 0, largest = 0;
	for (auto n : size.parts) {
		total += n;
		largest = MaxValue(largest, n);
	}
	if (total > 0) {
		size.rows = double(total);
	}
	if (total <= SAMPLE_ROWS || largest * 4 >= total * 3 || g.table_filters.HasFilters() ||
	    g.table_filters.HasMultiColumnFilters()) {
		size.parts.clear();
	}
	if (optimized_plan) {
		optimized_plan->sizes[&g] = size;
	}
	return size;
}

struct NoReadAhead {
	explicit NoReadAhead(ClientContext &context)
	    : settings(ClientConfig::GetConfig(context).user_settings), was_set(settings.IsSet(ReadAheadDepthSetting::SettingIndex)) {
		if (was_set) {
			context.TryGetCurrentUserSetting(ReadAheadDepthSetting::SettingIndex, depth);
		}
		settings.SetUserSetting(ReadAheadDepthSetting::SettingIndex, Value::BIGINT(0));
	}
	~NoReadAhead() {
		if (was_set) {
			settings.SetUserSetting(ReadAheadDepthSetting::SettingIndex, depth);
		} else {
			settings.ClearSetting(ReadAheadDepthSetting::SettingIndex);
		}
	}
	LocalUserSettings &settings;
	const bool was_set;
	Value depth;
};

template <class F>
static void ForEachKey(DataChunk &chunk, const vector<idx_t> &pos, Vector &hashes, vector<UnifiedVectorFormat> &keys, F &&f) {
	const idx_t n = chunk.size();
	VectorOperations::Hash(chunk.data[pos[0]], hashes, n);
	for (idx_t c = 0; c < pos.size(); c++) {
		if (c > 0) {
			VectorOperations::CombineHash(hashes, chunk.data[pos[c]], n);
		}
		chunk.data[pos[c]].ToUnifiedFormat(keys[c]);
	}
	UnifiedVectorFormat h;
	hashes.ToUnifiedFormat(h);
	auto hash = UnifiedVectorFormat::GetData<hash_t>(h);
	for (idx_t r = 0; r < n; r++) {
		bool valid = true;
		for (auto &k : keys) {
			valid = valid && k.validity.RowIsValid(k.sel->get_index(r));
		}
		if (valid) {
			f(hash[h.sel->get_index(r)]);
		}
	}
}

static void CountKeys(ClientContext &context, LogicalGet &g, const vector<idx_t> &pos, idx_t input, KeyCounter &counter,
                      idx_t &rows, idx_t half_rows[2], bool &whole, const vector<idx_t> &parts) {
	vector<idx_t> projection;
	for (auto &p : g.projection_ids) {
		projection.push_back(p);
	}
	unique_ptr<TableFilterSet> filters;
	if (g.table_filters.HasFilters() || g.table_filters.HasMultiColumnFilters()) {
		filters = g.table_filters.Copy();
	}
	TableFunctionInitInput init(g.bind_data.get(), g.GetColumnIds(), projection, filters.get());
	const bool by_row_group = !parts.empty() && g.GetTable() && g.function.set_partitions_to_scan;
	unique_ptr<GlobalTableFunctionState> global;
	if (g.function.init_global && !by_row_group) {
		unique_ptr<NoReadAhead> no_read_ahead;
		if (!parts.empty()) {
			no_read_ahead = make_uniq<NoReadAhead>(context);
		}
		global = g.function.init_global(context, init);
	}
	ThreadContext thread(context);
	ExecutionContext execution(context, thread, nullptr);
	unique_ptr<LocalTableFunctionState> local;
	TableFunctionInput data(g.bind_data.get(), nullptr, global.get());
	DataChunk chunk;
	chunk.Initialize(context, g.types);
	Vector hashes(LogicalType::HASH);
	vector<UnifiedVectorFormat> keys(pos.size());
	rows = 0;
	half_rows[0] = half_rows[1] = 0;
	whole = false;
	auto read_chunk = [&](idx_t half) {
		chunk.Reset();
		data.async_result = AsyncResultType::IMPLICIT;
		g.function.function(context, data, chunk);
		const idx_t n = chunk.size();
		if (n == 0) {
			return n;
		}
		ForEachKey(chunk, pos, hashes, keys, [&](hash_t hash) { counter.Add(hash, input, half); });
		rows += n;
		half_rows[half] += n;
		return n;
	};
	if (parts.empty()) {
		if (g.function.init_local) {
			local = g.function.init_local(execution, init, global.get());
		}
		data.local_state = local.get();
		while (rows < SAMPLE_ROWS) {
			if (read_chunk(rows >= SAMPLE_ROWS / 2 ? 1 : 0) == 0) {
				whole = true;
				return;
			}
		}
		return;
	}
	idx_t total = 0;
	for (auto n : parts) {
		total += n;
	}
	double owed = 0;
	for (idx_t p = 0; p < parts.size(); p++) {
		const idx_t part_rows = parts[p];
		owed += double(SAMPLE_ROWS) * double(part_rows) / double(total);
		if (by_row_group && (part_rows == 0 || owed < double(MinValue<idx_t>(part_rows, STANDARD_VECTOR_SIZE)))) {
			continue;
		}
		unique_ptr<FunctionData> part_bind;
		unique_ptr<GlobalTableFunctionState> part_global;
		if (by_row_group) {
			part_bind = g.bind_data->Copy();
			g.function.set_partitions_to_scan(vector<idx_t> {p}, part_bind.get());
			TableFunctionInitInput part_init(part_bind.get(), g.GetColumnIds(), projection, filters.get());
			part_global = g.function.init_global(context, part_init);
			local = g.function.init_local ? g.function.init_local(execution, part_init, part_global.get()) : nullptr;
			data.bind_data = part_bind.get();
			data.global_state = part_global.get();
		} else {
			local = g.function.init_local(execution, init, global.get());
		}
		data.local_state = local.get();
		const idx_t half = half_rows[0] <= half_rows[1] ? 0 : 1;
		idx_t left = part_rows;
		while (left > 0 && owed >= double(MinValue<idx_t>(left, STANDARD_VECTOR_SIZE))) {
			const idx_t n = read_chunk(half);
			if (n == 0) {
				break;
			}
			owed -= double(n);
			left -= MinValue(n, left);
		}
		if (by_row_group) {
			local.reset();
			data.local_state = nullptr;
			data.global_state = nullptr;
			data.bind_data = nullptr;
		} else if (left > 0 && owed >= double(MinValue<idx_t>(left, STANDARD_VECTOR_SIZE))) {
			return;
		}
	}
}

static constexpr idx_t SAMPLE_SEED = 2029;
static bool SampledColumns(LogicalGet &g, const vector<ColumnBinding> &keys, vector<ColumnIndex> &columns,
                           vector<LogicalType> &types) {
	auto &ids = g.GetColumnIds();
	for (auto &k : keys) {
		if (k.table_index != g.table_index || k.column_index >= ids.size()) {
			return false;
		}
		const idx_t c = ids[k.column_index].GetPrimaryIndex();
		if (c >= g.returned_types.size() || ids[k.column_index].HasChildren()) {
			return false;
		}
		columns.push_back(ids[k.column_index]);
		types.push_back(g.returned_types[c]);
	}
	return true;
}

static bool SampledTogether(LogicalGet &gx, LogicalGet &gy, double rows) {
	auto filtered = [](LogicalGet &g) {
		return g.table_filters.HasFilters() || g.table_filters.HasMultiColumnFilters();
	};
	auto table_scan = [](LogicalGet &g) {
		return g.GetTable() && g.function.init_global && g.function.GetDefinition()->GetName().GetIdentifierName() == "seq_scan";
	};
	return table_scan(gx) && table_scan(gy) && gx.GetTable().get() == gy.GetTable().get() && !filtered(gx) && !filtered(gy) &&
	       rows > double(SAMPLE_ROWS);
}

static void SampleTableKeys(ClientContext &context, LogicalGet &g, const vector<ColumnBinding> &keys, idx_t input, double rate,
                            KeyCounter &counter, idx_t &rows, vector<row_t> &units, std::unordered_map<hash_t, uint32_t> &in_unit,
                            double &within) {
	vector<ColumnIndex> columns;
	vector<LogicalType> types;
	SampledColumns(g, keys, columns, types);
	vector<idx_t> pos;
	for (idx_t c = 0; c < columns.size(); c++) {
		pos.push_back(c);
	}
	columns.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
	types.push_back(LogicalType::ROW_TYPE);
	SampleOptions options {int64_t(SAMPLE_SEED)};
	options.method = SampleMethod::SYSTEM_SAMPLE;
	options.is_percentage = true;
	options.repeatable = true;
	options.sample_size = Value::DOUBLE(100.0 * rate);
	vector<idx_t> projection;
	TableFunctionInitInput init(g.bind_data.get(), columns, projection, nullptr, &options);
	auto global = g.function.init_global(context, init);
	ThreadContext thread(context);
	ExecutionContext execution(context, thread, nullptr);
	auto local = g.function.init_local ? g.function.init_local(execution, init, global.get()) : nullptr;
	TableFunctionInput data(g.bind_data.get(), local.get(), global.get());
	DataChunk chunk;
	chunk.Initialize(context, types);
	Vector hashes(LogicalType::HASH);
	vector<UnifiedVectorFormat> key_data(pos.size());
	rows = 0;
	while (true) {
		chunk.Reset();
		data.async_result = AsyncResultType::IMPLICIT;
		g.function.function(context, data, chunk);
		const idx_t n = chunk.size();
		if (n == 0) {
			return;
		}
		UnifiedVectorFormat ids;
		chunk.data[pos.size()].ToUnifiedFormat(ids);
		const row_t unit = UnifiedVectorFormat::GetData<row_t>(ids)[ids.sel->get_index(0)];
		units.push_back(unit);
		const hash_t unit_hash = Hash(unit);
		ForEachKey(chunk, pos, hashes, key_data, [&](hash_t hash) {
			counter.Add(hash, input, 0);
			if (input == 0) {
				in_unit[CombineHash(hash, unit_hash)]++;
			} else {
				auto it = in_unit.find(CombineHash(hash, unit_hash));
				within += it == in_unit.end() ? 0.0 : double(it->second);
			}
		});
		rows += n;
	}
}

static double SampledExpansion(ClientContext &context, LogicalGet &gx, const vector<ColumnBinding> &kx, LogicalGet &gy,
                               const vector<ColumnBinding> &ky, double rows) {
	const double rate = double(SAMPLE_ROWS) / rows;
	KeyCounter counter;
	idx_t mx, my;
	vector<row_t> ux, uy;
	std::unordered_map<hash_t, uint32_t> in_unit;
	double within = 0;
	SampleTableKeys(context, gx, kx, 0, rate, counter, mx, ux, in_unit, within);
	SampleTableKeys(context, gy, ky, 1, rate, counter, my, uy, in_unit, within);
	if (ux != uy || mx != my) {
		if (getenv("TESSERA_VERBOSE")) {
			fprintf(stderr, "tessera: the two scans of one table read %zu and %zu vectors, not the same\n", ux.size(), uy.size());
		}
		return -1;
	}
	if (mx == 0) {
		return 0;
	}
	double joined = 0;
	for (auto &c : counter.cells) {
		joined += double(c.n[0][0]) * double(c.n[1][0]);
	}
	const double p = double(mx) / rows;
	const double pairs = (joined - within) / (p * p) + within / p;
	if (getenv("TESSERA_VERBOSE")) {
		fprintf(stderr, "tessera: read %llu of %.0f rows of one table in %zu vectors for both inputs, %.0f joined, %.0f in one vector\n",
		        (unsigned long long)mx, rows, ux.size(), joined, within);
	}
	return pairs / (2 * rows);
}

static LogicalOperator *FindCTE(LogicalOperator *op, TableIndex index) {
	if (!op) {
		return nullptr;
	}
	if (op->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE && op->Cast<LogicalMaterializedCTE>().table_index == index) {
		return op;
	}
	for (auto &child : op->children) {
		if (auto *found = FindCTE(child.get(), index)) {
			return found;
		}
	}
	return nullptr;
}

static LogicalGet *ScanOfInput(const Input &in, const vector<ColumnBinding> &keys, vector<ColumnBinding> &at_scan) {
	at_scan = keys;
	if (in.get) {
		return in.get;
	}
	if (!in.op || in.op->type != LogicalOperatorType::LOGICAL_CTE_REF || !optimized_plan) {
		return nullptr;
	}
	auto &ref = in.op->Cast<LogicalCTERef>();
	auto *cte = FindCTE(optimized_plan->plan.get(), ref.cte_index);
	if (!cte || cte->children.empty()) {
		return nullptr;
	}
	vector<idx_t> columns;
	for (auto &k : keys) {
		if (k.table_index != ref.table_index) {
			return nullptr;
		}
		columns.push_back(k.column_index.GetIndex());
	}
	LogicalOperator *cur = cte->children[0].get();
	while (cur->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &proj = cur->Cast<LogicalProjection>();
		auto bindings = cur->children[0]->GetColumnBindings();
		for (auto &c : columns) {
			if (c >= proj.expressions.size() || proj.expressions[c]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return nullptr;
			}
			auto &b = proj.expressions[c]->Cast<BoundColumnRefExpression>().Binding();
			idx_t p = 0;
			while (p < bindings.size() && !(bindings[p] == b)) {
				p++;
			}
			if (p == bindings.size()) {
				return nullptr;
			}
			c = p;
		}
		cur = cur->children[0].get();
	}
	if (cur->type != LogicalOperatorType::LOGICAL_GET) {
		return nullptr;
	}
	auto bindings = cur->GetColumnBindings();
	for (idx_t i = 0; i < columns.size(); i++) {
		if (columns[i] >= bindings.size()) {
			return nullptr;
		}
		at_scan[i] = bindings[columns[i]];
	}
	return &cur->Cast<LogicalGet>();
}

static double MeasuredExpansion(ClientContext &context, LogicalGet &gx, const vector<ColumnBinding> &kx, LogicalGet &gy,
                                const vector<ColumnBinding> &ky) {
	if (!ScanReadsAgain(context, gx) || !ScanReadsAgain(context, gy) || kx.empty() || kx.size() != ky.size()) {
		if (getenv("TESSERA_VERBOSE")) {
			fprintf(stderr, "tessera: the rule does not read scans %s and %s\n",
			        gx.function.GetDefinition()->GetName().GetIdentifierName().c_str(),
			        gy.function.GetDefinition()->GetName().GetIdentifierName().c_str());
		}
		return -1;
	}
	gx.ResolveOperatorTypes();
	gy.ResolveOperatorTypes();
	auto positions = [](LogicalGet &g, const vector<ColumnBinding> &keys, vector<idx_t> &pos) {
		auto bindings = g.GetColumnBindings();
		for (auto &k : keys) {
			idx_t p = 0;
			while (p < bindings.size() && !(bindings[p] == k)) {
				p++;
			}
			if (p == bindings.size()) {
				return false;
			}
			pos.push_back(p);
		}
		return true;
	};
	vector<idx_t> px, py;
	if (!positions(gx, kx, px) || !positions(gy, ky, py)) {
		return -1;
	}
	for (idx_t c = 0; c < px.size(); c++) {
		if (gx.types[px[c]] != gy.types[py[c]]) {
			return -1;
		}
	}
	const ScanSize size_x = SizeOfScan(context, gx), size_y = SizeOfScan(context, gy);
	const double rows_x = size_x.rows, rows_y = size_y.rows;
	vector<ColumnIndex> columns;
	vector<LogicalType> types;
	if (SampledTogether(gx, gy, rows_x) && SampledColumns(gx, kx, columns, types) && SampledColumns(gy, ky, columns, types)) {
		return SampledExpansion(context, gx, kx, gy, ky, rows_x);
	}
	KeyCounter counter;
	idx_t mx, my, hx[2], hy[2];
	bool wx, wy;
	CountKeys(context, gx, px, 0, counter, mx, hx, wx, size_x.parts);
	CountKeys(context, gy, py, 1, counter, my, hy, wy, size_y.parts);
	if (getenv("TESSERA_VERBOSE")) {
		fprintf(stderr, "tessera: partitions read a little of each: %llu and %llu\n", (unsigned long long)size_x.parts.size(),
		        (unsigned long long)size_y.parts.size());
	}
	if (mx + my == 0) {
		return 0;
	}
	double joined = 0, across = 0;
	for (auto &c : counter.cells) {
		joined += double(c.n[0][0] + c.n[0][1]) * double(c.n[1][0] + c.n[1][1]);
		across += double(c.n[0][0]) * double(c.n[1][1]) + double(c.n[0][1]) * double(c.n[1][0]);
	}
	double expansion = joined / double(mx + my);
	if (wx && wy) {
		return expansion;
	}
	const bool filtered = (!wx && (gx.table_filters.HasFilters() || gx.table_filters.HasMultiColumnFilters())) ||
	                      (!wy && (gy.table_filters.HasFilters() || gy.table_filters.HasMultiColumnFilters()));
	const double nx = wx ? double(mx) : rows_x, ny = wy ? double(my) : rows_y;
	if (getenv("TESSERA_VERBOSE")) {
		fprintf(stderr, "tessera: read %llu of %.0f and %llu of %.0f rows, %.0f joined, %.0f across the halves\n",
		        (unsigned long long)mx, nx, (unsigned long long)my, ny, joined, across);
	}
	const double fractions = double(hx[0]) / nx * (double(hy[1]) / ny) + double(hx[1]) / nx * (double(hy[0]) / ny);
	if (!filtered && fractions > 0 && nx >= double(mx) && ny >= double(my)) {
		expansion = std::max(expansion, across / fractions / (nx + ny));
	}
	return expansion;
}

static LogicalGet *ScanUnderJoins(ClientContext &context, const Input &in, const vector<ColumnBinding> &keys,
                                  vector<ColumnBinding> &at_scan, double &share) {
	if (in.get || !in.op || in.whole || !in.op->has_estimated_cardinality) {
		return nullptr;
	}
	LogicalGet *scan = nullptr;
	bool joined = false;
	at_scan.clear();
	for (auto &k : keys) {
		LogicalOperator *op = in.op;
		ColumnBinding b = k;
		while (op && op->type != LogicalOperatorType::LOGICAL_GET) {
			if (op->type == LogicalOperatorType::LOGICAL_PROJECTION) {
				auto &p = op->Cast<LogicalProjection>();
				if (b.table_index != p.table_index || b.column_index >= p.expressions.size()) {
					return nullptr;
				}
				const Expression *e = p.expressions[b.column_index].get();
				if (IsCompressFunction(*e)) {
					e = e->Cast<BoundFunctionExpression>().GetChildren()[0].get();
				}
				if (e->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					return nullptr;
				}
				b = e->Cast<BoundColumnRefExpression>().Binding();
				op = op->children[0].get();
			} else if (op->type == LogicalOperatorType::LOGICAL_FILTER) {
				op = op->children[0].get();
			} else if (op->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
			           op->Cast<LogicalComparisonJoin>().join_type == JoinType::INNER && op->children.size() == 2) {
				LogicalOperator *from = nullptr;
				for (auto &c : op->children) {
					for (auto &cb : c->GetColumnBindings()) {
						if (cb == b) {
							from = c.get();
						}
					}
				}
				joined = true;
				op = from;
			} else {
				return nullptr;
			}
		}
		if (!op || (scan && scan != op) || BaseColumn(op->Cast<LogicalGet>(), b) == DConstants::INVALID_INDEX) {
			return nullptr;
		}
		scan = &op->Cast<LogicalGet>();
		at_scan.push_back(b);
	}
	const double rows = scan ? TableRows(context, *scan) : -1;
	if (!joined || rows <= 0) {
		return nullptr;
	}
	share = std::min(1.0, double(in.op->estimated_cardinality) / rows);
	return scan;
}

static double TryMeasuredExpansion(ClientContext &context, LogicalGet &gx, const vector<ColumnBinding> &kx, LogicalGet &gy,
                                   const vector<ColumnBinding> &ky) {
	try {
		return MeasuredExpansion(context, gx, kx, gy, ky);
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &e) {
		if (getenv("TESSERA_VERBOSE")) {
			fprintf(stderr, "tessera: the rule could not read the inputs: %s\n", e.what());
		}
		return -1;
	}
}

static bool SkewedJoinExpands(ClientContext &context, LogicalGet &gx, const vector<ColumnBinding> &kx, LogicalGet &gy,
                              const vector<ColumnBinding> &ky) {
	const double m = TryMeasuredExpansion(context, gx, kx, gy, ky);
	return m >= 0 && MeasuredExpands(context, m);
}

static bool SignedRange(const LogicalType &t, __int128 &lo, __int128 &hi) {
	switch (t.id()) {
	case LogicalTypeId::TINYINT:
		lo = NumericLimits<int8_t>::Minimum(), hi = NumericLimits<int8_t>::Maximum();
		return true;
	case LogicalTypeId::SMALLINT:
		lo = NumericLimits<int16_t>::Minimum(), hi = NumericLimits<int16_t>::Maximum();
		return true;
	case LogicalTypeId::INTEGER:
		lo = NumericLimits<int32_t>::Minimum(), hi = NumericLimits<int32_t>::Maximum();
		return true;
	case LogicalTypeId::BIGINT:
		lo = NumericLimits<int64_t>::Minimum(), hi = NumericLimits<int64_t>::Maximum();
		return true;
	default:
		return false;
	}
}

static const Expression *IntegerCast(const Expression &e) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || !IsIntegerKey(e.GetReturnType())) {
		return nullptr;
	}
	auto &f = e.Cast<BoundFunctionExpression>();
	const Expression *child = nullptr;
	if (BoundCastExpression::IsCast(e)) {
		if (BoundCastExpression::IsTryCast(f)) {
			return nullptr;
		}
		child = &BoundCastExpression::Child(f);
	} else if (f.Function().GetName() == "__internal_compressed_materialization_cast" && f.GetChildren().size() == 1) {
		child = f.GetChildren()[0].get();
	}
	return child && IsIntegerKey(child->GetReturnType()) ? child : nullptr;
}

static bool IntBounds(ClientContext &context, const Expression &e, const Input &in, __int128 &lo, __int128 &hi) {
	__int128 tlo, thi;
	if (!SignedRange(e.GetReturnType(), tlo, thi)) {
		return false;
	}
	switch (e.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONSTANT: {
		auto &v = e.Cast<BoundConstantExpression>().GetValue();
		if (v.IsNull()) {
			return false;
		}
		lo = hi = v.GetValue<int64_t>();
		break;
	}
	case ExpressionClass::BOUND_COLUMN_REF: {
		if (!in.get) {
			return false;
		}
		auto st = ColumnStats(context, *in.get, BaseColumn(*in.get, e.Cast<BoundColumnRefExpression>().Binding()));
		if (!st || st->GetType().id() != e.GetReturnType().id() || !NumericStats::HasMinMax(*st)) {
			return false;
		}
		lo = NumericStats::Min(*st).GetValue<int64_t>();
		hi = NumericStats::Max(*st).GetValue<int64_t>();
		break;
	}
	case ExpressionClass::BOUND_CASE: {
		auto &c = e.Cast<BoundCaseExpression>();
		if (!IntBounds(context, c.Else(), in, lo, hi)) {
			return false;
		}
		for (auto &check : c.CaseChecks()) {
			__int128 l, h;
			if (!IntBounds(context, *check.then_expr, in, l, h)) {
				return false;
			}
			lo = std::min(lo, l), hi = std::max(hi, h);
		}
		break;
	}
	case ExpressionClass::BOUND_OPERATOR: {
		if (e.GetExpressionType() != ExpressionType::OPERATOR_COALESCE) {
			return false;
		}
		bool ok = true, first = true;
		ExpressionIterator::EnumerateChildren(e, [&](const Expression &c) {
			__int128 l, h;
			if (!ok || c.GetReturnType() != e.GetReturnType() || !IntBounds(context, c, in, l, h)) {
				ok = false;
				return;
			}
			lo = first ? l : std::min(lo, l), hi = first ? h : std::max(hi, h);
			first = false;
		});
		if (!ok || first) {
			return false;
		}
		break;
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &f = e.Cast<BoundFunctionExpression>();
		auto &ch = f.GetChildren();
		if (IntegerCast(e)) {
			if (!IntBounds(context, *IntegerCast(e), in, lo, hi)) {
				return false;
			}
			break;
		}
		if (BoundCastExpression::IsCast(e)) {
			if (BoundCastExpression::IsTryCast(f) || !IntBounds(context, BoundCastExpression::Child(f), in, lo, hi)) {
				return false;
			}
			break;
		}
		const auto &n = f.Function().GetName();
		for (auto &c : ch) {
			if (c->GetReturnType() != e.GetReturnType()) {
				return false;
			}
		}
		__int128 l0, h0, l1, h1;
		if (n == "-" && ch.size() == 1) {
			if (!IntBounds(context, *ch[0], in, l0, h0)) {
				return false;
			}
			lo = -h0, hi = -l0;
		} else if ((n == "+" || n == "-" || n == "*") && ch.size() == 2) {
			if (!IntBounds(context, *ch[0], in, l0, h0) || !IntBounds(context, *ch[1], in, l1, h1)) {
				return false;
			}
			if (n == "+") {
				lo = l0 + l1, hi = h0 + h1;
			} else if (n == "-") {
				lo = l0 - h1, hi = h0 - l1;
			} else {
				const __int128 p[4] = {l0 * l1, l0 * h1, h0 * l1, h0 * h1};
				lo = std::min(std::min(p[0], p[1]), std::min(p[2], p[3]));
				hi = std::max(std::max(p[0], p[1]), std::max(p[2], p[3]));
			}
		} else if ((n == "%" || n == "mod") && ch.size() == 2 &&
		           ch[1]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			if (!IntBounds(context, *ch[0], in, l0, h0) || !IntBounds(context, *ch[1], in, l1, h1) || l1 == 0 ||
			    l1 == -1) {
				return false;
			}
			const __int128 m = (l1 < 0 ? -l1 : l1) - 1;
			lo = l0 >= 0 ? 0 : std::max(l0, -m);
			hi = h0 <= 0 ? 0 : std::min(h0, m);
		} else {
			return false;
		}
		break;
	}
	default:
		return false;
	}
	return lo >= tlo && hi <= thi;
}

static bool DecimalStored(const Value &v, __int128 &out) {
	if (v.IsNull() || v.type().id() != LogicalTypeId::DECIMAL) {
		return false;
	}
	switch (v.type().InternalType()) {
	case PhysicalType::INT16:
		out = v.GetValueUnsafe<int16_t>();
		return true;
	case PhysicalType::INT32:
		out = v.GetValueUnsafe<int32_t>();
		return true;
	case PhysicalType::INT64:
		out = v.GetValueUnsafe<int64_t>();
		return true;
	default:
		return false;
	}
}

static __int128 Pow10(int n) {
	__int128 p = 1;
	while (n-- > 0) {
		p *= 10;
	}
	return p;
}

static bool DecBounds(ClientContext &context, const Expression &e, const Input &in, __int128 &lo, __int128 &hi) {
	const LogicalType &t = e.GetReturnType();
	if (!IsDecimalWeight(t)) {
		return false;
	}
	const int scale = DecimalType::GetScale(t);
	const __int128 lim = Pow10(DecimalType::GetWidth(t)) - 1;
	auto arg = [&](const Expression &c, __int128 &l, __int128 &h, int &s) {
		if (c.GetReturnType().id() == LogicalTypeId::DECIMAL) {
			s = DecimalType::GetScale(c.GetReturnType());
			return DecBounds(context, c, in, l, h);
		}
		s = 0;
		return IntBounds(context, c, in, l, h);
	};
	switch (e.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONSTANT:
		if (!DecimalStored(e.Cast<BoundConstantExpression>().GetValue(), lo)) {
			return false;
		}
		hi = lo;
		break;
	case ExpressionClass::BOUND_COLUMN_REF: {
		lo = -lim, hi = lim;
		if (in.get) {
			auto st = ColumnStats(context, *in.get, BaseColumn(*in.get, e.Cast<BoundColumnRefExpression>().Binding()));
			__int128 a, b;
			if (st && st->GetType() == t && NumericStats::HasMinMax(*st) && DecimalStored(NumericStats::Min(*st), a) &&
			    DecimalStored(NumericStats::Max(*st), b)) {
				lo = a, hi = b;
			}
		}
		break;
	}
	case ExpressionClass::BOUND_CASE: {
		auto &c = e.Cast<BoundCaseExpression>();
		if (c.Else().GetReturnType() != t || !DecBounds(context, c.Else(), in, lo, hi)) {
			return false;
		}
		for (auto &check : c.CaseChecks()) {
			__int128 l, h;
			if (check.then_expr->GetReturnType() != t || !DecBounds(context, *check.then_expr, in, l, h)) {
				return false;
			}
			lo = std::min(lo, l), hi = std::max(hi, h);
		}
		break;
	}
	case ExpressionClass::BOUND_OPERATOR: {
		if (e.GetExpressionType() != ExpressionType::OPERATOR_COALESCE) {
			return false;
		}
		bool ok = true, first = true;
		ExpressionIterator::EnumerateChildren(e, [&](const Expression &c) {
			__int128 l, h;
			if (!ok || c.GetReturnType() != t || !DecBounds(context, c, in, l, h)) {
				ok = false;
				return;
			}
			lo = first ? l : std::min(lo, l), hi = first ? h : std::max(hi, h);
			first = false;
		});
		if (!ok || first) {
			return false;
		}
		break;
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &f = e.Cast<BoundFunctionExpression>();
		auto &ch = f.GetChildren();
		if (BoundCastExpression::IsCast(e)) {
			if (BoundCastExpression::IsTryCast(f)) {
				return false;
			}
			int s;
			if (!arg(BoundCastExpression::Child(f), lo, hi, s) || s > scale) {
				return false;
			}
			lo *= Pow10(scale - s), hi *= Pow10(scale - s);
			break;
		}
		const auto &n = f.Function().GetName();
		__int128 l0, h0, l1, h1;
		int s0, s1;
		if (n == "-" && ch.size() == 1) {
			if (!arg(*ch[0], l0, h0, s0) || s0 != scale) {
				return false;
			}
			lo = -h0, hi = -l0;
		} else if ((n == "+" || n == "-") && ch.size() == 2) {
			if (!arg(*ch[0], l0, h0, s0) || !arg(*ch[1], l1, h1, s1) || s0 != scale || s1 != scale) {
				return false;
			}
			lo = n == "+" ? l0 + l1 : l0 - h1, hi = n == "+" ? h0 + h1 : h0 - l1;
		} else if (n == "*" && ch.size() == 2) {
			if (!arg(*ch[0], l0, h0, s0) || !arg(*ch[1], l1, h1, s1) || s0 + s1 != scale) {
				return false;
			}
			const __int128 q[4] = {l0 * l1, l0 * h1, h0 * l1, h0 * h1};
			lo = std::min(std::min(q[0], q[1]), std::min(q[2], q[3]));
			hi = std::max(std::max(q[0], q[1]), std::max(q[2], q[3]));
		} else {
			return false;
		}
		break;
	}
	default:
		return false;
	}
	return lo >= -lim && hi <= lim;
}

static bool NeverNull(ClientContext &context, const Expression &e, const Input &in) {
	switch (e.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONSTANT:
		return !e.Cast<BoundConstantExpression>().GetValue().IsNull();
	case ExpressionClass::BOUND_COLUMN_REF:
		return NoNulls(context, in, InputColumn(in, e.Cast<BoundColumnRefExpression>().Binding()));
	case ExpressionClass::BOUND_CASE: {
		auto &c = e.Cast<BoundCaseExpression>();
		bool all = NeverNull(context, c.Else(), in);
		for (auto &check : c.CaseChecks()) {
			all = all && NeverNull(context, *check.then_expr, in);
		}
		return all;
	}
	case ExpressionClass::BOUND_OPERATOR: {
		if (e.GetExpressionType() != ExpressionType::OPERATOR_COALESCE) {
			return false;
		}
		bool any = false;
		ExpressionIterator::EnumerateChildren(e, [&](const Expression &c) { any = any || NeverNull(context, c, in); });
		return any;
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &f = e.Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsCast(e)) {
			return !BoundCastExpression::IsTryCast(f) && NeverNull(context, BoundCastExpression::Child(f), in);
		}
		const auto &n = f.Function().GetName();
		if (n != "+" && n != "-" && n != "*") {
			return false;
		}
		bool all = true;
		for (auto &c : f.GetChildren()) {
			all = all && NeverNull(context, *c, in);
		}
		return all;
	}
	default:
		return false;
	}
}

static bool MayThrow(ClientContext &context, const Expression &e, const Input &in) {
	bool kids = false, kids_duck = false;
	ExpressionIterator::EnumerateChildren(e, [&](const Expression &c) {
		kids = kids || MayThrow(context, c, in);
		kids_duck = kids_duck || c.CanThrow();
	});
	if (kids) {
		return true;
	}
	if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &f = e.Cast<BoundFunctionExpression>();
	if (IsDecimalWeight(e.GetReturnType()) &&
	    (BoundCastExpression::IsCast(e) ||
	     ((f.Function().GetName() == "+" || f.Function().GetName() == "-" || f.Function().GetName() == "*") &&
	      !f.GetChildren().empty() && f.GetChildren().size() <= 2))) {
		__int128 lo, hi;
		return !DecBounds(context, e, in, lo, hi);
	}
	if (IntegerCast(e)) {
		__int128 lo, hi;
		return !IntBounds(context, e, in, lo, hi);
	}
	if (f.Function().GetErrorMode() != FunctionErrors::CAN_THROW_RUNTIME_ERROR) {
		return f.CanThrow() && !kids_duck;
	}
	auto &ch = f.GetChildren();
	auto bounds_raise = [&](idx_t at) {
		if (!in.get || ch[at]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return true;
		}
		auto st = ColumnStats(context, *in.get, BaseColumn(*in.get, ch[at]->Cast<BoundColumnRefExpression>().Binding()));
		if (!st || !NumericStats::HasMinMax(*st)) {
			return true;
		}
		for (auto &bound : {NumericStats::Min(*st), NumericStats::Max(*st)}) {
			auto probe = f.Copy();
			probe->Cast<BoundFunctionExpression>().GetChildrenMutable()[at] = make_uniq<BoundConstantExpression>(bound);
			try {
				ExpressionExecutor::EvaluateScalar(context, *probe);
			} catch (std::exception &) {
				return true;
			}
		}
		return false;
	};
	if (BoundCastExpression::IsCast(e)) {
		return !(ch.size() == 1 && ch[0]->GetReturnType().id() == LogicalTypeId::DATE &&
		         f.GetReturnType().id() == LogicalTypeId::TIMESTAMP && !bounds_raise(0));
	}
	const auto &n = f.Function().GetName();
	auto constant = [&](idx_t i) -> const Value * {
		return i < ch.size() && ch[i]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
		               !ch[i]->Cast<BoundConstantExpression>().GetValue().IsNull()
		           ? &ch[i]->Cast<BoundConstantExpression>().GetValue()
		           : nullptr;
	};
	if ((n == "%" || n == "mod" || n == "//" || n == "fdiv") && ch.size() == 2 && constant(1) &&
	    IsIntegerKey(constant(1)->type())) {
		const int64_t d = constant(1)->GetValue<int64_t>();
		return d == 0 || d == -1;
	}
	const bool part = n == "date_part" || n == "datepart", trunc = n == "date_trunc" || n == "datetrunc";
	if ((part || trunc) && ch.size() == 2 && constant(0) && constant(0)->type().id() == LogicalTypeId::VARCHAR) {
		static const char *parts[] = {"millennium", "century", "decade", "year", "quarter", "month", "week",
		                              "day", "hour", "minute", "second", "millisecond", "microsecond"};
		const string p = StringUtil::Lower(constant(0)->GetValue<string>());
		bool known = false;
		for (auto *q : parts) {
			known = known || p == q;
		}
		const auto t = ch[1]->GetReturnType().id();
		if (!known || (t != LogicalTypeId::DATE && t != LogicalTypeId::TIMESTAMP)) {
			return true;
		}
		return !part && bounds_raise(1);
	}
	const auto rt = f.GetReturnType().id();
	if ((rt == LogicalTypeId::DOUBLE || rt == LogicalTypeId::FLOAT) &&
	    (((n == "+" || n == "-" || n == "*" || n == "/") && ch.size() == 2) || (n == "-" && ch.size() == 1))) {
		Value v;
		if (context.TryGetCurrentSetting("ieee_floating_point_ops", v) && !v.IsNull() && BooleanValue::Get(v)) {
			return false;
		}
		if (n != "/") {
			return true;
		}
		if (context.TryGetCurrentSetting("error_on_division_by_zero", v) && !v.IsNull() && !BooleanValue::Get(v)) {
			return false;
		}
		return !(constant(1) && constant(1)->GetValue<double>() != 0.0);
	}
	__int128 lo, hi;
	return !((n == "+" || n == "-" || n == "*") && IntBounds(context, e, in, lo, hi));
}

static shared_ptr<Expression> ComputedGroup(ClientContext &context, Expression &e, const vector<Layer> &projs,
                                            ScanSide &l, ScanSide &r, const Input &gl, const Input &gr, int &side) {
	vector<Layer> below;
	Expression *def = Defined(e, projs, below);
	if (def->IsVolatile() || def->HasSubquery() || def->HasParameter() || def->IsAggregate() || def->IsWindow()) {
		return nullptr;
	}
	const bool plain = def->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
	auto copy = def->Copy();
	bool ok = true;
	int inlined = 0;
	side = -1;
	std::function<void(unique_ptr<Expression> &, const vector<Layer> &, ScanSide *)> map =
	    [&](unique_ptr<Expression> &x, const vector<Layer> &layers, ScanSide *in) {
		if (!ok) {
			return;
		}
		if (x->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			const auto type = x->GetReturnType();
			int64_t off = 0;
			shared_ptr<Expression> str_compress;
			auto *through = ThroughProjections(*x, layers, &off, &str_compress);
			auto sc = in ? through : ToScan(through, l, r, false, &off);
			int s;
			idx_t base;
			ColumnBinding b;
			if (sc && off == 0 && !str_compress && SideOf(*sc, gl, gr, s, base, b)) {
				if (side >= 0 && s != side) {
					ok = false;
					return;
				}
				side = s;
				x = make_uniq<BoundColumnRefExpression>(sc->GetReturnType(), b);
			} else {
				vector<Layer> rest;
				Expression *d = Defined(*x, layers, rest);
				ScanSide *at = in;
				if (d->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
					if (in || !rest.empty()) {
						ok = false;
						return;
					}
					auto &db = d->Cast<BoundColumnRefExpression>().Binding();
					for (auto *sd : {&l, &r}) {
						if (!sd->layers.empty() && db.table_index == sd->layers[0].index) {
							at = sd;
						}
					}
					if (!at || at->padded) {
						ok = false;
						return;
					}
					d = Defined(*d, at->layers, rest);
				}
				const bool cast = d->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
				                  d->Cast<BoundFunctionExpression>().Function().GetName() ==
				                      "__internal_compressed_materialization_cast";
				if (d->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF || (IsCompressFunction(*d) && !cast) ||
				    d->IsVolatile() || d->HasSubquery() || d->HasParameter() || d->IsAggregate() || d->IsWindow() ||
				    ++inlined > 8) {
					ok = false;
					return;
				}
				auto inner = d->Copy();
				map(inner, rest, at);
				if (!ok) {
					return;
				}
				x = std::move(inner);
			}
			if (type != x->GetReturnType()) {
				if (!IsIntegerKey(type) || !IsIntegerKey(x->GetReturnType())) {
					ok = false;
					return;
				}
				x = BoundCastExpression::AddCastToType(context, std::move(x), type);
			}
			return;
		}
		if (x->GetExpressionClass() == ExpressionClass::BOUND_REF) {
			ok = false;
			return;
		}
		ExpressionIterator::EnumerateChildren(*x, [&](unique_ptr<Expression> &c) { map(c, layers, in); });
	};
	map(copy, below, nullptr);
	if (!ok || side < 0 || (plain && inlined == 0) || MayThrow(context, *copy, side == 0 ? gl : gr)) {
		return nullptr;
	}
	return shared_ptr<Expression>(copy.release());
}

static bool OnNulls(ClientContext &context, const Expression &e, Value &out) {
	auto copy = e.Copy();
	std::function<void(unique_ptr<Expression> &)> nulls = [&](unique_ptr<Expression> &x) {
		if (x->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			x = make_uniq<BoundConstantExpression>(Value(x->GetReturnType()));
			return;
		}
		ExpressionIterator::EnumerateChildren(*x, nulls);
	};
	nulls(copy);
	try {
		out = ExpressionExecutor::EvaluateScalar(context, *copy);
	} catch (std::exception &) {
		return false;
	}
	return true;
}

static shared_ptr<Expression> CastWeight(Expression &e, const vector<Layer> &layers, ScanSide &l, ScanSide &r,
                                         const Input &gl, const Input &gr, int &side, ColumnBinding &b) {
	vector<Layer> below;
	Expression *def = Defined(e, layers, below);
	if (!BoundCastExpression::IsCast(*def) || def->CanThrow() || def->GetReturnType().id() != LogicalTypeId::DOUBLE ||
	    BoundCastExpression::IsTryCast(def->Cast<BoundFunctionExpression>())) {
		return nullptr;
	}
	auto &child = const_cast<Expression &>(BoundCastExpression::Child(def->Cast<BoundFunctionExpression>()));
	int64_t off = 0;
	shared_ptr<Expression> str_compress;
	auto col = ToScan(ThroughProjections(child, below, &off, &str_compress), l, r, false, &off);
	idx_t base;
	if (!col || off != 0 || str_compress || !SideOf(*col, gl, gr, side, base, b) || !IsExactWeight(col->GetReturnType())) {
		return nullptr;
	}
	auto copy = def->Copy();
	BoundCastExpression::ChildMutable(copy->Cast<BoundFunctionExpression>()) =
	    make_uniq<BoundColumnRefExpression>(col->GetReturnType(), b);
	return shared_ptr<Expression>(copy.release());
}

static bool IsDistinctMarker(const BoundAggregateExpression &a);
static bool IsSumDistinctMarker(const BoundAggregateExpression &a);

static bool TryTesseraCross(ClientContext &context, unique_ptr<LogicalOperator> &plan, const TesseraPushdown &push,
                            Binder &binder, bool opaque = false, bool null_sums = false) {
	auto &agg = plan->Cast<LogicalAggregate>();
	if (agg.expressions.empty() || agg.grouping_sets.size() > 1 || !agg.grouping_functions.empty() || ExportsState(agg)) {
		return Declined(__LINE__);
	}
	for (auto &e : agg.expressions) {
		if (e->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
			return Declined(__LINE__);
		}
	}
	auto agg_is = [&](idx_t i, const char *name) {
		return agg.expressions[i]->Cast<BoundAggregateExpression>().Function().GetName() == name;
	};
	idx_t nsum = 0, navg = 0, main_agg = DConstants::INVALID_INDEX;
	bool many = false;
	struct SumFactor {
		ColumnBinding b;
		shared_ptr<Expression> cast;
		LogicalType type;
	};
	struct ManySum {
		vector<SumFactor> factors[2];
	};
	vector<ManySum> many_sums;
	bool int_sum_filtered = false;
	bool has_minmax = false;
	bool has_combine = false;
	bool has_distinct = false;
	bool has_stat = false;
	for (idx_t i = 0; i < agg.expressions.size(); i++) {
		if (!agg_is(i, "sum") && !agg_is(i, "avg")) {
			continue;
		}
		(agg_is(i, "sum") ? nsum : navg)++;
		if (main_agg == DConstants::INVALID_INDEX) {
			main_agg = i;
			continue;
		}
		auto &m = agg.expressions[main_agg]->Cast<BoundAggregateExpression>();
		auto &e = agg.expressions[i]->Cast<BoundAggregateExpression>();
		if (e.GetChildren().size() != 1 || m.GetChildren().size() != 1 || e.IsDistinct() || (e.GetFilter() && !null_sums) ||
		    e.GetOrderBys()) {
			return Declined(__LINE__);
		}
		many = many || !e.GetChildren()[0]->Equals(*m.GetChildren()[0]);
	}
	if (null_sums) {
		many = true;
	}
	if (many ? (navg > 0 && !null_sums) || agg.expressions.size() > 200
	         : (agg.expressions.size() > 3 || nsum > 1 || navg > 1 || (agg.expressions.size() == 3 && nsum + navg != 2))) {
		return Declined(__LINE__);
	}
	const bool two = agg.expressions.size() >= 2 || navg > 0;
	if (main_agg == DConstants::INVALID_INDEX) {
		main_agg = two ? 1 : 0;
	}
	vector<Layer> projs;
	unique_ptr<LogicalOperator> *slot = &plan->children[0];
	while ((*slot)->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		projs.push_back(LayerOf((*slot)->Cast<LogicalProjection>()));
		slot = &(*slot)->children[0];
	}
	LogicalFilter *above = nullptr;
	idx_t above_at = 0;
	if ((*slot)->type == LogicalOperatorType::LOGICAL_FILTER && !(*slot)->HasProjectionMap() &&
	    (*slot)->children.size() == 1) {
		above = &(*slot)->Cast<LogicalFilter>();
		above_at = projs.size();
		slot = &(*slot)->children[0];
		while ((*slot)->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			projs.push_back(LayerOf((*slot)->Cast<LogicalProjection>()));
			slot = &(*slot)->children[0];
		}
	}
	idx_t dist_below = 0;
	LogicalAggregate *dist = above ? nullptr : DistinctBelow(slot, projs, dist_below);
	if ((*slot)->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return Declined(__LINE__);
	}
	auto &join = (*slot)->Cast<LogicalComparisonJoin>();
	ScanSide scan_l, scan_r;
	const bool outer = join.join_type == JoinType::LEFT || join.join_type == JoinType::RIGHT;
	const int kept_side = join.join_type == JoinType::RIGHT ? 1 : 0;
	if ((join.join_type != JoinType::INNER && !(outer && null_sums)) || !AllComparisons(join) ||
	    !join.duplicate_eliminated_columns.empty() || join.children.size() != 2 || join.conditions.empty()) {
		return Declined(__LINE__);
	}
	if ((outer && dist) || (above && join.join_type != JoinType::INNER)) {
		return Declined(__LINE__);
	}
	Input gl, gr;
	for (idx_t s = 0; s < 2; s++) {
		if (!ScanBelow(*join.children[s], s == 0 ? scan_l : scan_r, opaque, true, true)) {
			return Declined(__LINE__);
		}
	}
	if (opaque && !null_sums && scan_l.eager && scan_r.eager && agg.expressions.size() == 1) {
		auto &a0 = agg.expressions[0]->Cast<BoundAggregateExpression>();
		if (!EagerCount(a0, projs, scan_l, scan_r).ok) {
			for (idx_t s = 0; s < 2; s++) {
				ScanSide whole;
				whole.whole = true;
				whole.bottom = join.children[s].get();
				const EagerAgg t = s == 0 ? EagerCount(a0, projs, whole, scan_r) : EagerCount(a0, projs, scan_l, whole);
				if (t.ok) {
					(s == 0 ? scan_l : scan_r) = whole;
					break;
				}
			}
		}
	}
	if ((scan_l.eager != nullptr) != (scan_r.eager != nullptr) && !scan_l.whole && !scan_r.whole) {
		if (!opaque) {
			return Declined(__LINE__);
		}
		for (idx_t s = 0; s < 2; s++) {
			ScanSide &ss = s == 0 ? scan_l : scan_r;
			if (ss.eager) {
				ss = ScanSide();
				ScanBelow(*join.children[s], ss, true, false);
			}
		}
	}
	bool any_opaque = false;
	for (idx_t s = 0; s < 2; s++) {
		ScanSide &ss = s == 0 ? scan_l : scan_r;
		Input &in = s == 0 ? gl : gr;
		if (ss.get) {
			in.get = ss.get;
		} else {
			in.op = ss.bottom;
			in.binds = ss.bottom->GetColumnBindings();
			in.whole = ss.whole;
			any_opaque = true;
		}
	}
	if (opaque && !any_opaque) {
		return Declined(__LINE__);
	}
	for (idx_t c = 0; above && c < above->expressions.size(); c++) {
		bool taken = false;
		for (idx_t s = 0; s < 2 && !taken; s++) {
			ScanSide &ss = s == 0 ? scan_l : scan_r;
			if (!ss.get) {
				continue;
			}
			vector<Layer> layers(projs.begin() + above_at, projs.end());
			layers.insert(layers.end(), ss.layers.begin(), ss.layers.end());
			auto p = OnScan(*above->expressions[c], layers, 0, *ss.get);
			if (p && !MayThrow(context, *p, s == 0 ? gl : gr)) {
				ss.pushed.push_back(shared_ptr<Expression>(p.release()));
				taken = true;
			}
		}
		if (!taken) {
			return Declined(__LINE__);
		}
	}
	TesseraPlanInfo info;
	info.cross = true;
	info.two = two;
	info.count_first = main_agg == 1;
	struct GroupRef {
		int side;
		idx_t base;
		ColumnBinding b;
		LogicalType type;
		shared_ptr<Expression> expr;
		bool text = false;
	};
	vector<GroupRef> groups;
	vector<Value> pad_values;
	(kept_side == 0 ? scan_r : scan_l).padded = outer;
	for (idx_t g = 0; g < agg.groups.size(); g++) {
		TesseraPlanInfo::TupleCol col;
		auto ge = ToScan(ThroughProjections(*agg.groups[g], projs, &col.off, &col.compress), scan_l, scan_r, false,
		                 &col.off);
		GroupRef ref;
		if (!ge || !SideOf(*ge, gl, gr, ref.side, ref.base, ref.b)) {
			col = TesseraPlanInfo::TupleCol();
			ref.expr = ComputedGroup(context, *agg.groups[g], projs, scan_l, scan_r, gl, gr, ref.side);
			if (!ref.expr) {
				return Declined(__LINE__);
			}
			ref.base = DConstants::INVALID_INDEX;
			col.nullable = true;
			ge = ref.expr.get();
		}
		ref.type = ge->GetReturnType();
		col.str = IsStringKey(ref.type);
		if (IsTextKey(ref.type) && col.off == 0 && !col.compress && agg.groups[g]->GetReturnType() == ref.type) {
			col.str = true;
			col.compress = shared_ptr<Expression>(
			    BoundCastExpression::AddCastToType(context, make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0),
			                                       ref.type)
			        .release());
			ref.text = true;
		} else if (col.str ? col.off != 0 || (!col.compress && agg.groups[g]->GetReturnType() != ref.type)
		                   : !IsOrderedKey(ref.type) || !IsOrderedKey(agg.groups[g]->GetReturnType()) || col.compress) {
			return Declined(__LINE__);
		}
		const int sx = outer ? kept_side : groups.empty() ? ref.side : groups[0].side;
		Value pad(ref.type);
		if (outer && ref.side != kept_side && ref.expr) {
			if (!OnNulls(context, *ref.expr, pad) ||
			    (!pad.IsNull() && (ref.text || !(IsIntegerKey(ref.type) || ref.type.id() == LogicalTypeId::VARCHAR)))) {
				return Declined(__LINE__);
			}
		}
		pad_values.push_back(pad);
		auto &cols = ref.side == sx ? info.xcols : info.ycols;
		info.out_groups.emplace_back(ref.side == sx ? 0 : 1, cols.size());
		cols.push_back(std::move(col));
		groups.push_back(std::move(ref));
	}
	const int sx = outer ? kept_side : groups.empty() ? 0 : groups[0].side;
	const idx_t hidden = (info.xcols.empty() ? 1 : 0) + (info.ycols.empty() ? 1 : 0);
	if (hidden > 0 && (scan_l.eager || scan_r.eager)) {
		return Declined(__LINE__);
	}
	for (int on_x = 1; on_x >= 0; on_x--) {
		auto &cols = on_x ? info.xcols : info.ycols;
		if (!cols.empty()) {
			continue;
		}
		GroupRef ref;
		ref.side = on_x ? sx : 1 - sx;
		ref.base = DConstants::INVALID_INDEX;
		ref.type = LogicalType::BIGINT;
		ref.expr = shared_ptr<Expression>(make_uniq<BoundConstantExpression>(Value::BIGINT(0)).release());
		pad_values.push_back(Value::BIGINT(0));
		info.out_groups.emplace_back(on_x ? 0 : 1, 0);
		cols.emplace_back();
		groups.push_back(std::move(ref));
	}
	if (agg.groups.empty()) {
		for (auto &e : agg.expressions) {
			auto &ae = e->Cast<BoundAggregateExpression>();
			const bool count = ae.Function().GetName() == "count_star" || ae.Function().GetName() == "count";
			if (count && ae.GetReturnType().id() != LogicalTypeId::BIGINT) {
				return Declined(__LINE__);
			}
			info.scalar_zero.push_back(count);
		}
	}
	if (outer) {
		info.outer_y.assign(info.ycols.size(), Value());
		for (idx_t g = 0; g < groups.size(); g++) {
			if (info.out_groups[g].first == 1) {
				info.outer_y[info.out_groups[g].second] = pad_values[g];
			}
		}
	}
	Input &gx = sx == 0 ? gl : gr, &gy = sx == 0 ? gr : gl;
	auto group_of = [&](int side, const ColumnBinding &b, idx_t &which, idx_t &idx) {
		for (idx_t g = 0; g < groups.size(); g++) {
			if (groups[g].side == side && !groups[g].expr && groups[g].b == b) {
				which = info.out_groups[g].first;
				idx = info.out_groups[g].second;
				return true;
			}
		}
		return Declined(__LINE__);
	};
	vector<ColumnBinding> kx, ky;
	vector<LogicalType> kxt, kyt;
	vector<shared_ptr<Expression>> kxe, kye;
	vector<std::array<ColumnBinding, 2>> row_b;
	vector<std::array<LogicalType, 2>> row_t;
	vector<std::array<shared_ptr<Expression>, 2>> row_e;
	vector<bool> row_distinct;
	for (auto &cond : join.conditions) {
		const bool eq = cond.GetComparisonType() == ExpressionType::COMPARE_EQUAL;
		const auto side_expr = [&](Expression &e) {
			auto *c = ToScan(eq ? &e : WithoutIntegerWidening(&e), scan_l, scan_r, true);
			return eq || !c ? c : WithoutIntegerWidening(c);
		};
		auto le = side_expr(cond.GetLHS()), re = side_expr(cond.GetRHS());
		int sl, sr;
		idx_t cl, cr;
		ColumnBinding bl, br;
		shared_ptr<Expression> el, er;
		const vector<Layer> none;
		if ((!le || !SideOf(*le, gl, gr, sl, cl, bl)) &&
		    !((eq || null_sums) && (el = ComputedGroup(context, cond.GetLHS(), none, scan_l, scan_r, gl, gr, sl)))) {
			return Declined(__LINE__);
		}
		if ((!re || !SideOf(*re, gl, gr, sr, cr, br)) &&
		    !((eq || null_sums) && (er = ComputedGroup(context, cond.GetRHS(), none, scan_l, scan_r, gl, gr, sr)))) {
			return Declined(__LINE__);
		}
		if (sl == sr || sl < 0 || sr < 0) {
			return Declined(__LINE__);
		}
		const bool left_x = sl == sx;
		const ColumnBinding bx = left_x ? bl : br, by = left_x ? br : bl;
		const LogicalType tx = (left_x ? (el ? el.get() : le) : (er ? er.get() : re))->GetReturnType();
		const LogicalType ty = (left_x ? (er ? er.get() : re) : (el ? el.get() : le))->GetReturnType();
		const bool same_class = (IsIntegerKey(tx) && IsIntegerKey(ty)) || (IsStringKey(tx) && IsStringKey(ty)) ||
		                        (IsTemporalKey(tx) && tx == ty) || (IsTextKey(tx) && tx == ty);
		const auto ct = cond.GetComparisonType();
		if (ct == ExpressionType::COMPARE_EQUAL) {
			if (!same_class) {
				return Declined(__LINE__);
			}
			kx.push_back(bx);
			ky.push_back(by);
			kxt.push_back(tx);
			kyt.push_back(ty);
			kxe.push_back(left_x ? el : er);
			kye.push_back(left_x ? er : el);
			info.k_strs.push_back(IsStringKey(tx) || IsTextKey(tx));
			continue;
		}
		ExpressionType op = left_x ? ct : FlipComparisonExpression(ct);
		idx_t wx, ix, wy, iy;
		const bool of_groups = !outer && same_class && group_of(sx, bx, wx, ix) && group_of(1 - sx, by, wy, iy) &&
		                       wx == 0 && wy == 1;
		if (!of_groups) {
			const bool distinct = op == ExpressionType::COMPARE_DISTINCT_FROM;
			const int rop = op == ExpressionType::COMPARE_LESSTHAN                ? 1
			                : op == ExpressionType::COMPARE_LESSTHANOREQUALTO     ? 2
			                : op == ExpressionType::COMPARE_GREATERTHAN           ? 3
			                : op == ExpressionType::COMPARE_GREATERTHANOREQUALTO  ? 4
			                : op == ExpressionType::COMPARE_NOTEQUAL || distinct ? 5
			                                                                      : 0;
			const bool fl = (tx.id() == LogicalTypeId::DOUBLE || tx.id() == LogicalTypeId::FLOAT) && tx == ty;
			const auto narrow = [](const LogicalType &t) {
				return IsIntegerKey(t) && GetTypeIdSize(t.InternalType()) <= 4;
			};
			if (!null_sums || rop == 0 || info.row_ops.size() == 4 ||
			    !((IsIntegerKey(tx) && IsIntegerKey(ty)) || (IsTemporalKey(tx) && tx == ty) || fl) ||
			    (distinct && !(narrow(tx) && narrow(ty)))) {
				return Declined(__LINE__);
			}
			info.row_ops.push_back(rop);
			info.row_doubles.push_back(fl);
			row_b.push_back({bx, by});
			row_t.push_back({tx, ty});
			row_e.push_back({left_x ? el : er, left_x ? er : el});
			row_distinct.push_back(distinct);
			continue;
		}
		if (op != ExpressionType::COMPARE_LESSTHAN && op != ExpressionType::COMPARE_LESSTHANOREQUALTO &&
		    op != ExpressionType::COMPARE_GREATERTHAN && op != ExpressionType::COMPARE_GREATERTHANOREQUALTO &&
		    op != ExpressionType::COMPARE_NOTEQUAL && op != ExpressionType::COMPARE_DISTINCT_FROM) {
			return Declined(__LINE__);
		}
		if (IsTextKey(tx) && op != ExpressionType::COMPARE_NOTEQUAL && op != ExpressionType::COMPARE_DISTINCT_FROM) {
			return Declined(__LINE__);
		}
		info.filters.push_back({ix, iy, op});
	}
	if (kx.empty()) {
		return Declined(__LINE__);
	}
	info.nk = kx.size();
	info.k_str = info.k_strs[0];
	EagerAgg ea_count;
	if (two && !many && agg.expressions.size() >= 2 && (scan_l.eager || scan_r.eager)) {
		const EagerAgg e0 = EagerCount(agg.expressions[0]->Cast<BoundAggregateExpression>(), projs, scan_l, scan_r, true);
		const EagerAgg e1 = EagerCount(agg.expressions[1]->Cast<BoundAggregateExpression>(), projs, scan_l, scan_r, true);
		if (!e0.ok || !e1.ok || e0.sum == e1.sum || e0.minmax || e1.minmax || (e0.sum ? e1 : e0).def) {
			return Declined(__LINE__);
		}
		main_agg = e0.sum ? 0 : 1;
		ea_count = e0.sum ? e1 : e0;
		info.count_first = main_agg == 1;
	}
	auto &ae = agg.expressions[main_agg]->Cast<BoundAggregateExpression>();
	const bool ae_distinct = !null_sums && (ae.IsDistinct() || IsDistinctMarker(ae));
	if ((ae.GetFilter() && !null_sums) || ae.GetOrderBys() ||
	    (ae_distinct && ((ae.IsDistinct() && ae.Function().GetName() != "count") || ae.GetChildren().size() != 1 ||
	                     info.nk != 1))) {
		return Declined(__LINE__);
	}
	if (ae_distinct) {
		int64_t off = 0;
		shared_ptr<Expression> str_compress;
		auto dk = ToScan(ThroughProjections(*ae.GetChildren()[0], projs, &off, &str_compress), scan_l, scan_r, true);
		int s;
		idx_t c;
		ColumnBinding b;
		if (!dk || !SideOf(*dk, gl, gr, s, c, b) || kxe[0] || kye[0] || !(b == kx[0] || b == ky[0])) {
			return Declined(__LINE__);
		}
		info.distinct_keys = true;
	}
	const bool eager = scan_l.eager || scan_r.eager;
	if (!info.row_ops.empty() && (eager || dist)) {
		return Declined(__LINE__);
	}
	const EagerAgg ea = eager && !many ? EagerCount(ae, projs, scan_l, scan_r, true) : EagerAgg();
	if (eager && (many ? !null_sums : !ea.ok || ea.minmax != 0)) {
		return Declined(__LINE__);
	}
	if (outer && eager) {
		return Declined(__LINE__);
	}
	info.agg_type = eager ? LogicalType::BIGINT : ae.GetReturnType();
	ColumnBinding vb[2];
	LogicalType vt[2];
	bool has_w[2] = {false, false};
	shared_ptr<Expression> vcast[2];
	bool vcomp[2] = {false, false};
	vector<Layer> below;
	Expression *arg = ae.GetChildren().size() == 1 ? Defined(*ae.GetChildren()[0], projs, below) : nullptr;
	auto weight = [&](Expression &e, vector<Layer> &layers) -> bool {
		int64_t voff = 0;
		auto ve = ToScan(ThroughProjections(WithoutDecimalWidening(e), layers, &voff), scan_l, scan_r, false, &voff);
		int s;
		idx_t c;
		ColumnBinding b;
		shared_ptr<Expression> cast;
		bool computed = false;
		if (voff != 0 || !ve || !SideOf(*ve, gl, gr, s, c, b)) {
			cast = CastWeight(e, layers, scan_l, scan_r, gl, gr, s, b);
			if (!cast) {
				cast = ComputedGroup(context, e, layers, scan_l, scan_r, gl, gr, s);
				if (!cast || (outer && s != kept_side) || !NeverNull(context, *cast, s == 0 ? gl : gr)) {
					return Declined(__LINE__);
				}
				computed = true;
			}
		}
		const idx_t side = s == sx ? 0 : 1;
		if (has_w[side]) {
			return Declined(__LINE__);
		}
		has_w[side] = true;
		vb[side] = b;
		vcast[side] = cast;
		vcomp[side] = computed;
		vt[side] = cast ? cast->GetReturnType() : ve->GetReturnType();
		return IsExactWeight(vt[side]) || vt[side].id() == LogicalTypeId::DOUBLE || vt[side].id() == LogicalTypeId::FLOAT;
	};
	if (many) {
		info.has_value = false;
		info.eager = eager;
		info.agg_type = LogicalType::BIGINT;
	} else if (eager && ea.whole >= 0) {
		const idx_t ws = ea.whole == sx ? 0 : 1;
		has_w[ws] = true;
		vb[ws] = ea.mult;
		vt[ws] = ea.mult_type;
		if (ea.sum) {
			int s;
			idx_t c;
			ColumnBinding b;
			if (!SideOf(*ea.arg, gl, gr, s, c, b) || s == ea.whole) {
				return Declined(__LINE__);
			}
			has_w[1 - ws] = true;
			vb[1 - ws] = b;
			vt[1 - ws] = ea.arg->GetReturnType();
			if (!IsIntegerKey(vt[1 - ws]) && vt[1 - ws].id() != LogicalTypeId::DOUBLE) {
				return Declined(__LINE__);
			}
			info.prod_type = info.agg_type = IsIntegerKey(vt[1 - ws]) ? LogicalType::HUGEINT : LogicalType::DOUBLE;
		} else {
			int s;
			idx_t c;
			ColumnBinding b;
			if (ea.arg && (!SideOf(*ea.arg, gl, gr, s, c, b) || !NoNulls(context, s == 0 ? gl : gr, c))) {
				return Declined(__LINE__);
			}
			info.prod_type = LogicalType::BIGINT;
			info.agg_type = LogicalType::HUGEINT;
		}
		info.has_value = true;
		info.eager = true;
	} else if (eager && ea.sum) {
		int s;
		idx_t c;
		ColumnBinding b;
		shared_ptr<Expression> comp;
		if (!ea.arg) {
			comp = ComputedGroup(context, *ea.def, ea.below, scan_l, scan_r, gl, gr, s);
			if (!comp || (outer && s != kept_side) || !NeverNull(context, *comp, s == 0 ? gl : gr)) {
				return Declined(__LINE__);
			}
		} else if (!SideOf(*ea.arg, gl, gr, s, c, b)) {
			return Declined(__LINE__);
		}
		const idx_t side = s == sx ? 0 : 1;
		has_w[side] = true;
		vb[side] = b;
		vcast[side] = comp;
		vcomp[side] = comp != nullptr;
		vt[side] = comp ? comp->GetReturnType() : ea.arg->GetReturnType();
		if (!IsExactWeight(vt[side]) && vt[side].id() != LogicalTypeId::DOUBLE && vt[side].id() != LogicalTypeId::FLOAT) {
			return Declined(__LINE__);
		}
		info.has_value = true;
		info.eager = true;
		info.prod_type = vt[side];
		info.agg_type = IsIntegerKey(vt[side])      ? LogicalType::HUGEINT
		                : IsDecimalWeight(vt[side]) ? LogicalType::DECIMAL(38, DecimalType::GetScale(vt[side]))
		                                            : LogicalType::DOUBLE;
	} else if (eager && ea.def) {
		int s;
		auto comp = ComputedGroup(context, *ea.def, ea.below, scan_l, scan_r, gl, gr, s);
		if (!comp || (outer && s != kept_side) || !NeverNull(context, *comp, s == 0 ? gl : gr)) {
			return Declined(__LINE__);
		}
		info.has_value = false;
		info.eager = true;
	} else if (eager && ea.arg) {
		int s;
		idx_t c;
		ColumnBinding b;
		if (!SideOf(*ea.arg, gl, gr, s, c, b) || !NoNulls(context, s == 0 ? gl : gr, c)) {
			return Declined(__LINE__);
		}
		info.has_value = false;
		info.eager = true;
	} else if (eager || info.distinct_keys || (ae.Function().GetName() == "count_star" && ae.GetChildren().empty())) {
		info.has_value = false;
		info.eager = eager;
	} else if ((ae.Function().GetName() == "sum" || ae.Function().GetName() == "avg") && arg &&
	           arg->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	           arg->Cast<BoundFunctionExpression>().Function().GetName() == "*") {
		auto &mul = arg->Cast<BoundFunctionExpression>();
		if (mul.GetChildren().size() == 2 && weight(*mul.GetChildren()[0], below) && weight(*mul.GetChildren()[1], below)) {
			info.prod_type = mul.GetReturnType();
		} else {
			for (idx_t s = 0; s < 2; s++) {
				has_w[s] = vcomp[s] = false;
				vcast[s] = nullptr;
			}
			if (!weight(*ae.GetChildren()[0], projs)) {
				return Declined(__LINE__);
			}
			info.prod_type = vt[has_w[0] ? 0 : 1];
		}
		info.has_value = true;
	} else if ((ae.Function().GetName() == "sum" || ae.Function().GetName() == "avg") && ae.GetChildren().size() == 1) {
		if (!weight(*ae.GetChildren()[0], projs)) {
			return Declined(__LINE__);
		}
		info.has_value = true;
		info.prod_type = vt[has_w[0] ? 0 : 1];
	} else {
		return Declined(__LINE__);
	}
	if (info.has_value) {
		const idx_t one = has_w[0] ? (has_w[1] ? 2 : 1) : 0;
		if (one < 2) {
			vt[one] = IsDecimalWeight(vt[1 - one]) ? LogicalType::BIGINT : vt[1 - one];
		}
		info.v_int = IsExactWeight(vt[0]) && IsExactWeight(vt[1]);
	}
	auto at = info.agg_type.InternalType();
	if (at != PhysicalType::INT64 && at != PhysicalType::INT128 && at != PhysicalType::DOUBLE) {
		return Declined(__LINE__);
	}
	if (eager && ea.avg) {
		const auto ai = ea.avg_input.InternalType();
		if (agg.expressions.size() != 1 ||
		    (info.v_int ? ai != PhysicalType::INT16 && ai != PhysicalType::INT32 && ai != PhysicalType::INT64 &&
		                      ai != PhysicalType::INT128
		                : ai != PhysicalType::DOUBLE)) {
			return Declined(__LINE__);
		}
		info.two = true;
		info.aggs = {2};
		info.avg_input = ea.avg_input;
		info.agg2_type = info.agg_type;
		info.agg_type = LogicalType::BIGINT;
		info.count_first = false;
	} else if (many) {
		for (idx_t i = 0; i < agg.expressions.size(); i++) {
			auto &e = agg.expressions[i]->Cast<BoundAggregateExpression>();
			const bool e_dist = e.IsDistinct() || IsDistinctMarker(e) || IsSumDistinctMarker(e);
			const bool sum_dist = (e.IsDistinct() && e.Function().GetName() == "sum") || IsSumDistinctMarker(e);
			if ((e.GetFilter() && (!null_sums || eager)) || e.GetOrderBys() ||
			    (e_dist && (!null_sums || eager || (e.IsDistinct() && e.Function().GetName() != "count" && !sum_dist) ||
			                e.GetChildren().size() != 1))) {
				return Declined(__LINE__);
			}
			EagerAgg eg;
			if (eager) {
				eg = EagerCount(e, projs, scan_l, scan_r, true, true);
				if (!eg.ok || eg.avg || eg.whole >= 0) {
					return Declined(__LINE__);
				}
				if (!eg.arg && !eg.def && !eg.stat) {
					info.aggs.push_back(0);
					continue;
				}
			}
			const string fname = !eager   ? e.Function().GetName().GetIdentifierName()
			                     : eg.stat ? eg.stat_agg->Function().GetName().GetIdentifierName()
			                               : string(eg.minmax == 1 ? "min" : eg.minmax == 2 ? "max" : eg.sum ? "sum" : "count");
			const bool star_filter = fname == "count_star" && e.GetChildren().empty() && e.GetFilter();
			if (fname == "count_star" && e.GetChildren().empty() && !star_filter) {
				info.aggs.push_back(0);
				continue;
			}
			const bool is_avg = fname == "avg";
			const bool is_count = null_sums && (fname == "count" || star_filter) && !e_dist;
			const bool is_min = null_sums && fname == "min";
			const bool is_max = null_sums && fname == "max";
			const uint8_t stat = !null_sums || (eager && !eg.stat) || e_dist || e.GetFilter()   ? 0
			                     : fname == "var_pop"                                           ? 1
			                     : fname == "var_samp" || fname == "variance"                   ? 2
			                     : fname == "stddev_pop"                                        ? 3
			                     : fname == "stddev_samp" || fname == "stddev"                  ? 4
			                     : fname == "covar_pop"                                         ? 5
			                     : fname == "covar_samp"                                        ? 6
			                     : fname == "corr"                                              ? 7
			                                                                                    : 0;
			if ((fname != "sum" && !(null_sums && is_avg) && !is_count && !is_min && !is_max && !e_dist && !stat) ||
			    (!eager && !star_filter && e.GetChildren().size() != (stat >= 5 ? 2u : 1u))) {
				return Declined(__LINE__);
			}
			TesseraSum ts;
			ManySum ms;
			bool sum_has_null = false;
			bool filter_one = false;
			if (e_dist && !sum_dist) {
				ts.kind = TesseraSum::COUNT;
				ts.sum_type = LogicalType::BIGINT;
			} else if (is_count) {
				ts.kind = TesseraSum::COUNT;
				ts.ones = true;
				ts.sum_type = LogicalType::BIGINT;
			} else if (is_avg) {
				const LogicalType at = e.GetChildren()[0]->GetReturnType();
				if (IsIntegerKey(at)) {
					ts.sum_type = LogicalType::HUGEINT;
				} else if (at.id() == LogicalTypeId::DOUBLE) {
					ts.sum_type = LogicalType::DOUBLE;
				} else if (!eager && IsDecimalWeight(at)) {
					ts.sum_type = LogicalType::DECIMAL(38, DecimalType::GetScale(at));
				} else {
					return Declined(__LINE__);
				}
				ts.kind = TesseraSum::AVG;
				ts.avg_input = at;
			} else if (stat) {
				ts.kind = TesseraSum::STAT;
				ts.stat = stat;
				ts.sum_type = LogicalType::HUGEINT;
			} else if (eager) {
				const LogicalType at = eg.arg ? eg.arg->GetReturnType() : eg.def->GetReturnType();
				ts.sum_type = eg.sum && IsIntegerKey(at)     ? LogicalType::HUGEINT
				              : eg.sum && IsDecimalWeight(at) ? LogicalType::DECIMAL(38, DecimalType::GetScale(at))
				                                              : at;
			} else {
				ts.sum_type = e.GetReturnType();
			}
			const auto rt = ts.sum_type.InternalType();
			ts.v_int = rt == PhysicalType::INT64 || rt == PhysicalType::INT128;
			if (sum_dist && !ts.v_int) {
				return Declined(__LINE__);
			}
			if (is_min || is_max) {
				const auto id = ts.sum_type.id();
				ts.kind = is_min ? TesseraSum::MIN : TesseraSum::MAX;
				ts.v_int = id == LogicalTypeId::TINYINT || id == LogicalTypeId::SMALLINT || id == LogicalTypeId::INTEGER ||
				           id == LogicalTypeId::BIGINT || IsTemporalKey(ts.sum_type) || IsStringKey(ts.sum_type) ||
				           IsDecimalWeight(ts.sum_type);
				has_minmax = true;
			}
			ts.text = (is_min || is_max) && IsStringKey(ts.sum_type);
			const bool temporal = (is_min || is_max) && (IsTemporalKey(ts.sum_type) || ts.text || IsDecimalWeight(ts.sum_type));
			if (!ts.v_int && ts.sum_type.id() != LogicalTypeId::DOUBLE) {
				return Declined(__LINE__);
			}
			auto is_mul = [&](Expression &x, vector<Layer> &layers, vector<Layer> &under) -> BoundFunctionExpression * {
				Expression *d = Defined(x, layers, under);
				if (d->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
				    d->Cast<BoundFunctionExpression>().Function().GetName() != "*" ||
				    d->Cast<BoundFunctionExpression>().GetChildren().size() != 2) {
					return nullptr;
				}
				return &d->Cast<BoundFunctionExpression>();
			};
			auto factor = [&](Expression &x, vector<Layer> &layers) -> int {
				int64_t voff = 0;
				auto ve = ToScan(ThroughProjections(WithoutDecimalWidening(x), layers, &voff), scan_l, scan_r, false, &voff);
				int side_of;
				idx_t c;
				ColumnBinding b;
				shared_ptr<Expression> cast;
				bool computed = false;
				if (voff != 0 || !ve || !SideOf(*ve, gl, gr, side_of, c, b)) {
					cast = CastWeight(x, layers, scan_l, scan_r, gl, gr, side_of, b);
					if (!cast) {
						cast = ComputedGroup(context, x, layers, scan_l, scan_r, gl, gr, side_of);
						if (!cast) {
							return -1;
						}
						computed = true;
					}
				}
				const LogicalType t = cast ? cast->GetReturnType() : ve->GetReturnType();
				if ((outer && side_of != kept_side) ||
				    (computed ? !NeverNull(context, *cast, side_of == 0 ? gl : gr)
				              : !NoNulls(context, side_of == 0 ? gl : gr, InputColumn(side_of == 0 ? gl : gr, b)))) {
					if (!null_sums) {
						return -1;
					}
					sum_has_null = true;
				}
				const bool fl = t.id() == LogicalTypeId::DOUBLE || t.id() == LogicalTypeId::FLOAT;
				const bool dist_raw = e_dist && !sum_dist && (IsTemporalKey(t) || IsStringKey(t) || IsDecimalWeight(t) || fl);
				const bool dec_factor = (ts.kind == TesseraSum::SUM || ts.kind == TesseraSum::AVG) &&
				                        ts.sum_type.id() == LogicalTypeId::DECIMAL && IsDecimalWeight(t);
				if (!dist_raw &&
				    (temporal ? (cast && !computed) || t != ts.sum_type
				              : !ts.ones && (ts.v_int ? !IsIntegerKey(t) && !dec_factor
				                                      : !(t.id() == LogicalTypeId::DOUBLE || t.id() == LogicalTypeId::FLOAT ||
				                                          IsIntegerKey(t))))) {
					return -1;
				}
				const int slot = side_of == sx ? 0 : 1;
				ms.factors[slot].push_back({b, cast, t});
				return slot;
			};
			std::function<int(Expression &, vector<Layer> &)> chain = [&](Expression &x, vector<Layer> &layers) -> int {
				vector<Layer> under;
				auto *mul = is_mul(x, layers, under);
				if (!mul) {
					return factor(x, layers);
				}
				auto *l = mul->GetChildren()[0].get(), *r = mul->GetChildren()[1].get();
				vector<Layer> u1, u2;
				if (is_mul(*r, under, u1)) {
					std::swap(l, r);
				}
				if (is_mul(*r, under, u2)) {
					return -1;
				}
				const int a = chain(*l, under), b = a < 0 ? -1 : factor(*r, under);
				return a == b ? a : -1;
			};
			std::function<bool(Expression &, vector<Layer> &)> collect = [&](Expression &x, vector<Layer> &layers) -> bool {
				if (chain(x, layers) >= 0) {
					if (!ts.v_int || ts.ones || (ms.factors[0].size() <= 1 && ms.factors[1].size() <= 1)) {
						return true;
					}
					ms.factors[0].clear();
					ms.factors[1].clear();
					return factor(x, layers) >= 0;
				}
				ms.factors[0].clear();
				ms.factors[1].clear();
				vector<Layer> under;
				auto *mul = is_mul(x, layers, under);
				if (!mul) {
					return Declined(__LINE__);
				}
				const int a = chain(*mul->GetChildren()[0], under), b = a < 0 ? -1 : chain(*mul->GetChildren()[1], under);
				if (a >= 0 && b >= 0 && a != b) {
					return true;
				}
				ms.factors[0].clear();
				ms.factors[1].clear();
				return factor(x, layers) >= 0;
			};
			if (stat) {
				const auto &args = eager ? eg.stat_agg->GetChildren() : e.GetChildren();
				int slot[2] = {-1, -1};
				for (idx_t a = 0; a < args.size(); a++) {
					vector<Layer> top;
					Expression *d = Defined(*args[a], eager ? eg.below : projs, top);
					if (!eager && top.empty() && d->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
						const auto &cb = d->Cast<BoundColumnRefExpression>().Binding();
						for (auto *s : {&scan_l, &scan_r}) {
							if (!s->layers.empty() && cb.table_index == s->layers[0].index) {
								vector<Layer> below;
								d = Defined(*d, s->layers, below);
								top = std::move(below);
								break;
							}
						}
					}
					if (!BoundCastExpression::IsCast(*d) || d->GetReturnType().id() != LogicalTypeId::DOUBLE ||
					    BoundCastExpression::IsTryCast(d->Cast<BoundFunctionExpression>())) {
						return Declined(__LINE__);
					}
					auto &in = const_cast<Expression &>(BoundCastExpression::Child(d->Cast<BoundFunctionExpression>()));
					const auto it = in.GetReturnType().id();
					if (it != LogicalTypeId::TINYINT && it != LogicalTypeId::SMALLINT && it != LogicalTypeId::INTEGER &&
					    it != LogicalTypeId::UTINYINT && it != LogicalTypeId::USMALLINT) {
						return Declined(__LINE__);
					}
					slot[a] = factor(in, top);
					if (slot[a] < 0) {
						return Declined(__LINE__);
					}
				}
				if (stat >= 5 && slot[0] == slot[1]) {
					return Declined(__LINE__);
				}
				const SumFactor fx = ms.factors[slot[0]][0];
				const SumFactor fy = stat >= 5 ? ms.factors[slot[1]][0] : SumFactor();
				ts.prod_type = LogicalType::BIGINT;
				ts.factors[0] = ms.factors[0].size();
				ts.factors[1] = ms.factors[1].size();
				info.sum_nulls = info.sum_nulls || sum_has_null;
				const idx_t main = info.sums.size();
				info.aggs.push_back((uint8_t)(3 + main));
				info.sums.push_back(std::move(ts));
				many_sums.push_back(std::move(ms));
				auto part = [&](int sl, const SumFactor &f, bool square) {
					TesseraSum h;
					h.kind = TesseraSum::HIDDEN;
					h.v_int = true;
					h.sum_type = LogicalType::HUGEINT;
					h.prod_type = LogicalType::BIGINT;
					h.square = square;
					h.null_or = (int64_t)main;
					h.factors[sl] = 1;
					ManySum hm;
					hm.factors[sl].push_back(f);
					info.sums.push_back(std::move(h));
					many_sums.push_back(std::move(hm));
					return info.sums.size() - 1;
				};
				if (stat <= 4) {
					info.sums[main].st[0] = main;
					info.sums[main].st[1] = part(slot[0], fx, true);
				} else {
					info.sums[main].st[0] = part(slot[0], fx, false);
					info.sums[main].st[1] = part(slot[0], fx, true);
					info.sums[main].st[2] = part(slot[1], fy, false);
					info.sums[main].st[3] = part(slot[1], fy, true);
				}
				TesseraSum h;
				h.kind = TesseraSum::HIDDEN;
				h.v_int = true;
				h.sum_type = h.prod_type = LogicalType::BIGINT;
				h.null_like = (int64_t)main;
				info.sums[main].div = info.sums.size();
				info.sums.push_back(std::move(h));
				many_sums.push_back(ManySum());
				has_stat = true;
				continue;
			}
			if (eager) {
				int side_of;
				idx_t c;
				ColumnBinding b;
				shared_ptr<Expression> comp;
				if (!eg.arg) {
					comp = ComputedGroup(context, *eg.def, eg.below, scan_l, scan_r, gl, gr, side_of);
					if (!comp || (outer && side_of != kept_side)) {
						return Declined(__LINE__);
					}
				} else if (!SideOf(*eg.arg, gl, gr, side_of, c, b)) {
					return Declined(__LINE__);
				}
				const LogicalType t = comp ? comp->GetReturnType() : eg.arg->GetReturnType();
				const bool dec = ts.kind == TesseraSum::SUM && ts.sum_type.id() == LogicalTypeId::DECIMAL && IsDecimalWeight(t) &&
				                 DecimalType::GetScale(t) == DecimalType::GetScale(ts.sum_type);
				if (!ts.ones && !(temporal && t == ts.sum_type) &&
				    (ts.v_int ? !IsIntegerKey(t) && !dec : t.id() != LogicalTypeId::DOUBLE)) {
					return Declined(__LINE__);
				}
				sum_has_null = comp ? !NeverNull(context, *comp, side_of == 0 ? gl : gr)
				                    : !NoNulls(context, side_of == 0 ? gl : gr, InputColumn(side_of == 0 ? gl : gr, b));
				ts.prod_type = ts.ones ? LogicalType::BIGINT : t;
				ms.factors[side_of == sx ? 0 : 1].push_back({b, comp, t});
			} else {
				vector<Layer> top;
				Expression *def = star_filter ? nullptr : Defined(*e.GetChildren()[0], projs, top);
				ts.prod_type = ts.ones ? LogicalType::BIGINT : def->GetReturnType();
				BoundFunctionExpression *addsub = nullptr;
				if (null_sums && !ts.ones && !e_dist && def->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
					auto &df = def->Cast<BoundFunctionExpression>();
					const auto &dn = df.Function().GetName();
					if ((dn == "+" || dn == "-") && df.GetChildren().size() == 2) {
						addsub = &df;
					}
				}
				if (addsub && temporal) {
					return Declined(__LINE__);
				}
				if (addsub) {
					auto term = [&](Expression &x) {
						return factor(ts.v_int ? *WithoutIntegerWidening(&x) : x, top);
					};
					const int a = term(*addsub->GetChildren()[0]), b = a < 0 ? -1 : term(*addsub->GetChildren()[1]);
					if (a < 0 || b < 0 || a == b) {
						ms.factors[0].clear();
						ms.factors[1].clear();
						addsub = nullptr;
					} else {
						const auto double_type = [](const LogicalType &t) { return t.id() == LogicalTypeId::DOUBLE; };
						if (ts.v_int ? !IsIntegerKey(ts.prod_type)
						             : !double_type(ts.prod_type) || !double_type(ms.factors[0][0].type) ||
						                   !double_type(ms.factors[1][0].type)) {
							return Declined(__LINE__);
						}
						ts.combine = addsub->Function().GetName() == "+" ? 1 : a == 0 ? 2 : 3;
						has_combine = true;
					}
				}
				if (!addsub && !star_filter && !collect(*e.GetChildren()[0], projs)) {
					return Declined(__LINE__);
				}
				if (e.GetFilter()) {
					int fside;
					auto pf = addsub || e_dist || temporal ||
					                  (ts.v_int && !ts.ones && !ms.factors[0].empty() && !ms.factors[1].empty())
					              ? nullptr
					              : ComputedGroup(context, *e.GetFilter(), projs, scan_l, scan_r, gl, gr, fside);
					if (!pf || fside < 0) {
						return Declined(__LINE__);
					}
					auto &fv = ms.factors[fside == sx ? 0 : 1];
					filter_one = fv.empty();
					if (fv.empty()) {
						const LogicalType one_t = ts.v_int || ts.ones ? LogicalType::BIGINT : LogicalType::DOUBLE;
						auto one = make_uniq<BoundConstantExpression>(Value(1).DefaultCastAs(one_t));
						auto c = make_uniq<BoundCaseExpression>(pf->Copy(), std::move(one), make_uniq<BoundConstantExpression>(Value(one_t)));
						fv.push_back({ColumnBinding(), shared_ptr<Expression>(c.release()), one_t});
					} else {
						auto &f = fv[0];
						unique_ptr<Expression> x = f.cast ? f.cast->Copy() : make_uniq<BoundColumnRefExpression>(f.type, f.b);
						auto c = make_uniq<BoundCaseExpression>(pf->Copy(), std::move(x), make_uniq<BoundConstantExpression>(Value(f.type)));
						f.cast = shared_ptr<Expression>(c.release());
					}
					sum_has_null = true;
				}
				if (!addsub && (ms.factors[0].size() + ms.factors[1].size() == 0 ||
				                (ts.v_int && !ts.ones && (ms.factors[0].size() > 1 || ms.factors[1].size() > 1)) ||
				                (temporal && ms.factors[0].size() + ms.factors[1].size() != 1))) {
					return Declined(__LINE__);
				}
				if (!addsub && !ts.ones && (ts.kind == TesseraSum::SUM || ts.kind == TesseraSum::AVG) &&
				    ts.sum_type.id() == LogicalTypeId::DECIMAL) {
					uint8_t scale = 0;
					for (idx_t s = 0; s < 2; s++) {
						for (auto &f : ms.factors[s]) {
							scale += f.type.id() == LogicalTypeId::DECIMAL ? DecimalType::GetScale(f.type) : 0;
						}
					}
					if (scale != DecimalType::GetScale(ts.sum_type)) {
						return Declined(__LINE__);
					}
				}
				if (e_dist) {
					if (ms.factors[0].size() + ms.factors[1].size() != 1) {
						return Declined(__LINE__);
					}
					ts.distinct = ms.factors[0].empty() ? 2 : 1;
					const auto &df = ms.factors[ts.distinct - 1][0];
					ts.text = IsStringKey(df.type);
					ts.fbits = df.type.id() == LogicalTypeId::DOUBLE || df.type.id() == LogicalTypeId::FLOAT;
					if (sum_dist) {
						ts.distinct |= 4;
					}
					has_distinct = true;
				}
			}
			if (ts.ones && ms.factors[0].size() + ms.factors[1].size() - (filter_one ? 1 : 0) > 1) {
				bool exact = false;
				for (idx_t s = 0; s < 2; s++) {
					for (auto &f : ms.factors[s]) {
						exact = exact || (f.type.id() != LogicalTypeId::DOUBLE && f.type.id() != LogicalTypeId::FLOAT);
					}
				}
				bool summed = false;
				for (auto &o : agg.expressions) {
					auto &oa = o->Cast<BoundAggregateExpression>();
					const bool sum_or_avg = oa.Function().GetName() == "sum" || oa.Function().GetName() == "avg";
					summed = summed || (sum_or_avg && oa.GetChildren().size() == 1 &&
					                    oa.GetChildren()[0]->Equals(*e.GetChildren()[0]));
				}
				if (exact && !summed) {
					return Declined(__LINE__);
				}
			}
			int_sum_filtered = int_sum_filtered || (ts.v_int && !ts.ones && !ts.distinct && !info.filters.empty());
			if (is_count && !sum_has_null) {
				info.aggs.push_back(0);
				continue;
			}
			info.sum_nulls = info.sum_nulls || sum_has_null;
			ts.factors[0] = ms.factors[0].size();
			ts.factors[1] = ms.factors[1].size();
			info.aggs.push_back((uint8_t)(3 + info.sums.size()));
			info.sums.push_back(std::move(ts));
			many_sums.push_back(std::move(ms));
			if (is_avg) {
				TesseraSum h;
				h.kind = TesseraSum::HIDDEN;
				h.v_int = true;
				h.sum_type = h.prod_type = LogicalType::BIGINT;
				h.null_like = (int64_t)info.sums.size() - 1;
				info.sums.back().div = info.sums.size();
				info.sums.push_back(std::move(h));
				many_sums.push_back(ManySum());
			}
		}
		if (null_sums && !info.sum_nulls && !has_minmax && !has_combine && !has_distinct && !has_stat && !outer &&
		    info.row_ops.empty()) {
			return Declined(__LINE__);
		}
		if ((outer || !info.row_ops.empty()) && info.sums.empty()) {
			TesseraSum h;
			h.kind = TesseraSum::HIDDEN;
			h.v_int = true;
			h.ones = true;
			h.sum_type = h.prod_type = LogicalType::BIGINT;
			info.sums.push_back(std::move(h));
			many_sums.push_back(ManySum());
		}
		if (outer) {
			info.outer = true;
			vector<double> ov(info.sums.size(), 1.0);
			vector<int64_t> oiv(info.sums.size(), 1);
			bool given = false;
			for (idx_t m = 0; m < info.sums.size() && m < 64; m++) {
				auto &ts = info.sums[m];
				bool valued = ts.factors[1] > 0;
				double d = 1.0;
				int64_t iv = 1;
				for (auto &f : many_sums[m].factors[1]) {
					Value v;
					if (!valued || !f.cast) {
						valued = false;
						break;
					}
					if (!OnNulls(context, *f.cast, v)) {
						return Declined(__LINE__);
					}
					if (v.IsNull()) {
						valued = false;
						break;
					}
					if (!ts.ones && ts.v_int && f.type.id() == LogicalTypeId::DECIMAL) {
						return Declined(__LINE__);
					}
					if (!ts.ones && ts.v_int) {
						iv = v.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
					} else if (!ts.ones) {
						d *= v.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
					}
				}
				if (valued && (ts.distinct || ts.text || IsTemporalKey(ts.sum_type) || IsDecimalWeight(ts.sum_type))) {
					return Declined(__LINE__);
				}
				if (valued) {
					ov[m] = d;
					oiv[m] = ts.square ? iv * iv : iv;
					given = true;
				} else if (ts.factors[1] > 0 || (ts.null_like >= 0 && (info.outer_null >> ts.null_like & 1)) ||
				           (ts.null_or >= 0 && (info.outer_null >> ts.null_or & 1))) {
					info.outer_null |= 1ull << m;
				}
			}
			if (given) {
				info.outer_v = std::move(ov);
				info.outer_iv = std::move(oiv);
			}
		}
		if ((info.sum_nulls || outer || has_distinct) && info.sums.size() > 64) {
			return Declined(__LINE__);
		}
		info.count_first = info.aggs[0] == 0;
	} else if (info.two) {
		if (!info.has_value || info.distinct_keys) {
			return Declined(__LINE__);
		}
		idx_t ci = DConstants::INVALID_INDEX;
		for (idx_t i = 0; i < agg.expressions.size(); i++) {
			if (i != main_agg && (eager || (!agg_is(i, "sum") && !agg_is(i, "avg")))) {
				ci = i;
			}
		}
		auto &ce = agg.expressions[ci == DConstants::INVALID_INDEX ? main_agg : ci]->Cast<BoundAggregateExpression>();
		const auto &cn = ce.Function().GetName();
		if (ci == DConstants::INVALID_INDEX) {
			;
		} else if (ce.GetFilter() || ce.GetOrderBys() || (!eager && ce.GetReturnType().id() != LogicalTypeId::BIGINT)) {
			return Declined(__LINE__);
		} else if (eager) {
			int s;
			idx_t c;
			ColumnBinding b;
			if (ea_count.arg && (!SideOf(*ea_count.arg, gl, gr, s, c, b) || !NoNulls(context, s == 0 ? gl : gr, c))) {
				return Declined(__LINE__);
			}
		} else if (cn == "count_star" && ce.GetChildren().empty() && !ce.IsDistinct()) {
			;
		} else if ((cn == "count" || IsDistinctMarker(ce)) && ce.GetChildren().size() == 1) {
			int64_t off = 0;
			shared_ptr<Expression> str_compress;
			auto ve = ToScan(ThroughProjections(*ce.GetChildren()[0], projs, &off, &str_compress), scan_l, scan_r, true);
			int s;
			idx_t c;
			ColumnBinding b;
			if (!ve || !SideOf(*ve, gl, gr, s, c, b)) {
				return Declined(__LINE__);
			}
			if (ce.IsDistinct() || IsDistinctMarker(ce)) {
				if (info.nk != 1 || kxe[0] || kye[0] || !(b == kx[0] || b == ky[0])) {
					return Declined(__LINE__);
				}
				info.distinct_keys = true;
			} else if (!NoNulls(context, s == 0 ? gl : gr, c)) {
				return Declined(__LINE__);
			}
		} else {
			return Declined(__LINE__);
		}
		info.agg2_type = info.agg_type;
		if (navg) {
			if (info.distinct_keys) {
				return Declined(__LINE__);
			}
			for (idx_t i = 0; i < agg.expressions.size(); i++) {
				info.aggs.push_back(agg_is(i, "sum") ? 1 : agg_is(i, "avg") ? 2 : 0);
				if (agg_is(i, "sum")) {
					info.agg2_type = agg.expressions[i]->GetReturnType();
				} else if (agg_is(i, "avg")) {
					info.avg_input = agg.expressions[i]->Cast<BoundAggregateExpression>().GetChildren()[0]->GetReturnType();
				}
			}
			if (!nsum) {
				info.agg2_type = !info.v_int                     ? LogicalType::DOUBLE
				                 : IsDecimalWeight(info.prod_type) ? LogicalType::DECIMAL(38, DecimalType::GetScale(info.prod_type))
				                                                   : LogicalType::HUGEINT;
			}
			const auto ai = info.avg_input.InternalType();
			if (info.v_int ? ai != PhysicalType::INT16 && ai != PhysicalType::INT32 && ai != PhysicalType::INT64 &&
			                     ai != PhysicalType::INT128
			               : ai != PhysicalType::DOUBLE) {
				return Declined(__LINE__);
			}
			info.count_first = info.aggs[0] == 0;
		}
		info.agg_type = LogicalType::BIGINT;
	}
	if (dist) {
		vector<ColumnBinding> gb;
		for (auto &g : groups) {
			if (g.expr) {
				return Declined(__LINE__);
			}
			gb.push_back(g.b);
		}
		if (info.has_value || info.eager || info.distinct_keys || info.nk != 1 || groups.size() != 2 || !gl.get || !gr.get ||
		    !DistinctGroups(*dist, projs, dist_below, scan_l, scan_r, gb, {kx[0], ky[0]})) {
			return Declined(__LINE__);
		}
		info.distinct_keys = true;
	}
	bool nullable = false;
	for (idx_t g = 0; g < groups.size(); g++) {
		auto &col = (info.out_groups[g].first == 0 ? info.xcols : info.ycols)[info.out_groups[g].second];
		if (!groups[g].expr && !NoNulls(context, groups[g].side == 0 ? gl : gr, groups[g].base)) {
			col.nullable = true;
		}
		if (outer && info.out_groups[g].first == 1) {
			col.nullable = true;
		}
		nullable = nullable || col.nullable || groups[g].text;
	}
	if (int_sum_filtered && info.ManyPairOp() == 0) {
		return Declined(__LINE__);
	}
	for (idx_t s = 0; s < 2 && info.has_value; s++) {
		if (has_w[s] && !vcomp[s] && !NoNulls(context, s == 0 ? gx : gy, InputColumn(s == 0 ? gx : gy, vb[s]))) {
			return Declined(__LINE__);
		}
	}
	double expansion = -1;
	if (gx.get && gy.get && !kxe[0] && !kye[0]) {
		expansion = Expansion(context, *gx.get, BaseColumn(*gx.get, kx[0]), gy.get, BaseColumn(*gy.get, ky[0]));
	} else if (info.nk == 1 && !kxe[0] && !kye[0]) {
		double na, va, nb, vb;
		if (InputStats(context, gx, kx[0], na, va) && InputStats(context, gy, ky[0], nb, vb) && na + nb > 0) {
			expansion = na * nb / (std::max(va, vb) * (na + nb));
		}
	}
	bool measured = false;
	if ((expansion < 0 || expansion < ExpansionLimit(context, true)) && !scan_l.filter && !scan_r.filter &&
	    scan_l.pushed.empty() && scan_r.pushed.empty() &&
	    ExpansionLimit(context, true) > 0) {
		bool plain = true;
		for (idx_t c = 0; c < info.nk; c++) {
			plain = plain && !kxe[c] && !kye[c];
		}
		vector<ColumnBinding> skx, sky;
		LogicalGet *sgx = plain ? ScanOfInput(gx, kx, skx) : nullptr, *sgy = plain ? ScanOfInput(gy, ky, sky) : nullptr;
		double share_x = 1, share_y = 1;
		if (plain && expansion >= 0) {
			sgx = sgx ? sgx : ScanUnderJoins(context, gx, kx, skx, share_x);
			sgy = sgy ? sgy : ScanUnderJoins(context, gy, ky, sky, share_y);
		}
		if (sgx && sgy) {
			double m = TryMeasuredExpansion(context, *sgx, skx, *sgy, sky);
			if (m > 0 && (share_x < 1 || share_y < 1)) {
				const double nx = TableRows(context, *sgx), ny = TableRows(context, *sgy);
				const double kept = share_x * nx + share_y * ny;
				m = kept > 0 ? m * share_x * share_y * (nx + ny) / kept : 0;
				if (getenv("TESSERA_VERBOSE")) {
					fprintf(stderr, "tessera: the inputs keep %.3g and %.3g of their scans' rows (estimate): %.3g\n", share_x,
					        share_y, m);
				}
			}
			if (m >= 0) {
				measured = true;
				if (!MeasuredExpands(context, m)) {
					return Declined(__LINE__);
				}
			}
		}
	}
	if (!measured) {
		if (expansion < 0 && join.has_estimated_cardinality && join.children[0]->has_estimated_cardinality &&
		    join.children[1]->has_estimated_cardinality &&
		    join.children[0]->estimated_cardinality + join.children[1]->estimated_cardinality > 0) {
			expansion = (double)join.estimated_cardinality /
			            (double)(join.children[0]->estimated_cardinality + join.children[1]->estimated_cardinality);
		}
		if (!JoinExpands(context, expansion, true)) {
			return Declined(__LINE__);
		}
	}
	info.general_cross = hidden > 0 || info.nk > 1 || info.xcols.size() > 1 || info.ycols.size() > 1 || !info.filters.empty() ||
	                     info.two || nullable || !info.sums.empty();
	{
		vector<ColumnBinding> xb, yb;
		bool computed = false;
		for (idx_t g = 0; g < groups.size(); g++) {
			(info.out_groups[g].first == 0 ? xb : yb).push_back(groups[g].b);
			computed = computed || groups[g].expr;
		}
		auto same = [&](ColumnBinding a, ColumnBinding b) {
			return InputColumn(gx, a) == InputColumn(gy, b);
		};
		bool sym = !many && info.general_cross && !computed && gx.get && gy.get && gx.get->GetTable() &&
		           gx.get->GetTable().get() == gy.get->GetTable().get() &&
		           SameTableFilters(*gx.get, *gy.get) && !scan_l.filter && !scan_r.filter && scan_l.pushed.empty() &&
		           scan_r.pushed.empty() && !gx.get->extra_info.sample_options && !gy.get->extra_info.sample_options && !eager &&
		           xb.size() == yb.size() &&
		           !vcast[0] && !vcast[1] &&
		           (!info.has_value || (has_w[0] && has_w[1] && same(vb[0], vb[1])));
		for (idx_t c = 0; sym && c < xb.size(); c++) {
			sym = same(xb[c], yb[c]);
		}
		for (idx_t c = 0; sym && c < info.nk; c++) {
			sym = !kxe[c] && !kye[c] && same(kx[c], ky[c]);
		}
		info.symmetric = sym;
	}
	info.x_str = info.xcols[0].str;
	info.y_str = info.ycols[0].str;
	info.x_off[0] = info.xcols[0].off;
	info.x_off[1] = info.ycols[0].off;
	info.x_compress[0] = info.xcols[0].compress;
	info.x_compress[1] = info.ycols[0].compress;
	auto colref = [](const LogicalType &t, ColumnBinding b) -> unique_ptr<Expression> {
		return make_uniq<BoundColumnRefExpression>(t, b);
	};
	auto null_of = [](const LogicalType &t) -> unique_ptr<Expression> {
		return make_uniq<BoundConstantExpression>(Value(t));
	};
	auto side_rows = [&](unique_ptr<LogicalOperator> get, idx_t side) -> unique_ptr<LogicalOperator> {
		vector<unique_ptr<Expression>> e;
		e.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER((int32_t)side)));
		for (idx_t c = 0; c < info.nk; c++) {
			const LogicalType kt =
			    info.k_strs[c] ? LogicalType::VARCHAR : IsTemporalKey(kxt[c]) ? kxt[c] : LogicalType::BIGINT;
			auto &ke = side ? kye[c] : kxe[c];
			e.push_back(BoundCastExpression::AddCastToType(
			    context, ke ? ke->Copy() : colref(side ? kyt[c] : kxt[c], side ? ky[c] : kx[c]), kt));
		}
		for (idx_t s = 0; s < 2; s++) {
			for (idx_t g = 0; g < groups.size(); g++) {
				if (info.out_groups[g].first != s) {
					continue;
				}
				if (groups[g].text) {
					e.push_back(s != side ? null_of(LogicalType::VARCHAR)
					                      : BoundCastExpression::AddCastToType(
					                            context, groups[g].expr ? groups[g].expr->Copy() : colref(groups[g].type, groups[g].b),
					                            LogicalType::VARCHAR));
					continue;
				}
				e.push_back(s != side         ? null_of(groups[g].type)
				            : groups[g].expr ? groups[g].expr->Copy()
				                             : colref(groups[g].type, groups[g].b));
			}
		}
		if (info.has_value) {
			for (idx_t s = 0; s < 2; s++) {
				const LogicalType vt_u = !info.v_int                        ? LogicalType::DOUBLE
				                         : has_w[s] && IsDecimalWeight(vt[s]) ? vt[s]
				                                                              : LogicalType::BIGINT;
				if (s != side) {
					e.push_back(null_of(vt_u));
				} else if (has_w[s]) {
					e.push_back(BoundCastExpression::AddCastToType(context, vcast[s] ? vcast[s]->Copy() : colref(vt[s], vb[s]), vt_u));
				} else {
					e.push_back(make_uniq<BoundConstantExpression>(Value(1).DefaultCastAs(vt_u)));
				}
			}
		}
		for (idx_t m = 0; m < many_sums.size(); m++) {
			const auto &sm = info.sums[m];
			LogicalType u = sm.v_int ? LogicalType::BIGINT : LogicalType::DOUBLE;
			if (sm.distinct) {
				const auto &df = many_sums[m].factors[(sm.distinct & 3) - 1];
				if (df.size() == 1 && (IsTemporalKey(df[0].type) || IsStringKey(df[0].type) || IsDecimalWeight(df[0].type))) {
					u = df[0].type;
				} else if (sm.fbits) {
					u = LogicalType::DOUBLE;
				}
			} else if (IsTemporalKey(sm.sum_type) || sm.text ||
			           ((sm.kind == TesseraSum::MIN || sm.kind == TesseraSum::MAX) && IsDecimalWeight(sm.sum_type))) {
				u = sm.sum_type;
			}
			for (idx_t s = 0; s < 2; s++) {
				for (auto &f : many_sums[m].factors[s]) {
					const LogicalType fu = (sm.kind == TesseraSum::SUM || sm.kind == TesseraSum::AVG) && !sm.ones && !sm.distinct && sm.v_int &&
					                               sm.sum_type.id() == LogicalTypeId::DECIMAL && IsDecimalWeight(f.type)
					                           ? f.type
					                           : u;
					if (s != side) {
						e.push_back(null_of(fu));
					} else if (info.sums[m].ones) {
						auto isn = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN);
						isn->GetChildrenMutable().push_back(f.cast ? f.cast->Copy() : colref(f.type, f.b));
						e.push_back(BoundCastExpression::AddCastToType(context, std::move(isn), u));
					} else {
						e.push_back(BoundCastExpression::AddCastToType(context, f.cast ? f.cast->Copy() : colref(f.type, f.b), fu));
					}
				}
			}
		}
		for (idx_t c = 0; c < info.row_ops.size(); c++) {
			auto v = BoundCastExpression::AddCastToType(
			    context, row_e[c][side] ? row_e[c][side]->Copy() : colref(row_t[c][side], row_b[c][side]),
			    IsTemporalKey(row_t[c][0]) ? row_t[c][0] : info.row_doubles[c] ? LogicalType::DOUBLE : LogicalType::BIGINT);
			if (row_distinct[c]) {
				auto co = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_COALESCE, LogicalType::BIGINT);
				co->GetChildrenMutable().push_back(std::move(v));
				co->GetChildrenMutable().push_back(
				    make_uniq<BoundConstantExpression>(Value::BIGINT(NumericLimits<int64_t>::Minimum())));
				v = std::move(co);
			}
			e.push_back(std::move(v));
		}
		auto proj = make_uniq<LogicalProjection>(binder.GenerateTableIndex(), std::move(e));
		proj->children.push_back(std::move(get));
		return std::move(proj);
	};
	auto join_owned = std::move(*slot);
	auto agg_owned = unique_ptr_cast<LogicalOperator, LogicalAggregate>(std::move(plan));
	agg_owned->children.clear();
	auto first = gx.get ? TakeScan(join_owned->children[sx], sx == 0 ? &scan_l : &scan_r)
	                    : TakeBelow(join_owned->children[sx], (sx == 0 ? scan_l : scan_r).depth);
	auto second = gy.get ? TakeScan(join_owned->children[1 - sx], sx == 0 ? &scan_r : &scan_l)
	                     : TakeBelow(join_owned->children[1 - sx], (sx == 0 ? scan_r : scan_l).depth);
	unique_ptr<LogicalOperator> all;
	if (info.symmetric) {
		first->Cast<LogicalGet>().dynamic_filters = nullptr;
		all = side_rows(std::move(first), 0);
	} else {
		idx_t factors = 0;
		for (auto &ts : info.sums) {
			factors += ts.factors[0] + ts.factors[1];
		}
		const idx_t ncols = 1 + info.nk + groups.size() + (info.has_value ? 2 : 0) + factors + info.row_ops.size();
		all = make_uniq<LogicalSetOperation>(binder.GenerateTableIndex(), ncols, side_rows(std::move(first), 0),
		                                     side_rows(std::move(second), 1), LogicalOperatorType::LOGICAL_UNION, true);
	}
	all->ResolveOperatorTypes();
	for (idx_t h = 0; h < hidden; h++) {
		info.out_groups.pop_back();
	}
	if (info.eager) {
		if (!info.aggs.empty()) {
			for (idx_t i = 0; i < info.aggs.size(); i++) {
				agg_owned->expressions[i] = make_uniq<BoundConstantExpression>(
				    Value(info.aggs[i] == 0   ? LogicalType::BIGINT
				          : info.aggs[i] == 1 ? info.agg2_type
				          : info.aggs[i] == 2 ? LogicalType::DOUBLE
				                              : SumOutType(info.sums[info.aggs[i] - 3])));
			}
		} else if (info.two) {
			agg_owned->expressions[info.count_first ? 0 : 1] = make_uniq<BoundConstantExpression>(Value(info.agg_type));
			agg_owned->expressions[info.count_first ? 1 : 0] = make_uniq<BoundConstantExpression>(Value(info.agg2_type));
		} else {
			agg_owned->expressions[0] = make_uniq<BoundConstantExpression>(Value(info.agg_type));
		}
	}
	const bool prune = (!info.two || info.count_first) && info.sums.empty() && !agg.groups.empty();
	info.min_value = prune ? push.min_value : 0;
	info.topk = prune && info.filters.empty() ? push.topk : -1;
	if (push.group_topk > 0 && !info.two && info.aggs.empty() && info.filters.empty()) {
		const idx_t side = push.group_cols[0] < info.out_groups.size() ? info.out_groups[push.group_cols[0]].first : 2;
		idx_t of_side = 0;
		for (auto &g : info.out_groups) {
			of_side += g.first == side ? 1 : 0;
		}
		bool whole = side < 2 && of_side == push.group_cols.size();
		for (auto c : push.group_cols) {
			whole = whole && c < info.out_groups.size() && (idx_t)info.out_groups[c].first == side;
		}
		if (whole) {
			info.group_topk = push.group_topk;
			info.group_of = info.symmetric ? TesseraGroupOf::EACH : (side == 0 ? TesseraGroupOf::FIRST : TesseraGroupOf::SECOND);
		}
	}
	plan = make_uniq<LogicalTessera>(std::move(agg_owned), std::move(all), std::move(info));
	plan->ResolveOperatorTypes();
	return true;
}

static bool TryTesseraDistinct(ClientContext &context, unique_ptr<LogicalOperator> &plan) {
	auto &d = plan->Cast<LogicalDistinct>();
	if (d.distinct_type != DistinctType::DISTINCT || d.order_by || d.children.size() != 1 ||
	    d.children[0]->type != LogicalOperatorType::LOGICAL_PROJECTION) {
		return false;
	}
	auto &proj = d.children[0]->Cast<LogicalProjection>();
	if (proj.expressions.size() != 2 || d.distinct_targets.size() != 2) {
		return false;
	}
	bool seen[2] = {false, false};
	for (auto &t : d.distinct_targets) {
		if (t->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		auto &b = t->Cast<BoundColumnRefExpression>().Binding();
		if (b.table_index != proj.table_index || b.column_index > 1 || seen[b.column_index]) {
			return false;
		}
		seen[b.column_index] = true;
	}
	vector<unique_ptr<Expression>> none;
	auto agg = make_uniq<LogicalAggregate>(proj.table_index, TableIndex(), std::move(none));
	for (idx_t c = 0; c < 2; c++) {
		agg->groups.push_back(make_uniq<BoundColumnRefExpression>(proj.expressions[c]->GetReturnType(),
		                                                          ColumnBinding(proj.table_index, ProjectionIndex(c))));
	}
	agg->children.push_back(std::move(d.children[0]));
	unique_ptr<LogicalOperator> ap = std::move(agg);
	if (TryTessera(context, ap, TesseraPushdown())) {
		plan = std::move(ap);
		return true;
	}
	d.children[0] = std::move(ap->children[0]);
	return false;
}

template <class F>
static bool Attempt(F &&f) {
	try {
		return f();
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &) {
		return false;
	}
}

static void Inject(ClientContext &context, unique_ptr<LogicalOperator> &plan, Binder &binder) {
	if (!plan) {
		return;
	}
	if (plan->type == LogicalOperatorType::LOGICAL_DISTINCT && Attempt([&] { return TryTesseraDistinct(context, plan); })) {
		return;
	}
	if (plan->type == LogicalOperatorType::LOGICAL_FILTER || plan->type == LogicalOperatorType::LOGICAL_TOP_N) {
		TesseraPushdown push;
		auto slot = plan->type == LogicalOperatorType::LOGICAL_FILTER ? HavingBelow(plan->Cast<LogicalFilter>(), push)
		                                                              : TopNBelow(plan->Cast<LogicalTopN>(), push);
		if (!slot && plan->type == LogicalOperatorType::LOGICAL_FILTER) {
			slot = WindowTopBelow(plan->Cast<LogicalFilter>(), push);
		}
		bool limited = false;
		if (slot && (Attempt([&] { return TryTessera(context, *slot, push, &limited); }) ||
		             (!limited && (Attempt([&] { return TryTesseraCross(context, *slot, push, binder); }) ||
		                           Attempt([&] { return TryTesseraCross(context, *slot, push, binder, true); }) ||
		                           Attempt([&] { return TryTesseraCross(context, *slot, push, binder, false, true); }) ||
		                           Attempt([&] { return TryTesseraCross(context, *slot, push, binder, true, true); }))))) {
			return;
		}
	}
	if (plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		TesseraPushdown push;
		auto slot = ArgMaxTopBelow(plan->Cast<LogicalAggregate>(), push);
		bool limited = false;
		if (slot && (Attempt([&] { return TryTessera(context, *slot, push, &limited); }) ||
		             (!limited && (Attempt([&] { return TryTesseraCross(context, *slot, push, binder); }) ||
		                           Attempt([&] { return TryTesseraCross(context, *slot, push, binder, true); }) ||
		                           Attempt([&] { return TryTesseraCross(context, *slot, push, binder, false, true); }) ||
		                           Attempt([&] { return TryTesseraCross(context, *slot, push, binder, true, true); }))))) {
			return;
		}
	}
	bool limited = false;
	if (plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
	    (Attempt([&] { return TryTessera(context, plan, TesseraPushdown(), &limited); }) ||
	     (!limited && (Attempt([&] { return TryTesseraCross(context, plan, TesseraPushdown(), binder); }) ||
	                   Attempt([&] { return TryTesseraCross(context, plan, TesseraPushdown(), binder, true); }) ||
	                   Attempt([&] { return TryTesseraCross(context, plan, TesseraPushdown(), binder, false, true); }) ||
	                   Attempt([&] { return TryTesseraCross(context, plan, TesseraPushdown(), binder, true, true); }))))) {
		return;
	}
	for (auto &child : plan->children) {
		Inject(context, child, binder);
	}
}

static unique_ptr<LogicalOperator> TesseraSimBind(ClientContext &context, TableFunctionBindInput &input,
                                                  TableIndex bind_index, vector<Identifier> &names) {
	if (!tessera::cpu_supported()) {
		throw NotImplementedException("tessera_sim: this CPU lacks x86-64-v3 (AVX2, BMI2, FMA), which Tessera needs");
	}
	const char *what[] = {"the table", "k", "x", "the measure", "the threshold"};
	for (idx_t a = 0; a < 5; a++) {
		if (input.inputs[a].IsNull()) {
			throw BinderException("tessera_sim: %s is NULL", what[a]);
		}
	}
	const string tbl = input.inputs[0].GetValue<string>(), kc = input.inputs[1].GetValue<string>(),
	             xc = input.inputs[2].GetValue<string>(), ms = input.inputs[3].GetValue<string>();
	const double min_sim = input.inputs[4].GetValue<double>();
	const int measure = ms == "cosine" ? 1 : ms == "jaccard" ? 2 : ms == "dice" ? 3 : ms == "overlap" ? 4 : 0;
	if (!measure) {
		throw BinderException("tessera_sim: measure is 'cosine', 'jaccard', 'dice' or 'overlap'");
	}
	string vc, md = "lt";
	for (auto &kv : input.named_parameters) {
		if (kv.first == "v" && !kv.second.IsNull()) {
			vc = kv.second.GetValue<string>();
		} else if (kv.first == "mode" && !kv.second.IsNull()) {
			md = kv.second.GetValue<string>();
		}
	}
	TesseraPlanInfo info;
	if (md == "lt") {
		info.mode = TesseraPairMode::LT;
	} else if (md == "le") {
		info.mode = TesseraPairMode::LE;
	} else if (md == "full") {
		info.mode = TesseraPairMode::FULL;
	} else if (md == "ne") {
		info.mode = TesseraPairMode::NE;
	} else {
		throw BinderException("tessera_sim: mode is 'lt', 'le', 'full' or 'ne'");
	}
	auto quote = [](const string &id) {
		return SQLIdentifier::ToString(id);
	};
	const auto qn = QualifiedName::Parse(tbl);
	string from;
	for (auto &part : qn.Path()) {
		if (!part.empty()) {
			from += (from.empty() ? "" : ".") + quote(part.GetIdentifierName());
		}
	}
	string sql = "SELECT " + quote(kc) + ", " + quote(xc) + (vc.empty() ? "" : ", " + quote(vc)) + " FROM " + from;
	Parser parser(context);
	parser.ParseQuery(sql);
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw BinderException("tessera_sim: cannot read %s", tbl);
	}
	auto child_binder = Binder::CreateBinder(context, input.binder);
	auto bound = child_binder->Bind(*parser.statements[0]->Cast<SelectStatement>().node);
	auto child = std::move(bound.plan);
	child->ResolveOperatorTypes();
	auto cb = child->GetColumnBindings();
	const LogicalType kt = bound.types[0], xt = bound.types[1];
	info.k_str = IsStringKey(kt);
	info.x_str = IsStringKey(xt);
	if (!info.k_str && !IsOrderedKey(kt)) {
		throw BinderException("tessera_sim: k must be an integer or VARCHAR column");
	}
	if (!info.x_str && !IsOrderedKey(xt)) {
		throw BinderException("tessera_sim: x must be an integer or VARCHAR column");
	}
	info.k_bind = cb[0];
	info.x_bind = cb[1];
	if (!vc.empty()) {
		const LogicalType vt = bound.types[2];
		if (!IsIntegerKey(vt) && vt.id() != LogicalTypeId::DOUBLE && vt.id() != LogicalTypeId::FLOAT) {
			throw BinderException("tessera_sim: v must be an integer, FLOAT or DOUBLE column");
		}
		info.has_value = true;
		info.v_bind = cb[2];
	}
	info.col0_smaller = true;
	info.sim_measure = measure;
	info.min_sim = min_sim;
	info.agg_type = LogicalType::DOUBLE;
	auto &b = *input.binder;
	vector<unique_ptr<Expression>> none;
	auto agg = make_uniq<LogicalAggregate>(b.GenerateTableIndex(), b.GenerateTableIndex(), std::move(none));
	agg->groups.push_back(make_uniq<BoundColumnRefExpression>(xt, cb[1]));
	agg->groups.push_back(make_uniq<BoundColumnRefExpression>(xt, cb[1]));
	agg->expressions.push_back(make_uniq<BoundConstantExpression>(Value(LogicalType::DOUBLE)));
	const TableIndex gi = agg->group_index, ai = agg->aggregate_index;
	auto op = make_uniq<LogicalTessera>(std::move(agg), std::move(child), std::move(info));
	for (idx_t c = 0; c < cb.size(); c++) {
		op->expressions.push_back(make_uniq<BoundColumnRefExpression>(bound.types[c], cb[c]));
	}
	vector<unique_ptr<Expression>> out;
	out.push_back(make_uniq<BoundColumnRefExpression>(xt, ColumnBinding(gi, ProjectionIndex(0))));
	out.push_back(make_uniq<BoundColumnRefExpression>(xt, ColumnBinding(gi, ProjectionIndex(1))));
	out.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::DOUBLE, ColumnBinding(ai, ProjectionIndex(0))));
	auto proj = make_uniq<LogicalProjection>(bind_index, std::move(out));
	proj->children.push_back(std::move(op));
	names = {"x0", "x1", "s"};
	return std::move(proj);
}

static void FinishEagerCounts(ClientContext &context, LogicalOperator &op, column_binding_map_t<LogicalType> &carried) {
	for (auto &child : op.children) {
		FinishEagerCounts(context, *child, carried);
	}
	if (op.type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
		auto &ext = op.Cast<LogicalExtensionOperator>();
		if (ext.GetExtensionName() == "tessera" && ext.Cast<LogicalTessera>().info.eager) {
			auto &t = ext.Cast<LogicalTessera>();
			for (idx_t i = 0; i < t.agg_op->expressions.size(); i++) {
				const bool count = !t.info.two || (i == 0) == t.info.count_first;
				carried[ColumnBinding(t.agg_op->aggregate_index, ProjectionIndex(i))] =
				    !t.info.aggs.empty() ? (t.info.aggs[i] == 0   ? LogicalType::BIGINT
				                            : t.info.aggs[i] == 1 ? t.info.agg2_type
				                            : t.info.aggs[i] == 2 ? LogicalType::DOUBLE
				                                                  : SumOutType(t.info.sums[t.info.aggs[i] - 3]))
				    : count              ? t.info.agg_type
				                         : t.info.agg2_type;
			}
		}
		return;
	}
	if (op.type != LogicalOperatorType::LOGICAL_PROJECTION || carried.empty()) {
		return;
	}
	auto &proj = op.Cast<LogicalProjection>();
	auto carries = [&](const Expression &e) {
		return e.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		       carried.count(e.Cast<BoundColumnRefExpression>().Binding());
	};
	auto type_of = [&](const Expression &e) {
		return carried.find(e.Cast<BoundColumnRefExpression>().Binding())->second;
	};
	std::function<void(unique_ptr<Expression> &)> finish = [&](unique_ptr<Expression> &e) {
		if (IsFinalize(*e) && carries(*e->Cast<BoundFunctionExpression>().GetChildren()[0])) {
			auto type = e->GetReturnType();
			auto value = std::move(e->Cast<BoundFunctionExpression>().GetChildrenMutable()[0]);
			value->SetReturnType(type_of(*value));
			e = BoundCastExpression::AddCastToType(context, std::move(value), type);
			return;
		}
		ExpressionIterator::EnumerateChildren(*e, finish);
	};
	for (idx_t i = 0; i < proj.expressions.size(); i++) {
		auto &e = proj.expressions[i];
		if (carries(*e)) {
			const LogicalType t = type_of(*e);
			e->SetReturnType(t);
			carried[ColumnBinding(proj.table_index, ProjectionIndex(i))] = t;
		} else {
			finish(e);
		}
	}
}

struct DistinctMarker : public FunctionData {
	explicit DistinctMarker(BoundAggregateFunction f) : original(std::move(f)) {
	}
	BoundAggregateFunction original;
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<DistinctMarker>(original);
	}
	bool Equals(const FunctionData &other) const override {
		return original == other.Cast<DistinctMarker>().original;
	}
};

[[noreturn]] static void MarkerRan() {
	throw InternalException("tessera: a COUNT(DISTINCT) or SUM(DISTINCT) marker reached execution");
}
static idx_t MarkerSize(AggregateStateInput &) {
	return sizeof(int64_t);
}
static void MarkerInit(AggregateStateInput &, data_ptr_t *, idx_t) {
}
static void MarkerUpdate(Vector[], AggregateInputData &, idx_t, Vector &, idx_t) {
	MarkerRan();
}
static void MarkerCombine(Vector &, Vector &, AggregateInputData &, idx_t) {
	MarkerRan();
}
static void MarkerFinalize(Vector &, AggregateFinalizeInputData &, Vector &, idx_t, idx_t) {
	MarkerRan();
}

static bool IsDistinctMarker(const BoundAggregateExpression &a) {
	return a.Function().GetName() == "tessera_count_distinct" && a.BindInfo();
}
static bool IsSumDistinctMarker(const BoundAggregateExpression &a) {
	return a.Function().GetName() == "tessera_sum_distinct" && a.BindInfo();
}

struct JoinBelow {
	LogicalGet *gets[2] = {nullptr, nullptr};
	idx_t key[2] = {DConstants::INVALID_INDEX, DConstants::INVALID_INDEX};
	vector<Layer> layers;
};

static bool SideBelow(Expression &e, const vector<Layer> &layers, LogicalGet &gl, LogicalGet &gr, int &side, idx_t &base,
                      ColumnBinding &b) {
	Expression *cur = &e;
	for (idx_t hop = 0; hop <= layers.size(); hop++) {
		if (SideOf(*cur, gl, gr, side, base, b)) {
			return true;
		}
		if (cur->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		auto &cb = cur->Cast<BoundColumnRefExpression>().Binding();
		Expression *next = nullptr;
		for (auto &l : layers) {
			if (cb.table_index == l.index && cb.column_index < l.exprs->size()) {
				next = (*l.exprs)[cb.column_index].get();
				break;
			}
		}
		if (!next) {
			return false;
		}
		cur = next;
	}
	return false;
}
static bool OneSideBelow(Expression &e, const vector<Layer> &layers, LogicalGet &gl, LogicalGet &gr, int &side,
                         idx_t depth = 0) {
	int s;
	idx_t base;
	ColumnBinding b;
	if (SideOf(e, gl, gr, s, base, b)) {
		if (side >= 0 && s != side) {
			return false;
		}
		side = s;
		return true;
	}
	const auto cls = e.GetExpressionClass();
	if (cls == ExpressionClass::BOUND_COLUMN_REF) {
		auto &cb = e.Cast<BoundColumnRefExpression>().Binding();
		for (auto &l : layers) {
			if (depth < layers.size() && cb.table_index == l.index && cb.column_index < l.exprs->size()) {
				return OneSideBelow(*(*l.exprs)[cb.column_index], layers, gl, gr, side, depth + 1);
			}
		}
		return false;
	}
	if (cls == ExpressionClass::BOUND_AGGREGATE || cls == ExpressionClass::BOUND_WINDOW ||
	    cls == ExpressionClass::BOUND_SUBQUERY || e.IsVolatile()) {
		return false;
	}
	bool ok = true;
	ExpressionIterator::EnumerateChildren(e, [&](Expression &c) {
		ok = ok && OneSideBelow(c, layers, gl, gr, side, depth);
	});
	return ok;
}

static bool ExpandingJoinBelow(ClientContext &context, LogicalOperator &op, JoinBelow &jb, int depth = 0) {
	vector<Expression *> conds;
	vector<Layer> layers;
	LogicalOperator *cur = &op;
	while ((cur->type == LogicalOperatorType::LOGICAL_PROJECTION || cur->type == LogicalOperatorType::LOGICAL_FILTER) &&
	       cur->children.size() == 1) {
		if (cur->type == LogicalOperatorType::LOGICAL_FILTER) {
			for (auto &e : cur->expressions) {
				conds.push_back(e.get());
			}
		} else {
			layers.push_back(LayerOf(cur->Cast<LogicalProjection>()));
		}
		cur = cur->children[0].get();
	}
	if ((cur->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN && cur->type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT) ||
	    cur->children.size() != 2) {
		return false;
	}
	if (cur->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		const JoinType jt = cur->Cast<LogicalComparisonJoin>().join_type;
		if (jt != JoinType::INNER && jt != JoinType::LEFT && jt != JoinType::RIGHT) {
			return false;
		}
	}
	auto below = [](LogicalOperator *c) {
		while ((c->type == LogicalOperatorType::LOGICAL_PROJECTION || c->type == LogicalOperatorType::LOGICAL_FILTER) &&
		       c->children.size() == 1) {
			c = c->children[0].get();
		}
		return c;
	};
	auto table = [](LogicalOperator *c) {
		return c->type == LogicalOperatorType::LOGICAL_GET && c->Cast<LogicalGet>().GetTable();
	};
	LogicalGet *gets[2];
	for (idx_t s = 0; s < 2; s++) {
		LogicalOperator *c = cur->children[s].get();
		while ((c->type == LogicalOperatorType::LOGICAL_PROJECTION || c->type == LogicalOperatorType::LOGICAL_FILTER) &&
		       c->children.size() == 1) {
			if (c->type == LogicalOperatorType::LOGICAL_PROJECTION) {
				layers.push_back(LayerOf(c->Cast<LogicalProjection>()));
			}
			c = c->children[0].get();
		}
		if (!table(c)) {
			const bool lookup = depth < 4 && cur->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
			                    cur->Cast<LogicalComparisonJoin>().join_type == JoinType::INNER &&
			                    table(below(cur->children[1 - s].get())) &&
			                    (c->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
			                     c->type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT);
			if (lookup && ExpandingJoinBelow(context, *cur->children[s], jb, depth + 1)) {
				jb.layers.insert(jb.layers.end(), layers.begin(), layers.end());
				return true;
			}
			return false;
		}
		gets[s] = &c->Cast<LogicalGet>();
	}
	auto expands = [&](Expression &l, Expression &r) {
		int sl, sr;
		idx_t cl, cr;
		ColumnBinding bl, br;
		if (!SideBelow(l, layers, *gets[0], *gets[1], sl, cl, bl) || !SideBelow(r, layers, *gets[0], *gets[1], sr, cr, br) ||
		    sl == sr) {
			return false;
		}
		LogicalGet &ga = sl == 0 ? *gets[0] : *gets[1], &gb = sl == 0 ? *gets[1] : *gets[0];
		jb.gets[0] = gets[0];
		jb.gets[1] = gets[1];
		jb.key[sl] = cl;
		jb.key[sr] = cr;
		jb.layers = layers;
		if (JoinExpands(context, Expansion(context, ga, cl, &gb, cr), true)) {
			return true;
		}
		return SkewedJoinExpands(context, ga, {bl}, gb, {br});
	};
	if (cur->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		for (auto &c : cur->Cast<LogicalComparisonJoin>().conditions) {
			if (c.GetComparisonType() == ExpressionType::COMPARE_EQUAL) {
				return expands(c.GetLHS(), c.GetRHS());
			}
		}
	}
	for (auto *e : conds) {
		if (e->GetExpressionType() == ExpressionType::COMPARE_EQUAL && BoundComparisonExpression::IsComparison(*e)) {
			auto &c = e->Cast<BoundFunctionExpression>();
			return expands(const_cast<Expression &>(BoundComparisonExpression::Left(c)),
			               const_cast<Expression &>(BoundComparisonExpression::Right(c)));
		}
	}
	return false;
}

static void MarkDistinct(ClientContext &context, unique_ptr<LogicalOperator> &op) {
	for (auto &c : op->children) {
		MarkDistinct(context, c);
	}
	if (op->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || op->children.size() != 1) {
		return;
	}
	auto &agg = op->Cast<LogicalAggregate>();
	if (agg.grouping_sets.size() > 1 || agg.expressions.empty()) {
		return;
	}
	vector<idx_t> ds;
	for (idx_t i = 0; i < agg.expressions.size(); i++) {
		if (agg.expressions[i]->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
			return;
		}
		auto &d = agg.expressions[i]->Cast<BoundAggregateExpression>();
		if (!d.IsDistinct()) {
			continue;
		}
		const bool dsum = d.Function().GetName() == "sum";
		if (!(d.Function().GetName() == "count" || dsum) || d.GetChildren().size() != 1 || d.GetFilter() || d.GetOrderBys()) {
			return;
		}
		if (dsum && !(IsIntegerKey(d.GetChildren()[0]->GetReturnType()) || IsDecimalWeight(d.GetChildren()[0]->GetReturnType()))) {
			return;
		}
		ds.push_back(i);
	}
	JoinBelow jb;
	if (ds.empty() || !ExpandingJoinBelow(context, *agg.children[0], jb)) {
		return;
	}
	const bool alone = agg.expressions.size() < 2;
	for (idx_t di : ds) {
		if (ds.size() < 2 && !alone) {
			break;
		}
		auto &child = *agg.expressions[di]->Cast<BoundAggregateExpression>().GetChildren()[0];
		int side;
		idx_t col;
		ColumnBinding b;
		const LogicalType ct = child.GetReturnType();
		if (!(IsIntegerKey(ct) || IsTemporalKey(ct) || IsStringKey(ct) || IsDecimalWeight(ct) ||
		      ct.id() == LogicalTypeId::DOUBLE || ct.id() == LogicalTypeId::FLOAT)) {
			return;
		}
		if (SideBelow(child, jb.layers, *jb.gets[0], *jb.gets[1], side, col, b)) {
			if (alone && jb.key[side] == col && agg.expressions[di]->Cast<BoundAggregateExpression>().Function().GetName() == "count") {
				return;
			}
		} else if (int one = -1; !OneSideBelow(child, jb.layers, *jb.gets[0], *jb.gets[1], one) || one < 0) {
			return;
		}
	}
	for (idx_t di : ds) {
		auto &d = agg.expressions[di]->Cast<BoundAggregateExpression>();
		const bool dsum = d.Function().GetName() == "sum";
		AggregateFunction fn(Identifier(dsum ? "tessera_sum_distinct" : "tessera_count_distinct"), {d.GetChildren()[0]->GetReturnType()}, d.GetReturnType(),
		                     MarkerSize, MarkerInit, MarkerUpdate, MarkerCombine, MarkerFinalize,
		                     FunctionNullHandling::DEFAULT_NULL_HANDLING);
		auto marker = make_uniq<BoundAggregateExpression>(BoundAggregateFunction(fn), std::move(d.GetChildrenMutable()), nullptr,
		                                                  make_uniq<DistinctMarker>(d.Function()), AggregateType::NON_DISTINCT);
		marker->SetAlias(d.GetAlias());
		agg.expressions[di] = std::move(marker);
	}
}

static void RestoreDistinct(LogicalOperator &op) {
	for (auto &c : op.children) {
		RestoreDistinct(*c);
	}
	vector<unique_ptr<Expression>> *exprs = nullptr;
	if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		exprs = &op.Cast<LogicalAggregate>().expressions;
	} else if (op.type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR &&
	           op.Cast<LogicalExtensionOperator>().GetExtensionName() == "tessera") {
		exprs = &op.Cast<LogicalTessera>().agg_op->expressions;
	}
	for (idx_t i = 0; exprs && i < exprs->size(); i++) {
		auto &e = (*exprs)[i];
		if (e->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE || (!IsDistinctMarker(e->Cast<BoundAggregateExpression>()) &&
		                                                                     !IsSumDistinctMarker(e->Cast<BoundAggregateExpression>()))) {
			continue;
		}
		auto &m = e->Cast<BoundAggregateExpression>();
		auto r = make_uniq<BoundAggregateExpression>(m.BindInfo()->Cast<DistinctMarker>().original,
		                                             std::move(m.GetChildrenMutable()), std::move(m.GetFilterMutable()),
		                                             nullptr, AggregateType::DISTINCT);
		r->SetAlias(m.GetAlias());
		e = std::move(r);
	}
}

static bool TesseraOn(ClientContext &context) {
	Value enabled;
	return tessera::cpu_supported() && !(context.TryGetCurrentSetting("tessera_enabled", enabled) && !enabled.IsNull() &&
	                                     !enabled.GetValue<bool>());
}

static void TesseraPreOptimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	if (TesseraOn(input.context)) {
		Attempt([&] {
			MarkDistinct(input.context, plan);
			return true;
		});
	}
}

static void TesseraOptimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	if (!TesseraOn(input.context)) {
		return;
	}
	{
		OptimizedPlanScope scope(plan);
		Inject(input.context, plan, input.optimizer.binder);
	}
	RestoreDistinct(*plan);
	column_binding_map_t<LogicalType> carried;
	FinishEagerCounts(input.context, *plan, carried);
	if (!carried.empty()) {
		plan->ResolveOperatorTypes();
	}
}

static void LoadInternal(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	OptimizerExtension ext;
	ext.optimize_function = TesseraOptimize;
	ext.pre_optimize_function = TesseraPreOptimize;
	OptimizerExtension::Register(config, std::move(ext));
	config.AddExtensionOption("tessera_enabled", "Replace self-join aggregates by the Tessera operator",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("tessera_frontier",
	                          "Tessera dense frontier: items < H on the matrix engine (-1: cost model)",
	                          LogicalType::BIGINT, Value::BIGINT(-1));
	config.AddExtensionOption("tessera_reorder", "Tessera: shingle order of the rows for the dense grid",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("tessera_min_expansion",
	                          "Tessera: the engine's plan keeps self-joins with fewer estimated joined rows per input row (0: never)",
	                          LogicalType::DOUBLE, Value::DOUBLE(MIN_EXPANSION));
	config.AddExtensionOption("tessera_min_expansion_cross",
	                          "Tessera: the same limit for products of two relations (0: never)", LogicalType::DOUBLE,
	                          Value::DOUBLE(MIN_EXPANSION_CROSS));
	config.AddExtensionOption("tessera_min_expansion_measured",
	                          "Tessera: the limit on the joined rows per input row that the rule counted itself, on inputs "
	                          "without distinct counts (0: run Tessera)",
	                          LogicalType::DOUBLE, Value::DOUBLE(MIN_EXPANSION_MEASURED));
	TableFunction sim("tessera_sim",
	                  {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                   LogicalType::DOUBLE},
	                  nullptr, nullptr);
	sim.bind_operator = TesseraSimBind;
	sim.GetSignature().AddKeywordOnly("v", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	sim.GetSignature().AddKeywordOnly("mode", LogicalType::VARCHAR, Value("lt"));
	loader.RegisterFunction(sim);
}

void TesseraExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string TesseraExtension::Name() {
	return "tessera";
}

std::string TesseraExtension::Version() const {
	return tessera::kVersion;
}

}

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(tessera, loader) {
	duckdb::LoadInternal(loader);
}
}
