#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <chrono>
#include <thread>

#ifndef DUCKDB_NO_THREADS
using namespace duckdb;

namespace {
struct LazyScanGlobal : GlobalTableFunctionState {
	idx_t MaxThreads() const override {
		return 1;
	}
	idx_t MaxScanThreads() const override {
		return 2;
	}
	atomic<idx_t> locals {0};
	atomic<bool> root_released {false};
};

struct LazyScanLocal : LocalTableFunctionState {
	explicit LazyScanLocal(LazyScanGlobal &global) : global(global), id(global.locals++) {
	}
	~LazyScanLocal() override {
		if (id == 0) {
			global.root_released = true;
		}
	}
	LazyScanGlobal &global;
	idx_t id;
	bool emitted = false;
};

void LazyScanRead(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &local = input.local_state->Cast<LazyScanLocal>();
	if (local.emitted) {
		return;
	}
	if (local.id == 0) {
		if (local.global.locals != 1) {
			throw InternalException("Helper started before the first batch");
		}
		input.requested_threads = 8;
	} else {
		// The event must still be open after the root's combine and teardown.
		for (idx_t i = 0; i < 5000 && !local.global.root_released; i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (!local.global.root_released) {
			throw InternalException("Root did not finish");
		}
	}
	local.emitted = true;
	output.data[0].Append(Value::BIGINT(NumericCast<int64_t>(local.id + 1)));
	output.SetChildCardinality(1);
}
} // namespace

TEST_CASE("A late scan task contributes after its root has finished", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	TableFunction scan(
	    "lazy_scan", {}, LazyScanRead,
	    [](ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
	       vector<Identifier> &names) -> unique_ptr<FunctionData> {
		    types.push_back(LogicalType::BIGINT);
		    names.emplace_back("id");
		    return make_uniq<TableFunctionData>();
	    },
	    [](ClientContext &, TableFunctionInitInput &) -> unique_ptr<GlobalTableFunctionState> {
		    return make_uniq<LazyScanGlobal>();
	    },
	    [](ExecutionContext &, TableFunctionInitInput &, GlobalTableFunctionState *state)
	        -> unique_ptr<LocalTableFunctionState> { return make_uniq<LazyScanLocal>(state->Cast<LazyScanGlobal>()); });
	ExtensionLoader(*db.instance, "lazy_scan").RegisterFunction(scan);
	auto result = con.Query("SELECT sum(id)::BIGINT FROM lazy_scan()");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(3)}));
}
#endif
