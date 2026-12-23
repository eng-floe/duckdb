#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/aggregate_hashtable.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/logical_operator.hpp"

#if !defined(_WIN32) && INTPTR_MAX == INT64_MAX
#include <sys/mman.h>

namespace duckdb {

//! Never reuses an offset, and places allocations in one of two adjacent windows of MAX_GID_COUNT bytes. A state
//! pointer with the high bits of the wrong window then hits zeroed memory that nobody owns, so updates go missing.
struct TwoWindowMemory {
	static constexpr idx_t WINDOW = ClusteredAggr::MAX_GID_COUNT;

	TwoWindowMemory() {
		mapping = mmap(nullptr, 3 * WINDOW, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		REQUIRE(mapping != MAP_FAILED);
		base = AlignValue<idx_t, WINDOW>(CastPointerToValue(mapping));
	}
	~TwoWindowMemory() {
		munmap(mapping, 3 * WINDOW);
	}

	void *mapping;
	idx_t base;
	atomic<idx_t> offset {0};
	atomic<bool> second_window {false};
};

struct TwoWindowAllocatorData : public PrivateAllocatorData {
	explicit TwoWindowAllocatorData(TwoWindowMemory &memory_p) : memory(memory_p) {
	}
	TwoWindowMemory &memory;
};

static data_ptr_t TwoWindowAllocate(PrivateAllocatorData *data, idx_t size) {
	auto &memory = static_cast<TwoWindowAllocatorData *>(data)->memory;
	const auto offset = memory.offset.fetch_add(AlignValue<idx_t, 64>(size));
	return reinterpret_cast<data_ptr_t>(memory.base + (memory.second_window ? TwoWindowMemory::WINDOW : 0) + offset);
}

static void TwoWindowFree(PrivateAllocatorData *, data_ptr_t, idx_t) {
}

static data_ptr_t TwoWindowReallocate(PrivateAllocatorData *data, data_ptr_t pointer, idx_t old_size, idx_t size) {
	auto result = TwoWindowAllocate(data, size);
	memcpy(result, pointer, MinValue(old_size, size));
	return result;
}

TEST_CASE("A constant chunk keeps a dictionary's state addresses", "[aggregate_dictionary_state]") {
	if (STANDARD_VECTOR_SIZE < 4) {
		// A chunk has to hold all four dictionary entries
		return;
	}
	// The second dictionary chunk has either only known entries, or also one whose group lands next to the constant's
	const bool with_new_entry = GENERATE(false, true);
	CAPTURE(with_new_entry);

	TwoWindowMemory memory;
	DBConfig config;
	config.allocator = make_uniq<Allocator>(TwoWindowAllocate, TwoWindowFree, TwoWindowReallocate,
	                                        make_uniq<TwoWindowAllocatorData>(memory));
	DuckDB db(nullptr, &config);
	Connection con(db);

	// Clustered updates need two aggregates that support them
	auto plan = con.ExtractPlan("SELECT count(*), max(i) FROM range(10) t(i) GROUP BY i % 3");
	optional_ptr<LogicalOperator> aggr = plan.get();
	while (aggr->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		aggr = aggr->children[0].get();
	}
	vector<BoundAggregateExpression *> aggregates;
	for (auto &expr : aggr->expressions) {
		aggregates.push_back(&expr->Cast<BoundAggregateExpression>());
	}
	REQUIRE(aggregates.size() == 2);
	const vector<LogicalType> types {LogicalType::BIGINT};
	// Debug builds check the result columns against the payload types
	const vector<LogicalType> payload_types {LogicalType::BIGINT, LogicalType::BIGINT};
	GroupedAggregateHashTable ht(*con.context, Allocator::DefaultAllocator(), types, payload_types, aggregates);
	const unsafe_vector<idx_t> filter {0, 1};

	DataChunk groups;
	groups.Initialize(Allocator::DefaultAllocator(), types);
	DataChunk payload;
	payload.Initialize(Allocator::DefaultAllocator(), types);
	payload.data[0].Reference(Value::BIGINT(1), count_t(STANDARD_VECTOR_SIZE));
	payload.CheckCardinality(STANDARD_VECTOR_SIZE);

	constexpr idx_t dictionary_size = 4;
	auto dictionary = DictionaryVector::CreateReusableDictionary(types[0], dictionary_size);
	{
		auto writer = FlatVector::Writer<int64_t>(dictionary->data, dictionary_size);
		for (idx_t i = 0; i < dictionary_size; i++) {
			writer.WriteValue(NumericCast<int64_t>(i));
		}
	}
	// Adds one chunk with 'entries' equally long runs, one per dictionary entry
	auto add_dictionary_chunk = [&](idx_t entries) {
		SelectionVector selection(STANDARD_VECTOR_SIZE);
		for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
			selection.set_index(i, i * entries / STANDARD_VECTOR_SIZE);
		}
		groups.data[0].Dictionary(dictionary, selection, STANDARD_VECTOR_SIZE);
		groups.CheckCardinality(STANDARD_VECTOR_SIZE);
		ht.AddChunk(groups, payload, filter);
	};
	add_dictionary_chunk(2);

	// Fill up the current row block, so that the next groups come from the second window
	memory.second_window = true;
	Vector addresses(LogicalType::POINTER);
	for (idx_t rows = 0; rows * ht.GetLayout().GetRowWidth() < 2 * DEFAULT_BLOCK_ALLOC_SIZE;
	     rows += STANDARD_VECTOR_SIZE) {
		groups.Reset();
		{
			auto writer = FlatVector::Writer<int64_t>(groups.data[0], STANDARD_VECTOR_SIZE);
			for (idx_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
				writer.WriteValue(NumericCast<int64_t>(1000 + rows + i));
			}
		}
		groups.CheckCardinality(STANDARD_VECTOR_SIZE);
		ht.FindOrCreateGroups(groups, addresses);
	}

	groups.data[0].Reference(Value::BIGINT(-1), count_t(STANDARD_VECTOR_SIZE));
	groups.CheckCardinality(STANDARD_VECTOR_SIZE);
	ht.AddChunk(groups, payload, filter);

	add_dictionary_chunk(with_new_entry ? 4 : 2);

	groups.Reset();
	{
		auto writer = FlatVector::Writer<int64_t>(groups.data[0], 3);
		for (int64_t group : {0, 1, -1}) {
			writer.WriteValue(group);
		}
	}
	groups.CheckCardinality(3);
	DataChunk result;
	result.Initialize(Allocator::DefaultAllocator(), payload_types);
	ht.FetchAggregates(groups, result);
	const auto rows_per_entry = STANDARD_VECTOR_SIZE / 2 + STANDARD_VECTOR_SIZE / (with_new_entry ? 4 : 2);
	REQUIRE(result.GetValue(0, 0) == Value::BIGINT(NumericCast<int64_t>(rows_per_entry)));
	REQUIRE(result.GetValue(0, 1) == Value::BIGINT(NumericCast<int64_t>(rows_per_entry)));
	REQUIRE(result.GetValue(0, 2) == Value::BIGINT(STANDARD_VECTOR_SIZE));
}

} // namespace duckdb
#endif
