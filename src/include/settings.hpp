#pragma once

// Solver options (#37), as DuckDB settings rather than per-call arguments, so
// that every member of a family keeps one signature (AGENTS.md):
//   SET anofox_optimize_time_limit = 10;   -- seconds per solve, > 0
//   SET anofox_optimize_mip_gap = 0.0;     -- relative gap that ends a MIP, [0, 1)
// A solve that hits the time limit returns its incumbent as guarantee
// 'feasible' with the proven bound and gap, never as 'exact'.

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "solver/highs_model.hpp"

namespace duckdb {

constexpr const char *TIME_LIMIT_SETTING = "anofox_optimize_time_limit";
constexpr const char *MIP_GAP_SETTING = "anofox_optimize_mip_gap";
#ifdef __EMSCRIPTEN__
constexpr double TIME_LIMIT_DEFAULT = 5.0;
#else
constexpr double TIME_LIMIT_DEFAULT = 10.0;
#endif
constexpr double MIP_GAP_DEFAULT = 0.0;

void RegisterSolverSettings(ExtensionLoader &loader);

//! The session's solver options; `max_columns` is the calling family's cap.
solver::SolveOptions ReadSolveOptions(ClientContext &context, int64_t max_columns);

} // namespace duckdb
