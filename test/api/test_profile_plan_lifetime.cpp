#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/query_profiler.hpp"

#include <chrono>
#include <thread>

using namespace duckdb;

TEST_CASE("Test that the profiler tree map is not handed out after its plan is freed", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("PRAGMA enable_profiling = 'no_output'"));
	REQUIRE_NO_FAIL(con.Query("SET profiling_coverage = 'ALL'"));
	REQUIRE_NO_FAIL(con.Query("SELECT SUM(i) FROM range(1000) t(i) WHERE i % 7 = 0"));

	auto &profiler = QueryProfiler::Get(*con.context);
	bool has_tree_map = true;
	profiler.GetTreeMapUnderLock(
	    [&](optional_ptr<const QueryProfiler::TreeMap> tree_map) { has_tree_map = tree_map != nullptr; });
	REQUIRE(!has_tree_map);
}

TEST_CASE("Test that a parked pipeline has reported to the profiler", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("PRAGMA enable_profiling = 'no_output'"));
	REQUIRE_NO_FAIL(con.Query("SET profiling_coverage = 'ALL'"));

	// nothing fetches the result, so its producers park once its buffer is full
	auto result = con.Submit("SELECT i FROM range(100000000) t(i)");
	REQUIRE(!result->HasError());
	auto &profiler = QueryProfiler::Get(*con.context);
	idx_t scanned = 0;
	for (idx_t attempt = 0; attempt < 200 && scanned == 0; attempt++) {
		profiler.GetTreeMapUnderLock([&](optional_ptr<const QueryProfiler::TreeMap> tree_map) {
			if (!tree_map) {
				return;
			}
			for (auto &entry : *tree_map) {
				if (entry.first.get().type == PhysicalOperatorType::TABLE_SCAN) {
					scanned = entry.second.get().GetOperatorMetrics().elements_returned;
				}
			}
		});
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(scanned > 0);
	REQUIRE(scanned < 100000000);
}

//! Over the operators of a profile, as its plan ends: the parameters each renders, and how many its profile holds
struct ParamsInProfile {
	idx_t operators = 0;
	idx_t params = 0;
	//! held under the parameter's name
	idx_t named = 0;
	//! held under its name, with the value the operator renders as the plan ends
	idx_t held = 0;
};

static void CountParamsAtPlanEnd(ClientContext &context, ParamsInProfile &count) {
	QueryProfiler::Get(context).OnPlanEnd([&count](const QueryProfiler::TreeMap &tree_map) {
		count = ParamsInProfile();
		for (auto &entry : tree_map) {
			count.operators++;
			const auto &extra_info = entry.second.get().GetOperatorMetrics().GetExtraInfo();
			for (auto &param : entry.first.get().ParamsToString()) {
				count.params++;
				if (!extra_info.contains(param.first)) {
					continue;
				}
				count.named++;
				if (extra_info.at(param.first) == param.second) {
					count.held++;
				}
			}
		}
	});
}

TEST_CASE("Test that a profile holds operator parameters by default", "[api]") {
	ParamsInProfile count;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("PRAGMA enable_profiling = 'no_output'"));
	REQUIRE_NO_FAIL(con.Query("SET profiling_coverage = 'ALL'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i FROM range(100000) t(i)"));
	CountParamsAtPlanEnd(*con.context, count);

	REQUIRE_NO_FAIL(con.Query("SELECT SUM(i) FROM t WHERE i % 7 = 0"));
	REQUIRE(count.operators > 0);
	REQUIRE(count.params > 0);
	REQUIRE(count.held == count.params);
}

TEST_CASE("Test that a profile without operator parameters reads them only for EXPLAIN ANALYZE", "[api]") {
	ParamsInProfile count;
	DBConfig config;
	config.SetOptionByName("profile_operator_params", Value::BOOLEAN(false));
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("PRAGMA enable_profiling = 'no_output'"));
	REQUIRE_NO_FAIL(con.Query("SET profiling_coverage = 'ALL'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i FROM range(100000) t(i)"));
	CountParamsAtPlanEnd(*con.context, count);

	// neither the plan's parameters nor those a thread would read as it runs
	REQUIRE_NO_FAIL(con.Query("SELECT SUM(i) FROM t WHERE i % 7 = 0"));
	REQUIRE(count.operators > 0);
	REQUIRE(count.params > 0);
	REQUIRE(count.named == 0);

	REQUIRE_NO_FAIL(con.Query("EXPLAIN ANALYZE SELECT SUM(i) FROM t WHERE i % 7 = 0"));
	REQUIRE(count.params > 0);
	REQUIRE(count.held == count.params);
}

TEST_CASE("Test that a failed EXPLAIN ANALYZE without operator parameters reads them only while its plan is alive",
          "[api]") {
	ParamsInProfile count;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i FROM range(100000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("SET profile_operator_params = false"));
	const string failing = "EXPLAIN ANALYZE SELECT CASE WHEN i = 99999 THEN error('boom') ELSE i END FROM t";

	// without a plan-end hook, the profile is finalized after the plan is freed
	REQUIRE_FAIL(con.Query(failing));
	auto &profiler = QueryProfiler::Get(*con.context);
	bool has_tree_map = true;
	profiler.GetTreeMapUnderLock(
	    [&](optional_ptr<const QueryProfiler::TreeMap> tree_map) { has_tree_map = tree_map != nullptr; });
	REQUIRE(!has_tree_map);

	// with one, it is finalized as the plan ends
	CountParamsAtPlanEnd(*con.context, count);
	REQUIRE_FAIL(con.Query(failing));
	REQUIRE(count.params > 0);
	REQUIRE(count.held == count.params);
}
