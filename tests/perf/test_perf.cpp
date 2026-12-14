// The ODBC leg of the perf comparison: uniorm's own paths against driver
// calls made by hand, on the server UNIORM_IT_DSN names.
//
// The target, user and password come from UNIORM_IT_DSN / UNIORM_IT_USER /
// UNIORM_IT_PWD and the row count from UNIORM_PERF_ROWS (default 10000). Any
// piece missing, or a server that does not answer, returns 77, which ctest
// reads as a skip. What the two halves share -- the entity, the timers, the
// uniorm cases and the table that pairs the numbers -- is in perf_common;
// perf_odbc_raw.cpp holds this leg's native half.

#include "perf_common.hpp"

// perf_odbc_raw.cpp
std::vector<uniorm::perf::bench_result> run_raw_benchmarks(
  uniorm::perf::leg_face const& face, std::size_t rows);

int main() {
  return uniorm::perf::run_leg("odbc", run_raw_benchmarks);
}
