#include "knapsack.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include "certificate_row.hpp"
#include "register_alias.hpp"
#include "duckdb_compat/list_vector.hpp"
#include "duckdb_compat/struct_vector.hpp"
#include "duckdb_compat.hpp"

#ifdef ANOFOX_TELEMETRY_ENABLED
#include "telemetry.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <vector>

namespace duckdb {

namespace {

struct Selection {
	vector<bool> taken;
	double total_value = 0;
	double total_weight = 0;
	//! Proven optimal (see BestOfKnapsack); otherwise the result is labelled
	//! 'heuristic' with the Dantzig bound.
	bool proven = false;
};

//! Totals of `taken`, each summed in ITEM order: total_weight is then exactly
//! what coalesce(list_sum(selected weights), 0) returns, and the sum that
//! "fits" is judged by (the rule is stated in item_order_fit.hpp).
Selection Evaluate(const vector<double> &values, const vector<double> &weights,
                   vector<bool> taken) {
	Selection s;
	s.taken = std::move(taken);
	for (idx_t i = 0; i < values.size(); i++) {
		if (s.taken[i]) {
			s.total_value += values[i];
			s.total_weight += weights[i];
		}
	}
	return s;
}

//! The selected weights summed in item order with item `skip` left out.
double WeightWithout(const vector<double> &weights, const vector<bool> &taken, idx_t skip) {
	double total = 0;
	for (idx_t i = 0; i < weights.size(); i++) {
		if (taken[i] && i != skip) {
			total += weights[i];
		}
	}
	return total;
}

//! Evaluate `taken`, then make it fit by the item-order rule of
//! item_order_fit.hpp: the weights summed in item order are at most the
//! capacity, with no tolerance. Neither the DP's whole units nor a greedy running load (summed in its own
//! order, not item order) guarantee that: 0.1 + 0.2 is 3 units of 0.1 but
//! 0.30000000000000004 in doubles, over a capacity of 0.3. Drops the cheapest
//! item whose removal alone makes it fit; when none does, drops the item with
//! the least value per weight and tries again.
Selection Fit(const vector<double> &values, const vector<double> &weights, double capacity,
              vector<bool> taken) {
	auto s = Evaluate(values, weights, std::move(taken));
	while (s.total_weight > capacity) {
		vector<idx_t> chosen;
		for (idx_t i = 0; i < values.size(); i++) {
			if (s.taken[i] && weights[i] > 0) {
				chosen.push_back(i);
			}
		}
		// The sum is over a capacity >= 0, so some chosen weight is positive.
		std::stable_sort(chosen.begin(), chosen.end(), [&](idx_t a, idx_t b) { return values[a] < values[b]; });
		idx_t drop = chosen.front();
		bool fits = false;
		// An item lighter than the excess cannot fix it (up to a rounding
		// accident, which only changes which item goes), so skip its O(n) sum.
		const double excess = s.total_weight - capacity;
		for (auto i : chosen) {
			if (weights[i] >= excess && WeightWithout(weights, s.taken, i) <= capacity) {
				drop = i;
				fits = true;
				break;
			}
		}
		if (!fits) {
			drop = *std::min_element(chosen.begin(), chosen.end(), [&](idx_t a, idx_t b) {
				return values[a] / weights[a] < values[b] / weights[b];
			});
		}
		s.taken[drop] = false;
		s = Evaluate(values, weights, std::move(s.taken));
	}
	return s;
}

//! The setting that bounds the DP's MEMORY, separately from its cell count:
//! the table keeps one double per capacity unit whatever the item count, so
//! a single item at a capacity of 5e7 units passes the cell limit and still
//! needs ~400 MB. The table is a plain vector outside DuckDB's buffer
//! manager, so in DuckDB-Wasm, where every thread allocates from one shared
//! 32-bit heap of 2-4 GB, the default is lower: a few threads' tables at
//! 512MB each could exhaust it and crash the page. The budget bounds each
//! call's table, not the process: N threads may hold N tables at once.
constexpr const char *MAX_MEMORY_SETTING = "anofox_optimize_knapsack_max_memory";
#ifdef __EMSCRIPTEN__
constexpr const char *MAX_MEMORY_DEFAULT = "64MB";
#else
constexpr const char *MAX_MEMORY_DEFAULT = "512MB";
#endif

//! The memory budget as bytes, rejecting what is not a concrete size.
//! DuckDB's own parser reads '-1', 'none' and 'null' as "unlimited"; a
//! budget must be a size, so those are refused rather than silently
//! lifting the bound.
idx_t ParseMaxMemory(const Value &parameter) {
	if (parameter.IsNull()) {
		throw InvalidInputException("%s cannot be NULL — give a size such as '%s'", MAX_MEMORY_SETTING,
		                            MAX_MEMORY_DEFAULT);
	}
	auto text = parameter.ToString();
	StringUtil::Trim(text);
	text = StringUtil::Lower(text);
	idx_t bytes = DConstants::INVALID_INDEX;
	if (!text.empty()) {
		try {
			bytes = duckdb_compat::MemoryLimitBytes(text);
		} catch (std::exception &) {
		}
	}
	if (bytes == DConstants::INVALID_INDEX || bytes == NumericLimits<idx_t>::Maximum()) {
		throw InvalidInputException("%s must be a size such as '%s' or '2GB', got '%s'", MAX_MEMORY_SETTING,
		                            MAX_MEMORY_DEFAULT, parameter.ToString());
	}
	return bytes;
}

void OnMaxMemory(ClientContext &, SetScope, Value &parameter) {
	ParseMaxMemory(parameter);
}

//! The session's budget, read once per chunk on first use, so a SET takes
//! effect on the next call and the greedy members never parse it.
class MemoryBudget {
public:
	explicit MemoryBudget(ClientContext &context) : context(context) {
	}
	idx_t Bytes() {
		if (as_set.empty()) {
			Value value;
			if (duckdb_compat::TryGetContextSetting(context, MAX_MEMORY_SETTING, value) && !value.IsNull()) {
				as_set = value.ToString();
			} else {
				as_set = MAX_MEMORY_DEFAULT;
			}
			bytes = ParseMaxMemory(Value(as_set));
		}
		return bytes;
	}
private:
	ClientContext &context;
	string as_set;
	idx_t bytes = 0;
};

//! Take items in descending value-per-weight while they fit. The
//! textbook heuristic; optimal for the FRACTIONAL problem, and can be
//! arbitrarily bad for 0/1 (one heavy high-ratio item can crowd out a
//! better combination).
Selection GreedyRatio(const vector<double> &values, const vector<double> &weights, double capacity,
                      MemoryBudget &) {
	vector<idx_t> order(values.size());
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) {
		const double ra = weights[a] > 0 ? values[a] / weights[a] : std::numeric_limits<double>::max();
		const double rb = weights[b] > 0 ? values[b] / weights[b] : std::numeric_limits<double>::max();
		return ra > rb;
	});
	vector<bool> taken(values.size(), false);
	double load = 0;
	for (auto i : order) {
		if (load + weights[i] <= capacity) {
			taken[i] = true;
			load += weights[i];
		}
	}
	return Fit(values, weights, capacity, std::move(taken));
}

//! Take items in descending VALUE while they fit. Deliberately weaker
//! than by-ratio: a search needs a poor-but-valid option to move away
//! from, and this one loses whenever value and weight are correlated.
Selection GreedyValue(const vector<double> &values, const vector<double> &weights, double capacity,
                      MemoryBudget &) {
	vector<idx_t> order(values.size());
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(),
	                 [&](idx_t a, idx_t b) { return values[a] > values[b]; });
	vector<bool> taken(values.size(), false);
	double load = 0;
	for (auto i : order) {
		if (load + weights[i] <= capacity) {
			taken[i] = true;
			load += weights[i];
		}
	}
	return Fit(values, weights, capacity, std::move(taken));
}

//! The better of the two greedy members.
Selection BestGreedy(const vector<double> &values, const vector<double> &weights, double capacity,
                     MemoryBudget &budget) {
	auto best = GreedyRatio(values, weights, capacity, budget);
	auto by_value = GreedyValue(values, weights, capacity, budget);
	return by_value.total_value > best.total_value ? by_value : best;
}

//! Largest DP table this will build, in cells (a time bound). Beyond it
//! best_of falls back to its greedy members.
constexpr idx_t MAX_DP_CELLS = 50u * 1000u * 1000u;

//! How the exact DP sees an instance: the items that can fit at all, their
//! weights and the capacity in integer units of 1/scale, and whether that
//! table is within both limits; knapsack_best_of skips the DP when it is not.
struct ExactPlan {
	double scale = 1.0;
	//! Every kept weight and the capacity are whole numbers of 1/scale units, so
	//! the DP's integer instance IS the caller's instance. False when weights are
	//! finer than 0.000001, or finer than 0.0001 and the 10^5 or 10^6 table is
	//! past a limit, and were rounded at 10^4: the DP then proves nothing.
	bool exact_units = true;
	double cells = 0;
	double bytes = 0;
	bool within_cells = true;
	bool within_memory = true;
	bool fits() const {
		return within_cells && within_memory;
	}
	//! Items weighing at most the capacity; the rest can never be taken.
	vector<idx_t> kept;
	//! Units per kept item, and the capacity; only filled when `fits()`.
	vector<idx_t> w;
	idx_t cap = 0;
};

//! Whether `x` is a whole number up to representation noise (0.3 * 10 is
//! 3.0000000000000004), and which. A few ulps RELATIVE to |x|, so a positive
//! x never snaps to 0 and 6.9999999995 never snaps up to 7.
bool NearWhole(double x, double &whole) {
	whole = std::round(x);
	return std::fabs(x - whole) <= 4 * std::numeric_limits<double>::epsilon() * std::fabs(x);
}

//! `x` (finite, >= 0, at most a table's capacity) as table units: the
//! nearest whole number when it is one up to representation noise, else
//! rounded `up` or down. Rounding weights up and the capacity down is what
//! keeps a DP selection within the true capacity when weights are finer
//! than the scale: an item never weighs less in the table than it really
//! does.
idx_t ToUnits(double x, bool up) {
	double whole;
	if (!NearWhole(x, whole)) {
		whole = up ? std::ceil(x) : std::floor(x);
	}
	return static_cast<idx_t>(whole);
}

ExactPlan PlanExact(const vector<double> &weights, double capacity, idx_t max_memory) {
	ExactPlan plan;
	// Items heavier than the capacity play no part in the scale, and never
	// reach an integer cast (1e300 would not fit one).
	for (idx_t i = 0; i < weights.size(); i++) {
		if (weights[i] <= capacity) {
			plan.kept.push_back(i);
		}
	}
	if (plan.kept.empty()) {
		return plan; // the empty selection, whatever the capacity
	}
	// Scale to integers for the DP table: the smallest power of ten, up to
	// 10^6, that makes every kept weight and the capacity whole (tonnes to the
	// gram), if that table is within both limits. Otherwise 10^4 with finer
	// weights rounded UP (and the capacity down), as before 10^6 existed: the
	// DP then optimizes the rounded weights, not the true ones, and proves
	// nothing, but a 10^4 table is a hundred times smaller than a 10^6 one, so
	// it still runs where the finer one would not.
	//
	// "Whole" is NearWhole: within 4 ulps of an integer, relative. For a typed
	// decimal r / 10^k this accepts exactly the weights for which r / 10^k
	// reproduces the double, while the strict x * 10^k == round(x * 10^k)
	// would reject 0.85 (0.85 * 100 is 84.99999999999999). Whole units are
	// not what makes the answer proven: ExactDP re-checks the DP's selection
	// by the item-order sum in doubles against the caller's capacity, and an
	// answer that fails it is repaired and labelled 'heuristic'.
	double whole;
	auto integral_at = [&](double scale) {
		bool integral = NearWhole(capacity * scale, whole);
		for (idx_t i = 0; integral && i < plan.kept.size(); i++) {
			integral = NearWhole(weights[plan.kept[i]] * scale, whole);
		}
		return integral;
	};
	// Both limits count every item, kept or not, so they match the documented
	// items * (capacity + 1). The bytes bound the real allocation: (cap + 1)
	// doubles plus one bit buffer of kept * (cap + 1) bits in 64-bit words.
	const double n = static_cast<double>(weights.size());
	auto size_at = [&](double scale) {
		plan.scale = scale;
		const double columns = capacity * scale + 1;
		plan.cells = n * columns;
		// ceil: the capacity may round UP to a whole unit (2.9999999999999996 -> 3).
		const double table_columns = std::ceil(columns);
		plan.bytes =
		    table_columns * sizeof(double) + std::ceil(n * table_columns / 64) * 8 + sizeof(vector<uint64_t>);
		plan.within_cells = plan.cells <= static_cast<double>(MAX_DP_CELLS);
		plan.within_memory = plan.bytes <= static_cast<double>(max_memory);
	};
	constexpr int MAX_EXACT_POWER = 6, ROUNDED_POWER = 4;
	plan.exact_units = false;
	double scale = 1.0;
	for (int p = 0; p <= MAX_EXACT_POWER; p++, scale *= 10.0) {
		if (integral_at(scale)) {
			size_at(scale);
			// Past 10^4 only when that table fits; else the 10^4 fallback.
			plan.exact_units = p <= ROUNDED_POWER || plan.fits();
			break;
		}
	}
	if (!plan.exact_units) {
		size_at(std::pow(10.0, ROUNDED_POWER));
	}
	if (plan.fits()) {
		// capacity * scale <= MAX_DP_CELLS here, and every kept weight is at
		// most the capacity, so each cast below is in range.
		plan.cap = ToUnits(capacity * plan.scale, false);
		plan.w.reserve(plan.kept.size());
		for (auto i : plan.kept) {
			plan.w.push_back(ToUnits(weights[i] * plan.scale, true));
		}
	}
	return plan;
}

//! Exact 0/1 knapsack by dynamic programming over the plan's integer weights,
//! made to fit in doubles (see Fit) where the units alone said it did.
Selection ExactDP(const vector<double> &values, const vector<double> &weights, double capacity,
                  const ExactPlan &plan) {
	if (plan.kept.empty()) {
		return Evaluate(values, weights, vector<bool>(values.size(), false));
	}
	const idx_t k = plan.kept.size();
	const idx_t columns = plan.cap + 1;
	const auto &w = plan.w;

	vector<double> best(columns, 0.0);
	vector<uint64_t> take((k * columns + 63) / 64, 0);
	for (idx_t i = 0; i < k; i++) {
		const double value = values[plan.kept[i]];
		for (idx_t c = columns; c-- > w[i];) {
			const double with_item = best[c - w[i]] + value;
			if (with_item > best[c]) {
				best[c] = with_item;
				const idx_t bit = i * columns + c;
				take[bit / 64] |= uint64_t(1) << (bit % 64);
			}
		}
	}
	// The best selection within `c` units, read back from the take bits.
	auto trace = [&](idx_t c) {
		vector<bool> taken(values.size(), false);
		for (idx_t i = k; i-- > 0;) {
			const idx_t bit = i * columns + c;
			if (take[bit / 64] >> (bit % 64) & 1) {
				taken[plan.kept[i]] = true;
				c -= w[i];
			}
		}
		return taken;
	};
	auto taken = trace(plan.cap);
	// cap == 0 has no lighter column: trace(cap - 1) would underflow.
	const bool fits_unrepaired = Evaluate(values, weights, taken).total_weight <= capacity;
	if (fits_unrepaired || plan.cap == 0) {
		auto s = Fit(values, weights, capacity, std::move(taken));
		// The optimum in exact units, and it fits in doubles as it is: no
		// selection that fits in doubles is over in units, so none beats it.
		s.proven = fits_unrepaired && plan.exact_units;
		return s;
	}
	// Over in doubles, so it fills the capacity exactly in units. A selection
	// at least one unit lighter is within capacity before rounding, so it
	// fits in doubles unless a unit is as small as the rounding error, and
	// the best of those is already in the table: the repaired answer may be
	// worth less than it.
	auto repaired = Fit(values, weights, capacity, std::move(taken));
	auto lighter = Fit(values, weights, capacity, trace(plan.cap - 1));
	return lighter.total_value > repaired.total_value ? lighter : repaired;
}

//! True when `taken` IS the optimum of the fractional (LP) relaxation of the
//! DP's own instance, so no 0/1 selection can beat it and the DP can be
//! skipped. Combinatorial, on the integer weights: no tolerance to tune.
bool IsLpOptimal(const vector<double> &values, const ExactPlan &plan, const vector<bool> &taken) {
	// Dantzig: value <= 0 is never in the LP optimum; positive value at zero
	// weight always is; the rest fill by descending value/weight.
	vector<idx_t> order;
	for (idx_t j = 0; j < plan.kept.size(); j++) {
		const idx_t i = plan.kept[j];
		if (values[i] < 0 && taken[i]) {
			return false;
		}
		if (values[i] > 0) {
			if (plan.w[j] == 0) {
				if (!taken[i]) {
					return false;
				}
			} else {
				order.push_back(j);
			}
		}
	}
	std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) {
		return values[plan.kept[a]] / static_cast<double>(plan.w[a]) >
		       values[plan.kept[b]] / static_cast<double>(plan.w[b]);
	});
	idx_t load = 0;
	for (auto j : order) {
		const bool in_lp = load + plan.w[j] <= plan.cap;
		if (!in_lp && load < plan.cap) {
			return false; // the LP takes part of this item: greedy may be beaten
		}
		if (in_lp) {
			load += plan.w[j];
		}
		if (taken[plan.kept[j]] != in_lp) {
			return false;
		}
	}
	return true;
}

//! The best greedy answer, and the DP's when its table fits and greedy is
//! not already the LP optimum. Every answer has been through Fit, so each
//! is within capacity in doubles.
//!
//! It is PROVEN optimal ('exact') only when the DP's units are exact and either
//! greedy is the LP optimum of that instance or the DP's answer fit in doubles
//! without repair. Everything else (rounded units, a repaired DP answer, a
//! table past either limit, where the DP does not run at all) is 'heuristic',
//! and the caller sees it in the result rather than having to know the limits.
Selection BestOfKnapsack(const vector<double> &values, const vector<double> &weights, double capacity,
                         MemoryBudget &budget) {
	auto best = BestGreedy(values, weights, capacity, budget);
	const auto plan = PlanExact(weights, capacity, budget.Bytes());
	if (!plan.fits()) {
		return best;
	}
	if (IsLpOptimal(values, plan, best.taken)) {
		best.proven = plan.exact_units;
		return best;
	}
	auto exact = ExactDP(values, weights, capacity, plan);
	if (exact.total_value > best.total_value) {
		return exact;
	}
	// Greedy matches a proven optimum: then it is optimal too.
	best.proven = exact.proven;
	return best;
}

//! The Dantzig bound: the optimum of the LP relaxation, an upper bound on the
//! total_value of any selection that fits. Items heavier than the capacity and
//! items of value <= 0 are never in it; positive value at zero weight always
//! is; the rest fill by descending value per weight, the critical item taken
//! fractionally. Computed on the caller's own doubles, not the DP's units.
double DantzigBound(const vector<double> &values, const vector<double> &weights, double capacity) {
	double bound = 0;
	vector<idx_t> order;
	for (idx_t i = 0; i < values.size(); i++) {
		if (values[i] <= 0 || weights[i] > capacity) {
			continue;
		}
		if (weights[i] == 0) {
			bound += values[i];
		} else {
			order.push_back(i);
		}
	}
	std::stable_sort(order.begin(), order.end(),
	                 [&](idx_t a, idx_t b) { return values[a] / weights[a] > values[b] / weights[b]; });
	double room = capacity;
	for (auto i : order) {
		if (weights[i] <= room) {
			bound += values[i];
			room -= weights[i];
		} else {
			bound += values[i] * (room / weights[i]);
			break;
		}
	}
	return bound;
}

using KnapsackMember = Selection (*)(const vector<double> &, const vector<double> &, double, MemoryBudget &);

} // namespace

static void AddKnapsackFunction(ExtensionLoader &loader, const string &name, KnapsackMember fn,
                                const string &description, const string &example, const string &alias_of) {
	auto return_type = StructWithCertificate({{"selected", LogicalType::LIST(LogicalType::BOOLEAN)},
	                                          {"total_value", LogicalType::DOUBLE},
	                                          {"total_weight", LogicalType::DOUBLE}});

	ScalarFunction function(
	    duckdb_compat::FunctionName(name),
	    {LogicalType::LIST(LogicalType::DOUBLE), LogicalType::LIST(LogicalType::DOUBLE),
	     LogicalType::DOUBLE},
	    return_type, [fn, name](DataChunk &args, ExpressionState &state, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		    PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		    const idx_t count = args.size();
		    result.SetVectorType(VectorType::FLAT_VECTOR);
		    MemoryBudget budget(state.GetContext());

		    UnifiedVectorFormat v_data, w_data, c_data;
		    duckdb_compat::ToUnifiedFormat(args.data[0], count, v_data);
		    duckdb_compat::ToUnifiedFormat(args.data[1], count, w_data);
		    duckdb_compat::ToUnifiedFormat(args.data[2], count, c_data);
		    auto v_lists = UnifiedVectorFormat::GetData<list_entry_t>(v_data);
		    auto w_lists = UnifiedVectorFormat::GetData<list_entry_t>(w_data);
		    auto caps = UnifiedVectorFormat::GetData<double>(c_data);

		    auto &v_child = ListVector::GetEntry(args.data[0]);
		    auto &w_child = ListVector::GetEntry(args.data[1]);
		    UnifiedVectorFormat vc, wc;
		    duckdb_compat::ToUnifiedFormat(v_child, ListVector::GetListSize(args.data[0]), vc);
		    duckdb_compat::ToUnifiedFormat(w_child, ListVector::GetListSize(args.data[1]), wc);
		    auto v_vals = UnifiedVectorFormat::GetData<double>(vc);
		    auto w_vals = UnifiedVectorFormat::GetData<double>(wc);

		    auto &entries = StructVector::GetEntries(result);
		    auto &sel_vec = duckdb_compat::StructChild(entries[0]);
		    auto sel_out = duckdb_compat::FlatData<list_entry_t>(sel_vec);
		    auto value_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[1]));
		    auto weight_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[2]));
		    idx_t sel_offset = 0;

		    for (idx_t row = 0; row < count; row++) {
			    const auto vi = v_data.sel->get_index(row);
			    const auto wi = w_data.sel->get_index(row);
			    const auto ci = c_data.sel->get_index(row);
			    if (!v_data.validity.RowIsValid(vi) || !w_data.validity.RowIsValid(wi) ||
			        !c_data.validity.RowIsValid(ci)) {
				    FlatVector::SetNull(result, row, true);
				    sel_out[row].offset = sel_offset;
				    sel_out[row].length = 0;
				    value_out[row] = 0;
				    weight_out[row] = 0;
				    continue;
			    }

			    const double capacity = caps[ci];
			    if (!std::isfinite(capacity) || capacity < 0) {
				    throw InvalidInputException(
				        "capacity must be finite and >= 0, got %f", capacity);
			    }
			    const auto ve = v_lists[vi];
			    const auto we = w_lists[wi];
			    if (ve.length != we.length) {
				    throw InvalidInputException(
				        "values and weights must be the same length, got %llu and %llu — "
				        "each item needs exactly one of each",
				        static_cast<uint64_t>(ve.length), static_cast<uint64_t>(we.length));
			    }

			    vector<double> values, weights;
			    values.reserve(ve.length);
			    weights.reserve(we.length);
			    for (idx_t i = 0; i < ve.length; i++) {
				    const auto vidx = vc.sel->get_index(ve.offset + i);
				    const auto widx = wc.sel->get_index(we.offset + i);
				    if (!vc.validity.RowIsValid(vidx) || !wc.validity.RowIsValid(widx)) {
					    throw InvalidInputException(
					        "item %llu has a NULL value or weight — a NULL cannot be "
					        "compared, so it would silently never be selected",
					        static_cast<uint64_t>(i));
				    }
				    const double val = v_vals[vidx];
				    const double wgt = w_vals[widx];
				    if (!std::isfinite(val) || !std::isfinite(wgt)) {
					    throw InvalidInputException(
					        "item %llu has value %f and weight %f — both must be finite; a "
					        "non-finite value silently defeats every comparison",
					        static_cast<uint64_t>(i), val, wgt);
				    }
				    if (wgt < 0) {
					    throw InvalidInputException(
					        "item %llu has weight %f — weights must be >= 0; a negative "
					        "weight would 'free up' capacity that does not exist",
					        static_cast<uint64_t>(i), wgt);
				    }
				    values.push_back(val);
				    weights.push_back(wgt);
			    }

			    const auto sel = fn(values, weights, capacity, budget);

			    value_out[row] = sel.total_value;
			    weight_out[row] = sel.total_weight;
			    sel_out[row].offset = sel_offset;
			    sel_out[row].length = sel.taken.size();
			    ListVector::Reserve(sel_vec, sel_offset + sel.taken.size());
			    auto sel_child = duckdb_compat::FlatData<bool>(ListVector::GetEntry(sel_vec));
			    for (idx_t i = 0; i < sel.taken.size(); i++) {
				    sel_child[sel_offset + i] = sel.taken[i];
			    }
			    sel_offset += sel.taken.size();
			    if (sel.proven) {
				    PutCertificate(entries, row, Certificate::Exact(sel.total_value));
			    } else {
				    PutCertificate(entries, row,
				                   CertifyMaximum(sel.total_value, DantzigBound(values, weights, capacity)));
			    }
		    }
		    duckdb_compat::MutableValidity(ListVector::GetEntry(sel_vec)).SetAllValid(sel_offset);
		    ListVector::SetListSize(sel_vec, sel_offset);
		    FinishResult(args, result);
	    });

	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of,
	                      {"values", "weights", "capacity"}, {"optimize", "knapsack"});
}

static void AddKnapsackFamily(ExtensionLoader &loader, const string &short_name, KnapsackMember fn,
                              const string &description, const string &example) {
	const string canonical = "anofox_optimize_" + short_name;
	AddKnapsackFunction(loader, canonical, fn, description, "anofox_optimize_" + example, "");
	AddKnapsackFunction(loader, "opt_" + short_name, fn, description, "opt_" + example, canonical);
}

void RegisterKnapsackFunctions(ExtensionLoader &loader) {
	DBConfig::GetConfig(loader.GetDatabaseInstance())
	    .AddExtensionOption(MAX_MEMORY_SETTING,
	                        "Largest table, in bytes, that knapsack_best_of (and knapsack_exact, its alias) "
	                        "builds for its dynamic program, per call (e.g. '2GB'). Default '512MB', or '64MB' "
	                        "in DuckDB-Wasm, where every thread's table comes out of one shared heap. Over it, "
	                        "knapsack_best_of returns its best greedy answer without raising, labelled guarantee "
	                        "'heuristic' with the Dantzig bound.",
	                        LogicalType::VARCHAR, Value(MAX_MEMORY_DEFAULT), OnMaxMemory);
	const string certificate =
	    " The result ends with guarantee, bound and gap: bound is the Dantzig bound on total_value (the LP "
	    "relaxation: items by value per weight, the critical item taken fractionally), gap = (bound - "
	    "total_value) / max(|total_value|, 1); guarantee is 'heuristic', or 'exact' when the selection meets "
	    "that bound.";
	AddKnapsackFamily(
	    loader, "knapsack_greedy_ratio", GreedyRatio,
	    "0/1 knapsack by descending value-per-weight: takes each item that still fits. "
	    "Optimal for the FRACTIONAL problem and usually good for 0/1, but can be "
	    "arbitrarily bad — one heavy high-ratio item can crowd out a better "
	    "combination. Returns a boolean per input item plus the selected total value "
	    "and weight." + certificate,
	    "knapsack_greedy_ratio([10.0, 6.0], [5.0, 4.0], 6.0)");
	AddKnapsackFamily(
	    loader, "knapsack_greedy_value", GreedyValue,
	    "0/1 knapsack by descending VALUE, ignoring weight: takes each item that still "
	    "fits. The weakest member of the family — it loses to by-ratio whenever value "
	    "and weight are correlated — and included so a search has a poor-but-valid "
	    "option to move away from. Same signature as the other knapsack functions." + certificate,
	    "knapsack_greedy_value([10.0, 6.0], [5.0, 4.0], 6.0)");
	// knapsack_exact is registered as a TRUE alias of best_of (knapsack_exact
	// and opt_knapsack_exact both point at the canonical best_of), not as a
	// member: inside the limits it always returned best_of's value, and a
	// member that matches another on every instance gives a search nothing to
	// choose between (AGENTS.md: a family needs spread).
	const string best_of_description =
	    "0/1 knapsack: runs both greedy knapsack members and, within the limits below, a "
	    "dynamic program over integer-scaled weights, and returns whichever captured the "
	    "most value; never loses to a greedy member. knapsack_exact is an alias of this "
	    "function. A selection fits when its weights, summed in item order in doubles, "
	    "are at most the capacity, with no tolerance; total_weight is that sum (0 for an "
	    "empty selection). The result says whether the answer is proven: it ends with "
	    "guarantee, bound and gap. guarantee is 'exact' (bound = total_value, gap 0) only when "
	    "the DP ran on EXACT units, i.e. every weight that can fit and the capacity are whole "
	    "multiples of 1, 0.1, ... or 0.000001 (six decimals: tonnes to the gram), and its answer, "
	    "re-checked by the item-order sum in doubles against the capacity, fit as it was (or "
	    "greedy is provably the LP optimum of those units, so the DP was skipped). "
	    "Every other answer is 'heuristic', with bound = the Dantzig bound on total_value "
	    "(the LP relaxation: items by value per weight, the critical item taken "
	    "fractionally) and gap = (bound - total_value) / max(|total_value|, 1); that gap "
	    "is an upper estimate, the true optimum may be closer. The heuristic cases: "
	    "weights that are no decimal of at most six places (1/3, nine decimals), and five- or "
	    "six-decimal weights whose table at that unit would pass a limit below: these are "
	    "rounded UP to the next 0.0001 (and the capacity down) for the DP, which then "
	    "optimizes those rounded weights and can miss a better selection that fits; a DP "
	    "answer that filled the capacity in units but summed over it in doubles (0.1 + 0.2 + "
	    "0.3 is 6 units of 0.1 but 0.6000000000000001 > 0.6, so that set is never returned) "
	    "and was repaired, by dropping the item that costs least or by the best selection one unit lighter; and the LIMITS: the DP runs "
	    "only when its table, items * (capacity + 1) cells counting weights in the "
	    "coarsest unit that makes every item that can fit and the capacity whole (0.0001 "
	    "when there is none, or when a 0.00001 or 0.000001 table would pass a limit), is at "
	    "most 50 million cells and its memory, 8 bytes per capacity unit plus one bit per "
	    "cell, is within anofox_optimize_knapsack_max_memory (default '512MB', '64MB' in "
	    "DuckDB-Wasm). Past either limit it does not raise: it returns the best greedy "
	    "answer, labelled 'heuristic'. Items heavier than the capacity are never taken and "
	    "do not affect the scaling. Time and memory grow with items * capacity, so near "
	    "the limits it is far slower than the greedy members, and knapsack_by, whose "
	    "default algorithm is best_of, pays that per group. Same signature as the other "
	    "knapsack functions.";
	AddKnapsackFamily(loader, "knapsack_best_of", BestOfKnapsack, best_of_description,
	                  "knapsack_best_of([10.0, 6.0], [5.0, 4.0], 6.0)");
	AddKnapsackFunction(loader, "anofox_optimize_knapsack_exact", BestOfKnapsack, best_of_description,
	                    "anofox_optimize_knapsack_exact([10.0, 6.0], [5.0, 4.0], 6.0)",
	                    "anofox_optimize_knapsack_best_of");
	AddKnapsackFunction(loader, "opt_knapsack_exact", BestOfKnapsack, best_of_description,
	                    "opt_knapsack_exact([10.0, 6.0], [5.0, 4.0], 6.0)", "anofox_optimize_knapsack_best_of");
}

} // namespace duckdb
