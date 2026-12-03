//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/scalar/statistics_function.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

//! Whether the statistics callback switched the function to its faster version
struct StatisticsFunctionBindData : public FunctionData {
	bool uses_statistics_function = false;

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<StatisticsFunctionBindData>();
		result->uses_statistics_function = uses_statistics_function;
		return std::move(result);
	}

	//! Both versions compute the same results, so an index on the expression still matches it
	bool Equals(const FunctionData &other) const override {
		return true;
	}
};

//! The faster function a statistics callback chooses, recorded in the bind data so a serialized plan applies the same
//! choice instead of binding the function again. GET_FUNCTION returns that function for the bound function.
template <scalar_function_t (*GET_FUNCTION)(const BoundScalarFunction &function)>
struct StatisticsFunction {
	//! Called by the statistics callback once the statistics prove the faster function is safe
	static void Use(FunctionStatisticsInput &input) {
		auto &function = input.expr.FunctionMutable();
		function.SetFunctionCallback(GET_FUNCTION(function));
		if (input.bind_data) {
			input.bind_data->Cast<StatisticsFunctionBindData>().uses_statistics_function = true;
		}
	}

	static unique_ptr<FunctionData> Bind(BindScalarFunctionInput &input) {
		return make_uniq<StatisticsFunctionBindData>();
	}

	//! Runs the function's own bind, which must return no bind data, first
	template <bind_scalar_function_t BIND>
	static unique_ptr<FunctionData> BindAfter(BindScalarFunctionInput &input) {
		auto bind_data = BIND(input);
		D_ASSERT(!bind_data);
		return Bind(input);
	}

	static void Serialize(Serializer &serializer, const optional_ptr<FunctionData> bind_data,
	                      const BoundScalarFunction &function) {
		auto uses_statistics_function =
		    bind_data && bind_data->Cast<StatisticsFunctionBindData>().uses_statistics_function;
		serializer.WritePropertyWithDefault(100, "uses_statistics_function", uses_statistics_function, false);
	}

	static unique_ptr<StatisticsFunctionBindData> Restore(Deserializer &deserializer, BoundScalarFunction &function) {
		auto result = make_uniq<StatisticsFunctionBindData>();
		result->uses_statistics_function =
		    deserializer.ReadPropertyWithExplicitDefault<bool>(100, "uses_statistics_function", false);
		if (result->uses_statistics_function) {
			function.SetFunctionCallback(GET_FUNCTION(function));
		}
		return result;
	}

	static unique_ptr<FunctionData> Deserialize(Deserializer &deserializer, BoundScalarFunction &function) {
		return Restore(deserializer, function);
	}

	//! For a function without a bind of its own
	static void Register(ScalarFunction &function) {
		function.SetBindCallback(Bind);
		function.SetSerializeCallback(Serialize);
		function.SetDeserializeCallback(Deserialize);
	}

	//! For a function whose bind returns no bind data
	template <bind_scalar_function_t BIND>
	static void Register(ScalarFunction &function) {
		D_ASSERT(function.GetBindCallback() == BIND);
		function.SetBindCallback(BindAfter<BIND>);
		function.SetSerializeCallback(Serialize);
		function.SetDeserializeCallback(Deserialize);
	}
};

} // namespace duckdb
