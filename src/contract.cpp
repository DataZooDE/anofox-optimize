// contract.cpp — the anofox integration contract
//
// anofox-visualization plots any table that follows the contract's long-form
// schemas (anofox-visualization docs/plans/integration-contract.md, v1). This
// module adds optimize's producers and the contract's discovery surface:
//
//   pack_by(data, item_col, size_col, capacity [, group_col, algorithms])        -> assignment
//   wave_by(data, item_col, size_col, priority_col, capacity [, group_col, algorithms])
//                                                                                -> assignment
//   schedule_by(data, job_col, processing_col, due_col, priority_col
//               [, setup_data, group_col, algorithms])                           -> schedule
//   knapsack_by(data, item_col, value_col, weight_col, capacity [, …])           -> selection
//   sequence_by(data, item_col, setup_data [, …])                                -> sequence
//   assortment_by / assortment_recapture_by(data, item_col, margin_col, demand_col,
//                                           substitution_data, shelf [, …])      -> selection
//   portfolio_by(data, item_col, return_col, covariance_data, max_holdings, weight_cap [, …])
//                                                                                -> weights
//   <family>_objectives_by (the same arguments as <family>_by)                   -> summary
//   anofox_contract_version()                                                    -> '1'
//
// The producers are table macros over the caller's rows, each as anofox_optimize_* and opt_*. `data` is a
// table name or a '(SELECT …)' string and the column arguments are column names, quoted before they are
// interpolated into the query() text. Each group's rows become the solver's lists in item order, every
// algorithm named in `algorithms` solves them (model_id = the algorithm), and the answer comes back one row
// per item. A matrix (setups, substitution, covariance) comes as a pairs table (from_id, to_id, value). The
// solvers themselves stay as they are: a family keeps one signature.
//
// Discovery: every function this extension registers is tagged anofox.family = 'optimize' in
// duckdb_functions(); the producers of a contract schema also carry anofox.contract = '2' and
// anofox.output = <schema>.
//
// Plan: docs/ANOFOX_CONTRACT_PLAN.md.

#include "contract.hpp"
#include "contract_core.hpp"
#include "table_macro.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb_compat.hpp"

#include <string>
#include <vector>

namespace duckdb {

namespace {

constexpr const char *ANOFOX_CONTRACT_VERSION = "1";

constexpr CatalogType FUNCTION_CATALOG_TYPES[] = {
    CatalogType::SCALAR_FUNCTION_ENTRY, CatalogType::AGGREGATE_FUNCTION_ENTRY, CatalogType::TABLE_FUNCTION_ENTRY,
    CatalogType::MACRO_ENTRY, CatalogType::TABLE_MACRO_ENTRY};

// A catalog entry's name: a string member before DuckDB 2.0, GetName() from 2.0 on.
template <class T>
auto EntryName(T &x, int) -> decltype(x.GetName()) {
	return x.GetName();
}
template <class T>
auto EntryName(T &x, long) -> decltype((x.name)) {
	return x.name;
}
template <class T>
std::string NameOf(T &x) {
	return static_cast<const std::string &>(EntryName(x, 0));
}

SchemaCatalogEntry &SystemMainSchema(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	return Catalog::GetSystemCatalog(db).GetSchema(CatalogTransaction::GetSystemTransaction(db), DEFAULT_SCHEMA);
}

using namespace contract; // NOLINT: the helpers this file's families are written in

// The schedule along each solver order: job _k (1-based) at _pos, its setup from the previous job (_prev, 0
// = the start), and its end, the running sum of setups and processing times.
constexpr const char *SCHEDULE_GANTT =
    "), _o AS (SELECT _g, model_id, _keys, _ps, _dues, _ws, _m, _n, _r, unnest(_r.\"order\")::BIGINT AS _k, "
    "generate_subscripts(_r.\"order\", 1)::BIGINT AS _pos FROM _sol), "
    "_o2 AS (SELECT *, lag(_k, 1, 0) OVER (PARTITION BY _g, model_id ORDER BY _pos) AS _prev FROM _o), "
    "_gantt AS (SELECT *, _m[_prev * (_n + 1) + _k + 1] AS _su, _ps[_k] AS _pk, "
    "sum(_m[_prev * (_n + 1) + _k + 1] + _ps[_k]) OVER (PARTITION BY _g, model_id ORDER BY _pos "
    "ROWS UNBOUNDED PRECEDING) AS _end FROM _o2) ";

// A sequence is an open path: the first item has no setup, each next one the setup from the item before.
constexpr const char *SEQUENCE_PATH =
    "), _o AS (SELECT _g, model_id, _keys, _m, _n, _r, unnest(_r.\"order\")::BIGINT AS _k, "
    "generate_subscripts(_r.\"order\", 1)::BIGINT AS _pos FROM _sol), "
    "_o2 AS (SELECT *, coalesce(_m[(lag(_k) OVER (PARTITION BY _g, model_id ORDER BY _pos) - 1) * _n + _k], 0) "
    "AS _su FROM _o) ";

// The certificate (#38): every long form carries the solver's guarantee, bound and gap right before row_order,
// and every summary reports them as the metrics bound, gap and proven_optimal (1.0 when guarantee = 'exact').
constexpr const char *CERT_IN = ", _r.guarantee AS guarantee, _r.bound AS bound, _r.gap AS gap";
constexpr const char *CERT_OUT = "guarantee, bound, gap, ";
const std::string CERT_NAMES = ", 'bound', 'gap', 'proven_optimal'";
const std::string CERT_VALUES = ", _r.bound, _r.gap, CASE WHEN _r.guarantee = 'exact' THEN 1.0 ELSE 0.0 END";
const std::string CERT_NOTE = " The last columns before row_order, guarantee, bound and gap, are the solver's certificate "
                              "for that algorithm (the same on each of its rows): see the scalar members.";
const std::string CERT_METRICS = " bound, gap (NULL when no bound is known) and proven_optimal (1.0 when the "
                                 "guarantee is 'exact', else 0.0) are the solver's certificate.";

// ── the families ─────────────────────────────────────────────────────────────

const char *const PACK_PARAMETERS[] = {"data", "item_col", "size_col", "capacity", nullptr};
const char *const WAVE_PARAMETERS[] = {"data", "item_col", "size_col", "priority_col", "capacity", nullptr};
const char *const SCHEDULE_PARAMETERS[] = {"data", "job_col", "processing_col", "due_col", "priority_col", nullptr};
const char *const KNAPSACK_PARAMETERS[] = {"data", "item_col", "value_col", "weight_col", "capacity", nullptr};
const char *const SEQUENCE_PARAMETERS[] = {"data", "item_col", "setup_data", nullptr};
const char *const ASSORTMENT_PARAMETERS[] = {"data",       "item_col",          "margin_col", "demand_col",
                                             "substitution_data", "shelf", nullptr};
const char *const PORTFOLIO_PARAMETERS[] = {"data",         "item_col",   "return_col", "covariance_data",
                                            "max_holdings", "weight_cap", nullptr};
const char *const SCHEDULE_DEFAULTS[] = {"setup_data=NULL", "group_col=NULL", "algorithms=['best_of']", nullptr};


Family Assortment(const char *name, const char *model) {
	const std::string family = name;
	return {name,
	        {"best_of", "greedy_marginal", "local_search", "top_margin"},
	        ASSORTMENT_PARAMETERS,
	        GROUP_DEFAULTS,
	        {"data", "item_col", "margin_col", "demand_col", "substitution_data", "shelf", "group_col", "algorithms"},
	        {"item_col", "item", true, {{"margin_col", "_margins"}, {"demand_col", "_demands"}}, Pairs::PLAIN,
	         "substitution_data"},
	        "SELECT s.*, m._m, '{a}' AS model_id, anofox_optimize_" + family +
	            "_{a}(s._margins, s._demands, m._m, {i:shelf}) AS _r FROM _s s JOIN _mx m ON s._g IS NOT DISTINCT FROM m._g",
	        std::string(") SELECT {gout}model_id, item, margin, demand, listed, ") + CERT_OUT +
	            "row_number() OVER (ORDER BY _g, model_id, item) "
	            "AS row_order FROM (SELECT _g, model_id, unnest(_keys) AS item, unnest(_margins) AS margin, "
	            "unnest(_demands) AS demand, unnest(_r.listed) AS listed" +
	            CERT_IN + " FROM _sol) ORDER BY row_order",
	        ") " + Objectives("'captured_margin', 'items_listed'" + CERT_NAMES,
	                          "_r.captured_margin, len([x FOR x IN _r.listed IF x])::DOUBLE" + CERT_VALUES, "_sol"),
	        "selection",
	        "Table macro: the shelf as one row per product{schema}: the group column, model_id (the algorithm), "
	        "item, margin, demand, listed, guarantee, bound, gap. " +
	            std::string(model) +
	            " substitution_data is a table or '(SELECT ...)' with columns from_id, to_id, value: the fraction of "
	            "from_id's demand that moves to to_id." + GROUP_NOTE + CERT_NOTE,
	        "Table macro: the objectives of " + family +
	            "_* per group and algorithm{schema}: the group column, "
	            "model_id (the algorithm), metric (bound, captured_margin, gap, items_listed, proven_optimal), value, "
	            "conf_low, conf_high." + CERT_METRICS + " Same arguments as " +
	            family + "_by.",
	        "SELECT * FROM opt_" + family +
	            "_by('products', 'sku', 'margin', 'demand', 'substitution', 24, algorithms := ['top_margin', "
	            "'best_of']);",
	        "SELECT * FROM opt_" + family + "_objectives_by('products', 'sku', 'margin', 'demand', 'substitution', 24);",
	        "selection"};
}

vector<Family> Families() {
	vector<Family> families = {
	    {"pack",
	     {"best_fit_decreasing", "best_of", "bin_completion", "first_fit_decreasing", "local_search", "next_fit",
	      "worst_fit_decreasing"},
	     PACK_PARAMETERS,
	     GROUP_DEFAULTS,
	     {"data", "item_col", "size_col", "capacity", "group_col", "algorithms"},
	     {"item_col", "item", false, {{"size_col", "_sizes"}}, Pairs::NONE, nullptr},
	     "SELECT *, '{a}' AS model_id, anofox_optimize_pack_{a}(_sizes, {n:capacity}) AS _r FROM _s",
	     std::string(") SELECT {gout}model_id, bin, item, size, capacity, ") + CERT_OUT +
	         "row_number() OVER (ORDER BY _g, model_id, bin, item) "
	         "AS row_order FROM (SELECT _g, model_id, unnest(_r.assignment)::BIGINT AS bin, unnest(_keys) AS item, "
	         "unnest(_sizes) AS size, {n:capacity} AS capacity" +
	         CERT_IN + " FROM _sol) ORDER BY row_order",
	     ") " + Objectives("'bins_used'" + CERT_NAMES, "_r.bins_used::DOUBLE" + CERT_VALUES, "_sol"),
	     "assignment",
	     "Table macro: bin packing as one row per item{schema}: the group column, model_id (the algorithm), bin "
	     "(1-based), item, size, capacity, guarantee, bound, gap. Each group "
	     "of data is one instance, packed by every pack_* algorithm in algorithms (default ['best_of']). data is a "
	     "table name or a '(SELECT ...)' string; the column arguments are column names. A bin fits when its "
	     "sizes, summed in item_col order in doubles, are at most the capacity." + CERT_NOTE,
	     "Table macro: the objective of bin packing per group and algorithm{schema}: the group column, model_id (the "
	     "algorithm), metric (bins_used, bound, gap, proven_optimal), value, conf_low, "
	     "conf_high." + CERT_METRICS + " bound is the L1 lower bound on bins_used. Same arguments as pack_by.",
	     "SELECT * FROM opt_pack_by('cartons', 'carton', 'size', 10.0, algorithms := ['first_fit_decreasing', "
	     "'bin_completion']);",
	     "SELECT * FROM opt_pack_objectives_by('cartons', 'carton', 'size', 10.0, group_col := 'site');",
	     "packing"},
	    {"wave",
	     {"as_given", "best_of", "fewest_waves", "priority_density", "priority_first"},
	     WAVE_PARAMETERS,
	     GROUP_DEFAULTS,
	     {"data", "item_col", "size_col", "priority_col", "capacity", "group_col", "algorithms"},
	     {"item_col", "item", false, {{"size_col", "_sizes"}, {"priority_col", "_prios"}}, Pairs::NONE, nullptr},
	     "SELECT *, '{a}' AS model_id, anofox_optimize_wave_{a}(_sizes, _prios, {n:capacity}) AS _r FROM _s",
	     std::string(") SELECT {gout}model_id, wave, item, size, capacity, priority, ") + CERT_OUT +
	         "row_number() OVER (ORDER BY _g, model_id, "
	         "wave, item) AS row_order FROM (SELECT _g, model_id, unnest(_r.wave)::BIGINT AS wave, unnest(_keys) AS item, "
	         "unnest(_sizes) AS size, {n:capacity} AS capacity, unnest(_prios) AS priority" +
	         CERT_IN + " FROM _sol) ORDER BY row_order",
	     ") " + Objectives("'avg_weighted_wave', 'waves_used'" + CERT_NAMES,
	                       "_r.avg_weighted_wave, coalesce(list_max(_r.wave), 0)::DOUBLE" + CERT_VALUES, "_sol"),
	     "assignment",
	     "Table macro: pick-wave batching as one row per order{schema}: the group column, model_id (the algorithm), "
	     "wave (1-based), item, size, "
	     "capacity, priority, guarantee, bound, gap. Each group of data is one instance, batched by every wave_* algorithm in algorithms "
	     "(default ['best_of']). data is a table name or a '(SELECT ...)' string; the column arguments are column "
	     "names. A wave fits when its sizes, summed in item_col order in doubles, are at most the capacity." + CERT_NOTE,
	     "Table macro: the objectives of pick-wave batching per group and algorithm{schema}: the group column, "
	     "model_id (the algorithm), metric (avg_weighted_wave, bound, gap, proven_optimal, "
	     "waves_used), value, conf_low, conf_high." + CERT_METRICS + " bound is a lower bound on avg_weighted_wave. "
	     "Same arguments as wave_by.",
	     "SELECT * FROM opt_wave_by('orders', 'order_id', 'lines', 'priority', 40.0);",
	     "SELECT * FROM opt_wave_objectives_by('orders', 'order_id', 'lines', 'priority', 40.0, "
	     "algorithms := ['as_given', 'best_of']);",
	     "batching"},
	    {"schedule",
	     {"atcs", "best_of", "edd", "exact", "local_search", "wspt"},
	     SCHEDULE_PARAMETERS,
	     SCHEDULE_DEFAULTS,
	     {"data", "job_col", "processing_col", "due_col", "priority_col", "setup_data", "group_col", "algorithms"},
	     {"job_col",
	      "job",
	      true,
	      {{"processing_col", "_ps"}, {"due_col", "_dues"}, {"priority_col", "_ws"}},
	      Pairs::WITH_START,
	      "setup_data"},
	     "SELECT s.*, m._m, '{a}' AS model_id, anofox_optimize_schedule_{a}(s._ps, s._dues, s._ws, m._m, s._n) AS _r "
	     "FROM _s s JOIN _mx m ON s._g IS NOT DISTINCT FROM m._g",
	     std::string(SCHEDULE_GANTT) +
	         "SELECT {gout}model_id, {res} AS resource, _keys[_k] AS task, _pos AS position, _end - _pk AS start, "
	         "_end AS \"end\", _su AS setup, _pk AS processing, _dues[_k] AS due, _ws[_k] AS priority, "
	         "greatest(_end - _dues[_k], 0) AS tardiness, CASE WHEN _end > _dues[_k] THEN 'late' ELSE 'on time' END "
	         "AS status, _r.guarantee AS guarantee, _r.bound AS bound, _r.gap AS gap, "
	         "row_number() OVER (ORDER BY _g, model_id, _pos) AS row_order FROM _gantt ORDER BY row_order",
	     std::string(SCHEDULE_GANTT) +
	         Objectives("'late_jobs', 'makespan', 'total_weighted_tardiness'" + CERT_NAMES, "_late, _mk, _twt" + CERT_VALUES,
	                    "(SELECT _g, model_id, count(*) FILTER (WHERE _end > _dues[_k])::DOUBLE AS _late, "
	                    "any_value(_r.makespan) AS _mk, any_value(_r.total_weighted_tardiness) AS _twt, any_value(_r) AS _r "
	                    "FROM _gantt GROUP BY _g, model_id)"),
	     "schedule",
	     "Table macro: single-machine scheduling as one row per job, a Gantt chart{schema}: the group column, "
	     "model_id (the algorithm), resource (the "
	     "group, else 'machine'), task (the job), position, start, end, setup, processing, due, priority, tardiness, "
	     "status ('on time' / 'late'), guarantee, bound, gap. A job's setup runs before it, so the last end is the makespan. Each group of "
	     "data is one machine, scheduled by every schedule_* algorithm in algorithms (default ['best_of']). "
	     "setup_data is a table or '(SELECT ...)' with columns from_id, to_id, value (from_id NULL: before the "
	     "first job); a missing pair costs 0. Job ids must be unique per group." + CERT_NOTE,
	     "Table macro: the objectives of single-machine scheduling per group and algorithm{schema}: the group "
	     "column, model_id (the algorithm), metric (bound, gap, late_jobs, makespan, proven_optimal, "
	     "total_weighted_tardiness), value, conf_low, conf_high." + CERT_METRICS + " bound is a lower bound on "
	     "total_weighted_tardiness. Same arguments as schedule_by.",
	     "SELECT * FROM opt_schedule_by('jobs', 'job', 'minutes', 'due', 'priority', setup_data := 'changeovers', "
	     "algorithms := ['edd', 'best_of']);",
	     "SELECT * FROM opt_schedule_objectives_by('jobs', 'job', 'minutes', 'due', 'priority', "
	     "setup_data := 'changeovers');",
	     "scheduling"},
	    {"knapsack",
	     {"best_of", "exact", "greedy_ratio", "greedy_value"},
	     KNAPSACK_PARAMETERS,
	     GROUP_DEFAULTS,
	     {"data", "item_col", "value_col", "weight_col", "capacity", "group_col", "algorithms"},
	     {"item_col", "item", true, {{"value_col", "_vals"}, {"weight_col", "_wts"}}, Pairs::NONE, nullptr},
	     "SELECT *, '{a}' AS model_id, anofox_optimize_knapsack_{a}(_vals, _wts, {n:capacity}) AS _r FROM _s",
	     std::string(") SELECT {gout}model_id, item, value, weight, selected, capacity, ") + CERT_OUT +
	         "row_number() OVER (ORDER BY _g, model_id, "
	         "item) AS row_order FROM (SELECT _g, model_id, unnest(_keys) AS item, unnest(_vals) AS value, unnest(_wts) "
	         "AS weight, unnest(_r.selected) AS selected, {n:capacity} AS capacity" +
	         CERT_IN + " FROM _sol) ORDER BY row_order",
	     ") " + Objectives("'items_selected', 'total_value', 'total_weight'" + CERT_NAMES,
	                       "len([x FOR x IN _r.selected IF x])::DOUBLE, _r.total_value, _r.total_weight" + CERT_VALUES,
	                       "_sol"),
	     "selection",
	     "Table macro: the knapsack as one row per item{schema}: the group column, model_id (the algorithm), item, "
	     "value, weight, selected, capacity, guarantee, bound, gap." +
	         std::string(GROUP_NOTE) + CERT_NOTE,
	     "Table macro: the objectives of the knapsack per group and algorithm{schema}: the group column, model_id "
	     "(the algorithm), metric (bound, gap, items_selected, proven_optimal, total_value, "
	     "total_weight), value, conf_low, conf_high." + CERT_METRICS + " bound is an upper bound on total_value. Same "
	     "arguments as knapsack_by.",
	     "SELECT * FROM opt_knapsack_by('shipments', 'id', 'value', 'kg', 20.0, algorithms := ['greedy_value', "
	     "'exact']);",
	     "SELECT * FROM opt_knapsack_objectives_by('shipments', 'id', 'value', 'kg', 20.0);",
	     "knapsack"},
	    {"sequence",
	     {"as_given", "best_of", "nearest_neighbour", "two_opt"},
	     SEQUENCE_PARAMETERS,
	     GROUP_DEFAULTS,
	     {"data", "item_col", "setup_data", "group_col", "algorithms"},
	     {"item_col", "item", true, {}, Pairs::PLAIN, "setup_data"},
	     "SELECT s.*, m._m, '{a}' AS model_id, anofox_optimize_sequence_{a}(m._m, s._n) AS _r "
	     "FROM _s s JOIN _mx m ON s._g IS NOT DISTINCT FROM m._g",
	     std::string(SEQUENCE_PATH) +
	         "SELECT {gout}model_id, _pos AS position, _keys[_k] AS item, _su AS setup, sum(_su) OVER (PARTITION BY _g, "
	         "model_id ORDER BY _pos ROWS UNBOUNDED PRECEDING) AS cumulative_setup, _r.guarantee AS guarantee, "
	         "_r.bound AS bound, _r.gap AS gap, row_number() OVER (ORDER BY _g, "
	         "model_id, _pos) AS row_order FROM _o2 ORDER BY row_order",
	     ") " + Objectives("'total_setup'" + CERT_NAMES, "_r.total_setup" + CERT_VALUES, "_sol"),
	     "sequence",
	     "Table macro: a sequence as one row per item in run order{schema}: the group column, model_id (the "
	     "algorithm), position, item, setup (from the item before; 0 for the first), cumulative_setup, guarantee, bound, "
     "gap. setup_data is "
	     "a table or "
	     "'(SELECT ...)' with columns from_id, to_id, value: the cost of running to_id right after from_id; a "
	     "missing pair costs 0." +
	         std::string(GROUP_NOTE) + CERT_NOTE,
	     "Table macro: the objective of sequencing per group and algorithm{schema}: the group column, model_id (the "
	     "algorithm), metric (bound, gap, proven_optimal, total_setup), value, conf_low, "
	     "conf_high." + CERT_METRICS + " bound is a lower bound on total_setup. Same arguments as sequence_by.",
	     "SELECT * FROM opt_sequence_by('stops', 'stop', 'distances', algorithms := ['nearest_neighbour', "
	     "'two_opt']);",
	     "SELECT * FROM opt_sequence_objectives_by('stops', 'stop', 'distances');",
	     "sequencing"},
	    {"portfolio",
	     {"best_of", "greedy_sharpe", "top_return", "top_return_optimized"},
	     PORTFOLIO_PARAMETERS,
	     GROUP_DEFAULTS,
	     {"data", "item_col", "return_col", "covariance_data", "max_holdings", "weight_cap", "group_col",
	      "algorithms"},
	     {"item_col", "asset", true, {{"return_col", "_rets"}}, Pairs::SYMMETRIC, "covariance_data"},
	     "SELECT s.*, m._m, '{a}' AS model_id, anofox_optimize_portfolio_{a}(s._rets, m._m, {i:max_holdings}, "
	     "{n:weight_cap}) AS _r FROM _s s JOIN _mx m ON s._g IS NOT DISTINCT FROM m._g",
	     std::string(") SELECT {gout}model_id, item, expected_return, weight, ") + CERT_OUT +
	         "row_number() OVER (ORDER BY _g, model_id, item) "
	         "AS row_order FROM (SELECT _g, model_id, unnest(_keys) AS item, unnest(_rets) AS expected_return, "
	         "unnest(_r.weights) AS weight" +
	         CERT_IN + " FROM _sol) ORDER BY row_order",
	     ") " + Objectives("'expected_return', 'holdings', 'sharpe', 'volatility'" + CERT_NAMES,
	                       "_r.expected_return, len([x FOR x IN _r.weights IF x > 0])::DOUBLE, _r.sharpe, "
	                       "_r.volatility" +
	                           CERT_VALUES,
	                       "_sol"),
	     "weights",
	     "Table macro: a portfolio as one row per asset{schema}: the group column, model_id (the algorithm), item, "
	     "expected_return, weight, guarantee, bound, gap. covariance_data is a table or '(SELECT ...)' with columns from_id, to_id, value; "
	     "a pair given once counts both ways." +
	         std::string(GROUP_NOTE) + CERT_NOTE,
	     "Table macro: the objectives of a portfolio per group and algorithm{schema}: the group column, model_id "
	     "(the algorithm), metric (bound, expected_return, gap, holdings, proven_optimal, sharpe, "
	     "volatility), value, conf_low, conf_high." + CERT_METRICS + " Same arguments as portfolio_by.",
	     "SELECT * FROM opt_portfolio_by('assets', 'ticker', 'expected_return', 'covariance', 5, 0.3);",
	     "SELECT * FROM opt_portfolio_objectives_by('assets', 'ticker', 'expected_return', 'covariance', 5, 0.3, "
	     "algorithms := ['top_return', 'best_of']);",
	     "portfolio"},
	};
	families.push_back(Assortment("assortment",
	                              "MODEL: CANNIBALISATION (as assortment_*): a listed product loses the demand that "
	                              "moves to the other listed products."));
	families.push_back(Assortment("assortment_recapture",
	                              "MODEL: RECAPTURE (as assortment_recapture_*): a listed product keeps its demand "
	                              "and gains what moves to it from delisted products."));
	return families;
}


void ContractVersionFunction(DataChunk &, ExpressionState &, Vector &result) {
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	result.SetValue(0, Value(ANOFOX_CONTRACT_VERSION));
}

} // namespace

case_insensitive_set_t SnapshotSystemFunctionNames(ExtensionLoader &loader) {
	case_insensitive_set_t names;
	auto &schema = SystemMainSchema(loader);
	for (auto type : FUNCTION_CATALOG_TYPES) {
		schema.Scan(type, [&](CatalogEntry &entry) { names.insert(NameOf(entry)); });
	}
	return names;
}

void RegisterContractFunctions(ExtensionLoader &loader) {
	// Shared by the whole anofox family: whichever extension loads first registers it (a second identical
	// overload would make this load fail).
	if (!loader.TryGetFunction("anofox_contract_version")) {
		ScalarFunction func("anofox_contract_version", {}, LogicalType::VARCHAR, ContractVersionFunction);
		CreateScalarFunctionInfo info(func);
		FunctionDescription desc;
		desc.description = "Returns the version of the anofox integration contract (output schemas and "
		                   "duckdb_functions() tags) this extension implements.";
		desc.examples = {"SELECT anofox_contract_version();"};
		desc.categories = {"metadata"};
		info.descriptions.push_back(std::move(desc));
		loader.RegisterFunction(std::move(info));
	}

	for (auto &f : Families()) {
		RegisterFamilyMacros(loader, f);
	}
}

void ApplyContractTags(ExtensionLoader &loader, const case_insensitive_set_t &preexisting) {
	// Every function this extension added gets anofox.family; the producers and
	// any function a family registered tags for get theirs (contract_core.hpp).
	const auto registered = RegisteredFunctionTags();
	auto &schema = SystemMainSchema(loader);
	for (auto type : FUNCTION_CATALOG_TYPES) {
		schema.Scan(type, [&](CatalogEntry &entry) {
			auto name = NameOf(entry);
			if (preexisting.find(name) != preexisting.end() || name == "anofox_contract_version") {
				return;
			}
			entry.tags["anofox.family"] = "optimize";
			auto tags = registered.find(name);
			if (tags != registered.end()) {
				for (auto &t : tags->second) {
					entry.tags[t.first] = t.second;
				}
			}
		});
	}
}

} // namespace duckdb
