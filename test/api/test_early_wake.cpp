#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parallel/interrupt.hpp"

#include <chrono>
#include <future>
#include <thread>

using namespace duckdb;

namespace {

//! The rows the test source returns for each chunk it claims
constexpr idx_t ROWS_PER_CHUNK = 100;
//! The chunks each query of the tests reads
constexpr idx_t CHUNKS = 64;
//! How long a query of the tests may run before the test fails it
constexpr std::chrono::seconds QUERY_TIMEOUT {60};

//! What the test source does after it woke its own task, before it returns a chunk
enum class WakeMode : uint8_t { BEFORE_BLOCK, TWICE_BEFORE_BLOCK, WITHOUT_BLOCK, BEFORE_ERROR, STALE_THEN_BLOCK };

//! The times the test source blocked after it woke its own task
atomic<idx_t> early_wake_blocks {0};
//! The times the test source blocked until another thread woke it, after it woke its own task and did not block
atomic<idx_t> blocks_after_stale_wake {0};
//! The times the test source ran again while it still waited for another thread to wake it
atomic<idx_t> spurious_runs {0};

struct EarlyWakeBindData : public TableFunctionData {
	EarlyWakeBindData(WakeMode mode, idx_t chunks) : mode(mode), chunks(chunks) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<EarlyWakeBindData>(mode, chunks);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<EarlyWakeBindData>();
		return mode == other.mode && chunks == other.chunks;
	}

	WakeMode mode;
	idx_t chunks;
};

struct EarlyWakeGlobalState : public GlobalTableFunctionState {
	idx_t MaxThreads() const override {
		return 8;
	}

	atomic<idx_t> next_chunk {0};
};

struct EarlyWakeLocalState : public LocalTableFunctionState {
	~EarlyWakeLocalState() override {
		if (waker.joinable()) {
			waker.join();
		}
	}

	//! The chunk this thread claimed and has not returned yet
	optional_idx chunk;
	//! Whether the source already woke its task for the claimed chunk
	bool woken = false;
	//! The thread that wakes the task blocked on the claimed chunk
	std::thread waker;
	//! Set by the waker before it wakes the task
	atomic<bool> ready {false};
};

WakeMode ParseWakeMode(const string &mode) {
	if (mode == "before_block") {
		return WakeMode::BEFORE_BLOCK;
	}
	if (mode == "twice_before_block") {
		return WakeMode::TWICE_BEFORE_BLOCK;
	}
	if (mode == "without_block") {
		return WakeMode::WITHOUT_BLOCK;
	}
	if (mode == "before_error") {
		return WakeMode::BEFORE_ERROR;
	}
	if (mode == "stale_then_block") {
		return WakeMode::STALE_THEN_BLOCK;
	}
	throw InvalidInputException("Unknown wake mode \"%s\"", mode);
}

unique_ptr<FunctionData> EarlyWakeBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                       vector<Identifier> &names) {
	types = {LogicalType::BIGINT};
	names = {"i"};
	auto mode = ParseWakeMode(input.inputs[0].GetValue<string>());
	return make_uniq<EarlyWakeBindData>(mode, NumericCast<idx_t>(input.inputs[1].GetValue<int64_t>()));
}

unique_ptr<GlobalTableFunctionState> EarlyWakeInitGlobal(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<EarlyWakeGlobalState>();
}

unique_ptr<LocalTableFunctionState> EarlyWakeInitLocal(ExecutionContext &, TableFunctionInitInput &,
                                                       GlobalTableFunctionState *) {
	return make_uniq<EarlyWakeLocalState>();
}

//! Writes the rows first to first + count - 1
void WriteRows(DataChunk &output, idx_t first, idx_t count) {
	auto writer = FlatVector::Writer<int64_t>(output.data[0], count);
	for (idx_t row = 0; row < count; row++) {
		writer.WriteValue(NumericCast<int64_t>(first + row));
	}
}

//! Wakes its running task and returns half the chunk, then blocks until another thread wakes the task
void StaleThenBlock(TableFunctionInput &data, EarlyWakeLocalState &lstate, DataChunk &output) {
	constexpr idx_t HALF = ROWS_PER_CHUNK / 2;
	auto first = lstate.chunk.GetIndex() * ROWS_PER_CHUNK;
	if (!lstate.woken) {
		lstate.woken = true;
		data.interrupt_state->Callback();
		WriteRows(output, first, HALF);
		return;
	}
	if (!lstate.waker.joinable()) {
		lstate.ready = false;
		InterruptState state = *data.interrupt_state;
		auto &ready = lstate.ready;
		lstate.waker = std::thread([state, &ready]() {
			ready.store(true);
			state.Callback();
		});
		blocks_after_stale_wake++;
		data.async_result = AsyncResultType::BLOCKED;
		return;
	}
	if (!lstate.ready.load()) {
		spurious_runs++;
		data.async_result = AsyncResultType::BLOCKED;
		return;
	}
	lstate.waker.join();
	WriteRows(output, first + HALF, ROWS_PER_CHUNK - HALF);
	lstate.chunk = optional_idx();
}

//! Fires the callback of its task inline before it returns each claimed chunk
void EarlyWakeFunction(ClientContext &, TableFunctionInput &data, DataChunk &output) {
	auto &bind_data = data.bind_data->Cast<EarlyWakeBindData>();
	auto &gstate = data.global_state->Cast<EarlyWakeGlobalState>();
	auto &lstate = data.local_state->Cast<EarlyWakeLocalState>();
	if (!lstate.chunk.IsValid()) {
		auto chunk = gstate.next_chunk++;
		if (chunk >= bind_data.chunks) {
			return;
		}
		lstate.chunk = chunk;
		lstate.woken = false;
	}
	const bool can_block =
	    data.interrupt_state && data.results_execution_mode == AsyncResultsExecutionMode::TASK_EXECUTOR;
	if (can_block && bind_data.mode == WakeMode::STALE_THEN_BLOCK) {
		StaleThenBlock(data, lstate, output);
		return;
	}
	if (!lstate.woken && can_block) {
		lstate.woken = true;
		data.interrupt_state->Callback();
		if (bind_data.mode == WakeMode::TWICE_BEFORE_BLOCK) {
			data.interrupt_state->Callback();
		}
		if (bind_data.mode == WakeMode::BEFORE_ERROR) {
			throw InvalidInputException("early wake source failed");
		}
		if (bind_data.mode != WakeMode::WITHOUT_BLOCK) {
			early_wake_blocks++;
			data.async_result = AsyncResultType::BLOCKED;
			return;
		}
	}
	WriteRows(output, lstate.chunk.GetIndex() * ROWS_PER_CHUNK, ROWS_PER_CHUNK);
	lstate.chunk = optional_idx();
}

//! An in-memory database with the early_wake_source(mode, chunks) table function
struct EarlyWakeFixture {
	EarlyWakeFixture() : db(nullptr), con(db) {
		ExtensionLoader loader(*db.instance, "early_wake_test");
		TableFunction function("early_wake_source", {LogicalType::VARCHAR, LogicalType::BIGINT}, EarlyWakeFunction,
		                       EarlyWakeBind, EarlyWakeInitGlobal, EarlyWakeInitLocal);
		loader.RegisterFunction(function);
	}

	DuckDB db;
	Connection con;
};

vector<idx_t> ThreadCounts() {
#ifdef DUCKDB_NO_THREADS
	return {1};
#else
	return {1, 4};
#endif
}

//! Runs the query on its own thread, and fails the test if it does not finish in time
unique_ptr<QueryResult> QueryWithTimeout(const shared_ptr<EarlyWakeFixture> &fixture, const string &sql) {
	std::packaged_task<unique_ptr<QueryResult>()> query([fixture, sql]() { return fixture->con.Query(sql); });
	auto result = query.get_future();
	std::thread runner(std::move(query));
	if (result.wait_for(QUERY_TIMEOUT) != std::future_status::ready) {
		fixture->con.Interrupt();
		// a task stuck in the scheduler ignores the interrupt, so its thread keeps the database alive
		runner.detach();
		FAIL("query did not finish within " << QUERY_TIMEOUT.count() << " s: " << sql);
	}
	runner.join();
	return result.get();
}

//! Reads every chunk of the source in the given mode, and checks the rows
void RequireAllRows(const shared_ptr<EarlyWakeFixture> &fixture, const string &mode) {
	const auto rows = NumericCast<int64_t>(CHUNKS * ROWS_PER_CHUNK);
	auto result = QueryWithTimeout(fixture, "SELECT count(*), sum(i)::BIGINT FROM early_wake_source('" + mode + "', " +
	                                            to_string(CHUNKS) + ")");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == rows);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == rows * (rows - 1) / 2);
}

} // namespace

TEST_CASE("A task woken before it is descheduled runs again", "[api][scheduler]") {
	auto fixture = make_shared_ptr<EarlyWakeFixture>();
	for (auto threads : ThreadCounts()) {
		REQUIRE_NO_FAIL(fixture->con.Query("SET threads=" + to_string(threads)));
		for (string mode : {"before_block", "twice_before_block"}) {
			INFO("threads=" << threads << " mode=" << mode);
			early_wake_blocks = 0;
			RequireAllRows(fixture, mode);
			// every chunk blocked once, so every chunk went through a wake that came first
			REQUIRE(early_wake_blocks.load() == CHUNKS);
		}
	}
}

TEST_CASE("The early wake of a task that does not block again is dropped with the task", "[api][scheduler]") {
	auto fixture = make_shared_ptr<EarlyWakeFixture>();
	for (auto threads : ThreadCounts()) {
		INFO("threads=" << threads);
		REQUIRE_NO_FAIL(fixture->con.Query("SET threads=" + to_string(threads)));
		RequireAllRows(fixture, "without_block");
		// the executor of the connection runs the next query with no wake left from the last one
		RequireAllRows(fixture, "before_block");
	}
}

TEST_CASE("A task woken while it runs blocks later until another thread wakes it", "[api][scheduler]") {
	auto fixture = make_shared_ptr<EarlyWakeFixture>();
	for (auto threads : ThreadCounts()) {
		INFO("threads=" << threads);
		REQUIRE_NO_FAIL(fixture->con.Query("SET threads=" + to_string(threads)));
		blocks_after_stale_wake = 0;
		spurious_runs = 0;
		RequireAllRows(fixture, "stale_then_block");
		// every chunk blocked for real after a wake its task got while it ran
		REQUIRE(blocks_after_stale_wake.load() == CHUNKS);
		// that wake runs the blocked task again at most once
		REQUIRE(spurious_runs.load() <= CHUNKS);
	}
}

TEST_CASE("The early wake of a task that fails does not keep the task alive", "[api][scheduler]") {
	auto fixture = make_shared_ptr<EarlyWakeFixture>();
	for (auto threads : ThreadCounts()) {
		INFO("threads=" << threads);
		REQUIRE_NO_FAIL(fixture->con.Query("SET threads=" + to_string(threads)));
		// the failure cancels the query, which waits until every task of the executor is destroyed
		auto result = QueryWithTimeout(fixture, "SELECT count(*) FROM early_wake_source('before_error', " +
		                                            to_string(CHUNKS) + ")");
		REQUIRE_FAIL(result);
		REQUIRE(StringUtil::Contains(result->GetError(), "early wake source failed"));
		RequireAllRows(fixture, "before_block");
	}
}
