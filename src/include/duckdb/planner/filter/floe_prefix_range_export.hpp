//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/filter/floe_prefix_range_export.hpp
//
// Floe: how a scan outside DuckDB reads a PrefixRangeFilter. Not part of upstream DuckDB.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {

//! A PrefixRangeFilter as a scan outside DuckDB reads it: its bounds and its bitmap. The words are the filter's own,
//! not a copy, and valid while the filter lives: the join that built it owns it, so a scan copies what it keeps.
//! The words are final only after the last MergeBuildState, which has already happened for a filter obtained
//! through a pushed PrefixRangeFunctionData.
struct FloePrefixRangeExport {
	//! The build keys' bounds, in the join key's type: the scanned column's only when the filter's input is the
	//! column itself, not a cast of it. The whole string for VARCHAR.
	Value min;
	Value max;
	//! word_count words; bit i of the bitmap is bit (i & 63) of words[i >> 6]. Bits past (span >> shift) are zero.
	const uint64_t *words = nullptr;
	idx_t word_count = 0;
	//! The largest key less the smallest, both as C converts them: C(k) is k's integer value (a DATE's days) cast to
	//! the unsigned type of its width, and for a VARCHAR key the big-endian integer of its first 4 bytes, zero-padded.
	uint64_t span = 0;
	//! One bit covers 2^shift keys: key k maps to bit ((C(k) - C(min)) >> shift), wrapping at C's width
	//! (min = INT64_MIN with span = UINT64_MAX is a valid export). For VARCHAR the origin is C(min), not the string.
	idx_t shift = 0;
};

} // namespace duckdb
