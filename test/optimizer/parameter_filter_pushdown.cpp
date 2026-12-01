#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/planner/planner.hpp"

using namespace duckdb;

// Floe plans a statement with $n parameters once and binds each execution's values to the plan it ships, without binding
// the statement again. Filter pushdown into a scan that takes plain filters keeps a parameter in the scan's filter, which
// reads its value when the scan runs: the plan holds for every value, so the parameter keeps its type. Only complex
// filter pushdown, which plans by the value, invalidates it.
TEST_CASE("A parameter in a filter pushed into a scan keeps its type", "[optimizer]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT range AS i FROM range(10)"));
	con.BeginTransaction();
	auto statements = con.ExtractStatements("SELECT i FROM t WHERE i = $1");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(statements[0]));
	planner.Optimize();
	REQUIRE(planner.value_map.at(Identifier("1"))->return_type == LogicalType::BIGINT);
	con.Rollback();
}
