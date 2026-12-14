// The Oracle leg of the perf comparison: uniorm's own paths against OCI calls
// made by hand, both against the server UNIORM_IT_DSN names.
//
// The target, user and password come from UNIORM_IT_DSN / UNIORM_IT_USER /
// UNIORM_IT_PWD, the row count from UNIORM_PERF_ROWS (default 10000), and the
// DSN is an Oracle connect string in its own grammar. Any piece missing, or a
// server that does not answer, returns 77, which ctest reads as a skip. The
// core dlopens the plugin by scheme, so this target links nothing but the
// core; perf_oracle_raw.cpp is the half that names OCI.

#include "perf_common.hpp"

// perf_oracle_raw.cpp
std::vector<uniorm::perf::bench_result> run_raw_benchmarks(
  uniorm::perf::leg_face const& face, std::size_t rows);

int main() {
  return uniorm::perf::run_leg("oracle", run_raw_benchmarks);
}
