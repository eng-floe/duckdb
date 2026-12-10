#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

using namespace duckdb;

namespace {

//! Binds the test scan's columns: a and b are INTEGER, c is VARCHAR
unique_ptr<FunctionData> AcceptingScanBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                           vector<Identifier> &names) {
	types = {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR};
	names = {"a", "b", "c"};
	return make_uniq<TableFunctionData>();
}

//! Produces no rows; the tests only plan queries
void AcceptingScanFunction(ClientContext &, TableFunctionInput &, DataChunk &) {
}

//! Takes what a scan may evaluate: an expression that cannot throw, or any with allow_throwing_filter_pushdown
bool TakeWhatMayBeEvaluated(ClientContext &context, const LogicalGet &, Expression &expr) {
	return !expr.CanThrow() || Settings::Get<AllowThrowingFilterPushdownSetting>(context);
}

//! Takes no expression
bool TakeNothing(ClientContext &, const LogicalGet &, Expression &) {
	return false;
}

TableFunction AcceptingScan(const char *name, bool always_push_accepted_filters,
                            table_function_pushdown_expression_t pushdown_expression) {
	TableFunction function(name, {}, AcceptingScanFunction, AcceptingScanBind);
	function.projection_pushdown = true;
	function.filter_pushdown = true;
	function.multi_column_filter_pushdown = true;
	function.pushdown_expression = pushdown_expression;
	function.always_push_accepted_filters = always_push_accepted_filters;
	return function;
}

//! An in-memory database with the test scans registered
struct ScanFixture {
	//! Registers accepting_scan (flag set), plain_scan (flag not set) and refusing_scan (flag set, takes nothing)
	explicit ScanFixture(DBConfig *config = nullptr) : db(nullptr, config), con(db) {
		ExtensionLoader loader(*db.instance, "always_push_accepted_filters_test");
		loader.RegisterFunction(AcceptingScan("accepting_scan", true, TakeWhatMayBeEvaluated));
		loader.RegisterFunction(AcceptingScan("plain_scan", false, TakeWhatMayBeEvaluated));
		loader.RegisterFunction(AcceptingScan("refusing_scan", true, TakeNothing));
	}

	DuckDB db;
	Connection con;
};

optional_ptr<LogicalGet> FindGet(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		return op.Cast<LogicalGet>();
	}
	for (auto &child : op.children) {
		auto result = FindGet(*child);
		if (result) {
			return result;
		}
	}
	return nullptr;
}

bool HasFilterOnGet(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_FILTER && op.children[0]->type == LogicalOperatorType::LOGICAL_GET) {
		return true;
	}
	for (auto &child : op.children) {
		if (HasFilterOnGet(*child)) {
			return true;
		}
	}
	return false;
}

//! Whether the query's plan keeps a filter right above its scan, and the scan has filters
struct Placement {
	bool above;
	bool in_scan;
};

Placement PlaceFilters(Connection &con, const string &query) {
	auto plan = con.ExtractPlan(query);
	auto get = FindGet(*plan);
	REQUIRE(get);
	return {HasFilterOnGet(*plan), get->table_filters.HasFilters()};
}

const vector<string> PARTLY_PUSHED = {"c LIKE 'ab%cd'", "a IN (1, 5, 9)", "a = 1 OR a = 7"};

} // namespace

TEST_CASE("A scan setting always_push_accepted_filters takes in full a filter pushed only partly",
          "[api][always_push_accepted_filters]") {
	ScanFixture fixture;
	auto &con = fixture.con;
	con.BeginTransaction();
	for (auto &where : PARTLY_PUSHED) {
		CAPTURE(where);
		auto taken = PlaceFilters(con, "SELECT b FROM accepting_scan() WHERE " + where);
		REQUIRE(!taken.above);
		REQUIRE(taken.in_scan);
		// without the flag, the scan prunes by it and the filter stays above
		auto partly = PlaceFilters(con, "SELECT b FROM plain_scan() WHERE " + where);
		REQUIRE(partly.above);
		REQUIRE(partly.in_scan);
		// the scan still decides: one that takes nothing leaves the filter above
		REQUIRE(PlaceFilters(con, "SELECT b FROM refusing_scan() WHERE " + where).above);
	}
	con.Rollback();
}

//! Runs filter pushdown again once the optimizer is done, as an extension may
void PushDownAgain(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	plan = FilterPushdown(input.optimizer).Rewrite(std::move(plan));
}

TEST_CASE("A scan setting always_push_accepted_filters takes a filter reaching it after it has filters",
          "[api][always_push_accepted_filters]") {
	// the filter cannot pass the window; once the unused window is dropped, it rests on a scan that has filters
	const string windowed =
	    "SELECT c FROM (SELECT c, row_number() OVER () AS r FROM %s() WHERE c >= 'a') WHERE c <> 'b'";
	DBConfig config;
	OptimizerExtension again;
	again.optimize_function = PushDownAgain;
	OptimizerExtension::Register(config, again);
	ScanFixture fixture(&config);
	auto &con = fixture.con;
	con.BeginTransaction();
	REQUIRE(!PlaceFilters(con, StringUtil::Format(windowed, "accepting_scan")).above);
	REQUIRE(PlaceFilters(con, StringUtil::Format(windowed, "plain_scan")).above);
	// pushing down again onto a scan holding only a filter over several columns keeps that filter
	REQUIRE(!con.Query("SET allow_throwing_filter_pushdown = true")->HasError());
	auto plan = con.ExtractPlan("SELECT c FROM accepting_scan() WHERE a + b > 3");
	REQUIRE(FindGet(*plan)->table_filters.HasMultiColumnFilters());
	con.Rollback();
	// without pushing down again, nothing offers it to the scan
	ScanFixture once;
	once.con.BeginTransaction();
	REQUIRE(PlaceFilters(once.con, StringUtil::Format(windowed, "accepting_scan")).above);
	once.con.Rollback();
}

TEST_CASE("A filter over several columns stays above a scan setting always_push_accepted_filters",
          "[api][always_push_accepted_filters]") {
	ScanFixture fixture;
	auto &con = fixture.con;
	con.BeginTransaction();
	REQUIRE(PlaceFilters(con, "SELECT c FROM accepting_scan() WHERE a = 1 OR b = 2").above);
	con.Rollback();
}

TEST_CASE("A scan setting always_push_accepted_filters decides whether to take a filter that can throw",
          "[api][always_push_accepted_filters]") {
	ScanFixture fixture;
	auto &con = fixture.con;
	const string query = "SELECT b FROM accepting_scan() WHERE a IN (1, 5, 9) AND CAST(c AS INTEGER) > 0";
	REQUIRE(!con.Query("SET allow_throwing_filter_pushdown = true")->HasError());
	con.BeginTransaction();
	REQUIRE(!PlaceFilters(con, query).above);
	con.Rollback();
	REQUIRE(!con.Query("SET allow_throwing_filter_pushdown = false")->HasError());
	con.BeginTransaction();
	REQUIRE(PlaceFilters(con, query).above);
	con.Rollback();
}
