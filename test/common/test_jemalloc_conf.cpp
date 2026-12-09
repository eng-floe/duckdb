#include "catch.hpp"

#ifdef DUCKDB_ENABLE_JEMALLOC
#include "jemalloc/jemalloc.h"

#include <cstdlib>
#include <sys/types.h>

template <class T>
static T ReadJemallocOption(const char *name) {
	T result {};
	size_t len = sizeof(T);
	REQUIRE(duckdb_je_mallctl(name, &result, &len, nullptr, 0) == 0);
	return result;
}

TEST_CASE("jemalloc runs with DuckDB's conf", "[api]") {
	if (std::getenv("DUCKDB_JE_MALLOC_CONF")) {
		// the environment's conf overrides DuckDB's
		return;
	}
	REQUIRE(ReadJemallocOption<size_t>("opt.oversize_threshold") == 268435456);
	REQUIRE(ReadJemallocOption<ssize_t>("opt.dirty_decay_ms") == DUCKDB_JEMALLOC_DECAY * 1000);
	REQUIRE(ReadJemallocOption<ssize_t>("opt.muzzy_decay_ms") == 0);
}
#endif
