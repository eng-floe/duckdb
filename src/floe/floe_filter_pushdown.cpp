#include "duckdb/floe/floe_filter_pushdown.hpp"

#include <algorithm>

#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/in_clause_rewriter.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {
namespace floe_pushdown {

bool CanPushDown(ClientContext &context, const Expression &filter) {
	return Settings::Get<AllowThrowingFilterPushdownSetting>(context) || !filter.CanThrow();
}

} // namespace floe_pushdown

void FilterPushdown::PushAcceptedFilters(LogicalGet &get) {
	if (!get.function.always_push_accepted_filters) {
		return;
	}
	for (idx_t i = 0; i < filters.size(); i++) {
		auto &expr = *filters[i]->filter;
		if (expr.IsVolatile() || InClauseRewriter::HasRewritableInClause(expr) || !CanPushDown(expr)) {
			continue;
		}
		// a filter over several columns is pushed only partly, and stays above the scan
		vector<ColumnBinding> bindings;
		ExtractFilterBindings(expr, bindings);
		if (bindings.empty() || std::any_of(bindings.begin(), bindings.end(),
		                                    [&](const ColumnBinding &binding) { return binding != bindings[0]; })) {
			continue;
		}
		if (combiner.TryPushdownGenericExpression(get, expr) != FilterPushdownResult::PUSHED_DOWN_FULLY) {
			continue;
		}
		filters.erase_at(i);
		i--;
	}
}

} // namespace duckdb
