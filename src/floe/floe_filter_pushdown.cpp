#include "duckdb/floe/floe_filter_pushdown.hpp"

#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {
namespace floe_pushdown {

bool CanPushDown(ClientContext &context, const Expression &filter) {
	return Settings::Get<AllowThrowingFilterPushdownSetting>(context) || !filter.CanThrow();
}

} // namespace floe_pushdown

} // namespace duckdb
