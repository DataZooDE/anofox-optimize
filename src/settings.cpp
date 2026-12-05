#include "settings.hpp"

#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <cmath>

namespace duckdb {

namespace {

double ParseTimeLimit(const Value &v) {
	if (v.IsNull()) {
		throw InvalidInputException("%s cannot be NULL — give seconds such as %g", TIME_LIMIT_SETTING,
		                            TIME_LIMIT_DEFAULT);
	}
	const double s = v.GetValue<double>();
	if (!std::isfinite(s) || s <= 0) {
		throw InvalidInputException("%s must be a finite number of seconds > 0, got %s — an unlimited solve could "
		                            "hang the query",
		                            TIME_LIMIT_SETTING, v.ToString());
	}
	return s;
}

double ParseMipGap(const Value &v) {
	if (v.IsNull()) {
		throw InvalidInputException("%s cannot be NULL — give a relative gap such as 0.0 or 0.01", MIP_GAP_SETTING);
	}
	const double g = v.GetValue<double>();
	if (!std::isfinite(g) || g < 0 || g >= 1) {
		throw InvalidInputException("%s must be in [0, 1), got %s — it is the relative gap at which a MIP stops",
		                            MIP_GAP_SETTING, v.ToString());
	}
	return g;
}

void OnTimeLimit(ClientContext &, SetScope, Value &parameter) {
	ParseTimeLimit(parameter);
}

void OnMipGap(ClientContext &, SetScope, Value &parameter) {
	ParseMipGap(parameter);
}

double Read(ClientContext &context, const char *name, double fallback, double (*parse)(const Value &)) {
	Value value;
	if (duckdb_compat::TryGetContextSetting(context, name, value) && !value.IsNull()) {
		return parse(value);
	}
	return fallback;
}

} // namespace

void RegisterSolverSettings(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption(TIME_LIMIT_SETTING,
	                          "Seconds each LP/MIP solve may take (default 10, or 5 in DuckDB-Wasm). A solve that "
	                          "hits it returns its best answer so far with guarantee 'feasible' and the proven gap, "
	                          "and that answer can differ between machines.",
	                          LogicalType::DOUBLE, Value::DOUBLE(TIME_LIMIT_DEFAULT), OnTimeLimit);
	config.AddExtensionOption(MIP_GAP_SETTING,
	                          "Relative gap at which a MIP solve stops, in [0, 1) (default 0: prove optimality). A "
	                          "positive gap turns guarantee 'exact' into 'feasible' whenever the gap is not closed.",
	                          LogicalType::DOUBLE, Value::DOUBLE(MIP_GAP_DEFAULT), OnMipGap);
}

solver::SolveOptions ReadSolveOptions(ClientContext &context, int64_t max_columns) {
	solver::SolveOptions o;
	o.time_limit = Read(context, TIME_LIMIT_SETTING, TIME_LIMIT_DEFAULT, ParseTimeLimit);
	o.mip_gap = Read(context, MIP_GAP_SETTING, MIP_GAP_DEFAULT, ParseMipGap);
	o.max_columns = max_columns;
	return o;
}

} // namespace duckdb
