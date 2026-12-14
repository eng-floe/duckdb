//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/floe/floe_filter_pushdown.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

namespace duckdb {

class ClientContext;
class Expression;

//! Floe's additions to DuckDB's filter pushdown.
namespace floe_pushdown {

//! Whether a filter may move down the plan: not when it can throw, unless allow_throwing_filter_pushdown is set.
bool CanPushDown(ClientContext &context, const Expression &filter);

} // namespace floe_pushdown
} // namespace duckdb
