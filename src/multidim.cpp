// multidim.cpp — #43: the multi-dimensional knapsack (knapsack_md_*) and
// vector bin packing (pack_vector_*), with their `_by` producers.
//
//   knapsack_md_<m>(values DOUBLE[], weights DOUBLE[][] [item][dim], capacity DOUBLE[])
//     -> STRUCT(selected BOOLEAN[], total_value DOUBLE, total_weight DOUBLE[] [dim], guarantee, bound, gap)
//   pack_vector_<m>(sizes DOUBLE[][] [item][dim], capacity DOUBLE[])
//     -> STRUCT(bins_used BIGINT, assignment BIGINT[], loads DOUBLE[][] [bin][dim], guarantee, bound, gap)
//
// A selection or a bin fits when, in EVERY dimension, its sizes summed in item
// order in doubles are at most that dimension's capacity (item_order_fit.hpp).

#include "multidim.hpp"

#include "contract_core.hpp"
// guarantee.hpp uses duckdb_compat::StructChild without including it.
#include "duckdb_compat/list_vector.hpp"
#include "duckdb_compat/struct_vector.hpp"
#include "guarantee.hpp"
#include "item_order_fit.hpp"
#include "register_alias.hpp"
#include "settings.hpp"
#include "solver/highs_model.hpp"
#include "table_macro.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#ifdef ANOFOX_TELEMETRY_ENABLED
#include "telemetry.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <string>
#include <vector>

namespace duckdb {

namespace {

using Dims = vector<vector<double>>; // [dimension][item]

//! The largest knapsack_md_exact instance, in items (= MIP columns).
constexpr idx_t KNAPSACK_EXACT_MAX_ITEMS = 100;
//! The largest pack_vector_exact instance, in items.
constexpr idx_t PACK_EXACT_MAX_ITEMS = 40;

const char *const REQUIRES_KNAPSACK =
    "values: one finite number per item; weights: one list per item with one finite weight >= 0 per dimension; "
    "capacity: one finite number >= 0 per dimension, in the same dimension order";
const char *const ASSUMES_KNAPSACK =
    "0/1 selection: an item is taken whole or not at all, values add up, and every dimension is a hard, "
    "independent capacity (no trade-off between dimensions)";
const char *const REQUIRES_PACK =
    "sizes: one list per item with one finite size >= 0 per dimension, each at most that dimension's capacity; "
    "capacity: one finite number > 0 per dimension, every bin identical";
const char *const ASSUMES_PACK =
    "identical bins; an item goes whole into one bin; every dimension is a hard, independent capacity; the "
    "objective is the number of bins, not their balance";

//! `a` is at least `b` up to a relative 1e-9: a solver's LP or MIP bound
//! carries its feasibility tolerance.
bool AtLeastUpToTolerance(double a, double b) {
	return a >= b || solver::Agrees(a, b);
}

// ── the multi-dimensional knapsack ───────────────────────────────────────────

struct Knapsack {
	vector<double> values;
	Dims weights; // [dim][item]
	vector<double> capacity;
	idx_t n = 0;
	idx_t m = 0;
	//! Whether item i fits alone (every weight at most its capacity).
	bool FitsAlone(idx_t i) const {
		for (idx_t d = 0; d < m; d++) {
			if (weights[d][i] > capacity[d]) {
				return false;
			}
		}
		return true;
	}
};

struct Selection {
	bool refused = false;
	vector<bool> taken;
	double value = 0;
	Certificate cert;
};

double ValueOf(const Knapsack &k, const vector<bool> &taken) {
	double v = 0;
	for (idx_t i = 0; i < taken.size(); i++) {
		if (taken[i]) {
			v += k.values[i];
		}
	}
	return v;
}

vector<idx_t> Members(const vector<bool> &taken) {
	vector<idx_t> out;
	for (idx_t i = 0; i < taken.size(); i++) {
		if (taken[i]) {
			out.push_back(i);
		}
	}
	return out;
}

//! Make `taken` fit by the item-order rule: drop the least valuable item
//! whose removal alone makes it fit, else the least valuable item with a
//! positive weight in a dimension that is over, and repeat. Only a solver
//! answer can need this (its tolerance accepts 0.1 + 0.2 + 0.3 <= 0.6).
vector<bool> Repair(const Knapsack &k, vector<bool> taken) {
	auto members = Members(taken);
	while (!ItemOrderFitsAll(k.weights, k.capacity, members)) {
		idx_t drop = DConstants::INVALID_INDEX;
		for (auto i : members) {
			vector<idx_t> rest;
			for (auto j : members) {
				if (j != i) {
					rest.push_back(j);
				}
			}
			if (ItemOrderFitsAll(k.weights, k.capacity, rest) &&
			    (drop == DConstants::INVALID_INDEX || k.values[i] < k.values[drop])) {
				drop = i;
			}
		}
		if (drop == DConstants::INVALID_INDEX) {
			for (auto i : members) {
				bool in_over = false;
				for (idx_t d = 0; d < k.m && !in_over; d++) {
					in_over = k.weights[d][i] > 0 && ItemOrderLoad(k.weights[d], members) > k.capacity[d];
				}
				if (in_over && (drop == DConstants::INVALID_INDEX || k.values[i] < k.values[drop])) {
					drop = i;
				}
			}
		}
		taken[drop] = false;
		members.erase(std::find(members.begin(), members.end(), drop));
	}
	return taken;
}

//! Take items in `order` while they fit (every dimension, item order); an
//! item of value <= 0 is never taken.
vector<bool> GreedyFill(const Knapsack &k, const vector<idx_t> &order) {
	vector<bool> taken(k.n, false);
	vector<idx_t> members;
	for (auto i : order) {
		if (k.values[i] > 0 && ItemOrderFitsAll(k.weights, k.capacity, members, i)) {
			members.insert(std::lower_bound(members.begin(), members.end(), i), i);
			taken[i] = true;
		}
	}
	return taken;
}

//! Descending value / weight(i), with weight(i) <= 0 first; ties by item index.
vector<idx_t> OrderByRatio(const Knapsack &k, const std::function<double(idx_t)> &weight) {
	vector<double> ratio(k.n);
	for (idx_t i = 0; i < k.n; i++) {
		const double w = weight(i);
		ratio[i] = w > 0 ? k.values[i] / w : std::numeric_limits<double>::infinity();
	}
	vector<idx_t> order(k.n);
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) { return ratio[a] > ratio[b]; });
	return order;
}

solver::LinearTemplate KnapsackModel(const Knapsack &k) {
	solver::LinearTemplate model;
	model.maximize = true;
	for (idx_t i = 0; i < k.n; i++) {
		// An item that cannot fit alone is fixed out: a tighter LP, the same MIP.
		model.AddColumn(k.values[i], 0.0, k.FitsAlone(i) ? 1.0 : 0.0, true);
	}
	for (idx_t d = 0; d < k.m; d++) {
		solver::LinearRow row;
		row.group = "capacity[" + std::to_string(d + 1) + "]";
		for (idx_t i = 0; i < k.n; i++) {
			if (k.weights[d][i] != 0) {
				row.coef.emplace_back(static_cast<int64_t>(i), k.weights[d][i]);
			}
		}
		row.upper = k.capacity[d];
		model.AddRow(std::move(row));
	}
	return model;
}

//! The smallest over dimensions of Dantzig's bound: dimension d alone, fractional.
double DantzigBound(const Knapsack &k) {
	double best = std::numeric_limits<double>::infinity();
	for (idx_t d = 0; d < k.m; d++) {
		double bound = 0, room = k.capacity[d];
		vector<idx_t> order;
		for (idx_t i = 0; i < k.n; i++) {
			if (k.values[i] > 0 && k.FitsAlone(i)) {
				if (k.weights[d][i] == 0) {
					bound += k.values[i];
				} else {
					order.push_back(i);
				}
			}
		}
		std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) {
			return k.values[a] / k.weights[d][a] > k.values[b] / k.weights[d][b];
		});
		for (auto i : order) {
			if (room <= 0) {
				break;
			}
			const double part = std::min(1.0, room / k.weights[d][i]);
			bound += part * k.values[i];
			room -= part * k.weights[d][i];
		}
		best = std::min(best, bound);
	}
	return best;
}

//! The LP relaxation: its value is the bound every member reports, its row
//! duals the surrogate multipliers. Without an optimal LP the bound is the
//! smallest per-dimension Dantzig bound and there are no duals.
struct Relaxation {
	double bound = 0;
	vector<double> duals; // one per dimension, >= 0; empty when unknown
};

Relaxation Relax(const Knapsack &k, ClientContext &context) {
	Relaxation r;
	if (k.n == 0) {
		return r;
	}
	r.bound = DantzigBound(k);
	const auto lp = solver::SolveRelaxation(KnapsackModel(k), ReadSolveOptions(context, 0));
	if (lp.status == solver::SolveStatus::OPTIMAL) {
		r.bound = std::min(r.bound, lp.objective);
		if (lp.row_dual.size() == k.m) {
			for (auto u : lp.row_dual) {
				r.duals.push_back(std::fabs(u));
			}
		}
	}
	return r;
}

//! A heuristic certificate against an upper bound; an answer that meets the
//! bound (up to the solver's tolerance) is proven optimal.
Certificate HeuristicMax(double value, double bound) {
	if (AtLeastUpToTolerance(value, bound)) {
		bound = value;
	}
	return Certificate::Heuristic(value, bound);
}

Selection Finish(const Knapsack &k, vector<bool> taken, const Relaxation &relax) {
	Selection s;
	s.taken = std::move(taken);
	s.value = ValueOf(k, s.taken);
	s.cert = HeuristicMax(s.value, relax.bound);
	return s;
}

//! Value per LARGEST normalized weight (weight / capacity, the dimension the
//! item uses most of): blind to how items complement each other.
Selection GreedyDominantWith(const Knapsack &k, const Relaxation &relax) {
	auto order = OrderByRatio(k, [&](idx_t i) {
		double w = 0;
		for (idx_t d = 0; d < k.m; d++) {
			if (k.capacity[d] > 0) {
				w = std::max(w, k.weights[d][i] / k.capacity[d]);
			} else if (k.weights[d][i] > 0) {
				w = std::numeric_limits<double>::infinity();
			}
		}
		return w;
	});
	return Finish(k, GreedyFill(k, order), relax);
}

//! Value per SURROGATE weight sum_d u_d * w_d, with u the LP relaxation's
//! duals of the capacity rows. Without duals (LP not optimal, or all zero),
//! u_d = 1 / capacity_d: the sum of normalized weights.
Selection GreedySurrogateWith(const Knapsack &k, const Relaxation &relax) {
	vector<double> u = relax.duals;
	bool any = false;
	for (auto x : u) {
		any = any || x > 0;
	}
	if (!any) {
		u.assign(k.m, 0);
		for (idx_t d = 0; d < k.m; d++) {
			u[d] = k.capacity[d] > 0 ? 1.0 / k.capacity[d] : 0;
		}
	}
	auto order = OrderByRatio(k, [&](idx_t i) {
		double w = 0;
		for (idx_t d = 0; d < k.m; d++) {
			if (k.capacity[d] == 0 && k.weights[d][i] > 0) {
				return std::numeric_limits<double>::infinity(); // can never be taken
			}
			w += u[d] * k.weights[d][i];
		}
		return w;
	});
	return Finish(k, GreedyFill(k, order), relax);
}

Selection ExactWith(const Knapsack &k, const Relaxation &relax, ClientContext &context) {
	Selection s;
	if (k.n > KNAPSACK_EXACT_MAX_ITEMS) {
		s.refused = true;
		s.cert = Certificate::Refused();
		return s;
	}
	if (k.n == 0) {
		s.cert = Certificate::Exact(0);
		return s;
	}
	const auto r = solver::Solve(KnapsackModel(k), ReadSolveOptions(context, KNAPSACK_EXACT_MAX_ITEMS));
	if (r.status != solver::SolveStatus::OPTIMAL && r.status != solver::SolveStatus::FEASIBLE) {
		// No answer from the solver (it cannot be infeasible: taking nothing fits).
		s.refused = true;
		s.cert = Certificate::Refused();
		return s;
	}
	vector<bool> taken(k.n, false);
	for (idx_t i = 0; i < k.n; i++) {
		taken[i] = r.x[i] > 0.5;
	}
	const auto before = Members(taken);
	s.taken = Repair(k, std::move(taken));
	s.value = ValueOf(k, s.taken);
	const bool repaired = Members(s.taken) != before;
	double bound = relax.bound;
	if (r.has_bound) {
		bound = std::min(bound, r.bound);
	}
	if (r.status == solver::SolveStatus::OPTIMAL && !repaired) {
		s.cert = Certificate::Exact(s.value);
	} else {
		s.cert = HeuristicMax(s.value, bound);
		if (r.status == solver::SolveStatus::FEASIBLE && !repaired && s.cert.guarantee == Guarantee::HEURISTIC) {
			s.cert.guarantee = Guarantee::FEASIBLE; // stopped at the time or gap limit, with its proven bound
		}
	}
	return s;
}

using KnapsackMember = Selection (*)(const Knapsack &, ClientContext &);

Selection GreedyDominant(const Knapsack &k, ClientContext &context) {
	return GreedyDominantWith(k, Relax(k, context));
}

Selection GreedySurrogate(const Knapsack &k, ClientContext &context) {
	return GreedySurrogateWith(k, Relax(k, context));
}

Selection ExactKnapsack(const Knapsack &k, ClientContext &context) {
	if (k.n > KNAPSACK_EXACT_MAX_ITEMS) {
		return ExactWith(k, Relaxation(), context); // refused, before any solve
	}
	return ExactWith(k, Relax(k, context), context);
}

Selection BestOfKnapsack(const Knapsack &k, ClientContext &context) {
	const auto relax = Relax(k, context);
	auto best = GreedyDominantWith(k, relax);
	auto surrogate = GreedySurrogateWith(k, relax);
	if (surrogate.value > best.value) {
		best = std::move(surrogate);
	}
	if (k.n <= KNAPSACK_EXACT_MAX_ITEMS) {
		auto exact = ExactWith(k, relax, context);
		if (!exact.refused && exact.value >= best.value) {
			return exact;
		}
	}
	return best;
}

// ── vector bin packing ───────────────────────────────────────────────────────

struct Vectors {
	Dims sizes; // [dim][item]
	vector<double> capacity;
	idx_t n = 0;
	idx_t m = 0;
};

struct Packing {
	bool refused = false;
	vector<idx_t> assignment; // 0-based bin per item
	idx_t bins = 0;
	Certificate cert;
};

//! The largest over dimensions of ceil(total / capacity), less a relative
//! 1e-9 so rounding never overstates it; at least 1 for a non-empty instance.
double L1Bound(const Vectors &v) {
	if (v.n == 0) {
		return 0;
	}
	double bound = 1;
	for (idx_t d = 0; d < v.m; d++) {
		double total = 0;
		for (idx_t i = 0; i < v.n; i++) {
			total += v.sizes[d][i];
		}
		const double q = total / v.capacity[d];
		bound = std::max(bound, std::ceil(q - 1e-9 * std::max(1.0, q)));
	}
	return bound;
}

Certificate HeuristicMin(idx_t bins, double bound) {
	return Certificate::Heuristic(static_cast<double>(bins), bound);
}

//! Place items in `order` by `choose` (an open bin's index, or bins.size()
//! for a new one); `choose` only picks a bin the item fits in by the rule.
template <class Choose>
Packing Place(const Vectors &v, const vector<idx_t> &order, Choose choose) {
	Packing p;
	p.assignment.assign(v.n, 0);
	vector<vector<idx_t>> bins;
	for (auto i : order) {
		const idx_t b = choose(bins, i);
		if (b == bins.size()) {
			bins.emplace_back();
		}
		bins[b].insert(std::lower_bound(bins[b].begin(), bins[b].end(), i), i);
		p.assignment[i] = b;
	}
	p.bins = bins.size();
	p.cert = HeuristicMin(p.bins, L1Bound(v));
	return p;
}

Packing NextFit(const Vectors &v) {
	vector<idx_t> order(v.n);
	std::iota(order.begin(), order.end(), 0);
	return Place(v, order, [&](const vector<vector<idx_t>> &bins, idx_t i) -> idx_t {
		if (!bins.empty() && ItemOrderFitsAll(v.sizes, v.capacity, bins.back(), i)) {
			return bins.size() - 1;
		}
		return bins.size();
	});
}

//! Items decreasing by their largest normalized size (size / capacity,
//! maximized over dimensions); ties by the sum of normalized sizes, then item order.
vector<idx_t> DecreasingOrder(const Vectors &v) {
	vector<double> largest(v.n, 0), total(v.n, 0);
	for (idx_t i = 0; i < v.n; i++) {
		for (idx_t d = 0; d < v.m; d++) {
			const double x = v.sizes[d][i] / v.capacity[d];
			largest[i] = std::max(largest[i], x);
			total[i] += x;
		}
	}
	vector<idx_t> order(v.n);
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) {
		return largest[a] != largest[b] ? largest[a] > largest[b] : total[a] > total[b];
	});
	return order;
}

Packing FirstFitDecreasing(const Vectors &v) {
	return Place(v, DecreasingOrder(v), [&](const vector<vector<idx_t>> &bins, idx_t i) -> idx_t {
		for (idx_t b = 0; b < bins.size(); b++) {
			if (ItemOrderFitsAll(v.sizes, v.capacity, bins[b], i)) {
				return b;
			}
		}
		return bins.size();
	});
}

//! The vector packing MIP over at most `ub` bins: x[i][b] for b <= i (bins
//! numbered by their first item), y[b] opens bin b, minimizing the bins
//! opened; with `all_open` every y is fixed at 1, so it only looks for a
//! packing into exactly `ub` bins. On an answer, fills `out` with the packing
//! made to fit by the item-order rule and its certificate, and returns true.
bool SolvePackModel(const Vectors &v, idx_t ub, bool all_open, const solver::SolveOptions &options, Packing &out) {
	solver::LinearTemplate model;
	vector<int64_t> y(ub);
	for (idx_t b = 0; b < ub; b++) {
		y[b] = model.AddColumn(1.0, all_open ? 1.0 : 0.0, 1.0, true);
	}
	vector<vector<int64_t>> x(v.n, vector<int64_t>(ub, -1));
	for (idx_t i = 0; i < v.n; i++) {
		for (idx_t b = 0; b < ub && b <= i; b++) {
			x[i][b] = model.AddColumn(0.0, 0.0, 1.0, true);
		}
	}
	for (idx_t i = 0; i < v.n; i++) {
		solver::LinearRow row;
		row.group = "assign[" + std::to_string(i + 1) + "]";
		row.can_violate = false;
		row.lower = row.upper = 1;
		for (idx_t b = 0; b < ub && b <= i; b++) {
			row.coef.emplace_back(x[i][b], 1.0);
		}
		model.AddRow(std::move(row));
		bool zero = true;
		for (idx_t d = 0; d < v.m; d++) {
			zero = zero && v.sizes[d][i] == 0;
		}
		if (zero) {
			// A size-0 item still occupies a bin, which must be counted.
			for (idx_t b = 0; b < ub && b <= i; b++) {
				solver::LinearRow link;
				link.group = "open[" + std::to_string(b + 1) + "]";
				link.can_violate = false;
				link.coef = {{x[i][b], 1.0}, {y[b], -1.0}};
				link.upper = 0;
				model.AddRow(std::move(link));
			}
		}
	}
	for (idx_t b = 0; b < ub; b++) {
		for (idx_t d = 0; d < v.m; d++) {
			solver::LinearRow row;
			row.group = "capacity[" + std::to_string(d + 1) + "," + std::to_string(b + 1) + "]";
			for (idx_t i = b; i < v.n; i++) {
				if (v.sizes[d][i] != 0) {
					row.coef.emplace_back(x[i][b], v.sizes[d][i]);
				}
			}
			row.coef.emplace_back(y[b], -v.capacity[d]);
			row.upper = 0;
			model.AddRow(std::move(row));
		}
		if (b + 1 < ub) {
			solver::LinearRow order;
			order.group = "order[" + std::to_string(b + 1) + "]";
			order.can_violate = false;
			order.coef = {{y[b], 1.0}, {y[b + 1], -1.0}};
			order.lower = 0;
			model.AddRow(std::move(order));
		}
	}
	const auto r = solver::Solve(model, options);
	if (r.status != solver::SolveStatus::OPTIMAL && r.status != solver::SolveStatus::FEASIBLE) {
		return false;
	}
	// Bins renumbered by first item, then made to fit by the item-order rule.
	out = Packing();
	out.assignment.assign(v.n, 0);
	vector<idx_t> renumber(ub, DConstants::INVALID_INDEX);
	idx_t count = 0;
	for (idx_t i = 0; i < v.n; i++) {
		idx_t bin = 0;
		double most = -1;
		for (idx_t b = 0; b < ub && b <= i; b++) {
			if (r.x[x[i][b]] > most) {
				most = r.x[x[i][b]];
				bin = b;
			}
		}
		if (renumber[bin] == DConstants::INVALID_INDEX) {
			renumber[bin] = count++;
		}
		out.assignment[i] = renumber[bin];
	}
	const idx_t solver_bins = count;
	out.bins = SettleInItemOrderAll(v.sizes, v.capacity, out.assignment, count, [&](idx_t a, idx_t b) {
		double sa = 0, sb = 0;
		for (idx_t d = 0; d < v.m; d++) {
			sa += v.sizes[d][a] / v.capacity[d];
			sb += v.sizes[d][b] / v.capacity[d];
		}
		return sa < sb || (sa == sb && a < b);
	});
	double bound = L1Bound(v);
	if (r.has_bound && !all_open) {
		bound = std::max(bound, std::ceil(r.bound - 1e-6));
	}
	if (!all_open && r.status == solver::SolveStatus::OPTIMAL && out.bins == solver_bins) {
		out.cert = Certificate::Exact(static_cast<double>(out.bins));
	} else {
		// At the bound's bin count, a packing that still fits is optimal by the bound.
		out.cert = HeuristicMin(out.bins, bound);
		if (r.status == solver::SolveStatus::FEASIBLE && !all_open && out.bins == solver_bins &&
		    out.cert.guarantee == Guarantee::HEURISTIC) {
			out.cert.guarantee = Guarantee::FEASIBLE; // stopped at the time or gap limit, with its proven bound
		}
	}
	return true;
}

Packing ExactPack(const Vectors &v, ClientContext &context) {
	if (v.n > PACK_EXACT_MAX_ITEMS) {
		Packing p;
		p.refused = true;
		p.cert = Certificate::Refused();
		return p;
	}
	auto ffd = FirstFitDecreasing(v);
	const double l1 = L1Bound(v);
	if (static_cast<double>(ffd.bins) <= l1) {
		return ffd; // already at the bound: its certificate says exact
	}
	const auto options = ReadSolveOptions(context, 0);
	// A first, short attempt at exactly the bound's bin count: when it succeeds
	// it is proven optimal, and finding it is far cheaper than closing the gap
	// with the full model. Then the full model, up to ffd's bin count.
	const idx_t at_bound = static_cast<idx_t>(l1);
	auto first = options;
	first.time_limit = std::min(options.time_limit, std::max(0.5, options.time_limit / 4));
	Packing mip;
	if (!SolvePackModel(v, at_bound, true, first, mip)) {
		if (!SolvePackModel(v, ffd.bins, false, options, mip)) {
			return ffd; // no solver answer in time: the heuristic one, labelled as such
		}
	}
	if (mip.bins > ffd.bins) {
		// Settling cost bins: keep ffd, with the solver's bound when it has one.
		ffd.cert = HeuristicMin(ffd.bins, std::max(l1, mip.cert.bound));
		return ffd;
	}
	return mip;
}

using PackMember = Packing (*)(const Vectors &, ClientContext &);

Packing NextFitMember(const Vectors &v, ClientContext &) {
	return NextFit(v);
}

Packing FirstFitDecreasingMember(const Vectors &v, ClientContext &) {
	return FirstFitDecreasing(v);
}

Packing BestOfPack(const Vectors &v, ClientContext &context) {
	if (v.n <= PACK_EXACT_MAX_ITEMS) {
		// exact starts from first_fit_decreasing and never returns more bins.
		auto exact = ExactPack(v, context);
		auto nf = NextFit(v);
		return nf.bins < exact.bins ? nf : exact;
	}
	auto best = FirstFitDecreasing(v);
	auto nf = NextFit(v);
	return nf.bins < best.bins ? nf : best;
}

// ── reading the arguments ────────────────────────────────────────────────────

const vector<Value> &Children(const Value &v) {
	return ListValue::GetChildren(v);
}

//! A finite double from a list element, or a clear error.
double Number(const Value &x, const char *what, idx_t item, idx_t dim) {
	if (x.IsNull()) {
		if (dim == DConstants::INVALID_INDEX) {
			throw InvalidInputException("item %llu has a NULL %s — a NULL cannot be compared, so it would "
			                            "silently never be selected",
			                            static_cast<uint64_t>(item + 1), what);
		}
		throw InvalidInputException("item %llu has a NULL %s in dimension %llu — a NULL cannot be compared",
		                            static_cast<uint64_t>(item + 1), what, static_cast<uint64_t>(dim + 1));
	}
	const double d = x.GetValue<double>();
	if (!std::isfinite(d)) {
		throw InvalidInputException("item %llu has %s %f — it must be finite; a non-finite number silently "
		                            "defeats every comparison",
		                            static_cast<uint64_t>(item + 1), what, d);
	}
	return d;
}

//! The capacity list: at least one dimension, no NULL, each finite and
//! >= 0 (knapsack) or > 0 (packing).
vector<double> ReadCapacity(const Value &list, bool positive) {
	vector<double> cap;
	for (auto &x : Children(list)) {
		if (x.IsNull()) {
			throw InvalidInputException("capacity must not contain NULL — give every dimension a capacity");
		}
		const double c = x.GetValue<double>();
		if (!std::isfinite(c) || (positive ? c <= 0 : c < 0)) {
			throw InvalidInputException(positive ? "capacity must be finite and > 0 in every dimension, got %f — no "
			                                       "item can be placed in a bin without room"
			                                     : "capacity must be finite and >= 0 in every dimension, got %f",
			                            c);
		}
		cap.push_back(c);
	}
	if (cap.empty()) {
		throw InvalidInputException("capacity must name at least one dimension, got an empty list");
	}
	return cap;
}

//! weights / sizes [item][dim] -> [dim][item], each finite and >= 0.
Dims ReadMatrix(const Value &list, idx_t m, const char *what) {
	const auto &rows = Children(list);
	Dims out(m, vector<double>(rows.size()));
	for (idx_t i = 0; i < rows.size(); i++) {
		if (rows[i].IsNull()) {
			throw InvalidInputException("item %llu has NULL %s — give one number per dimension",
			                            static_cast<uint64_t>(i + 1), what);
		}
		const auto &row = Children(rows[i]);
		if (row.size() != m) {
			throw InvalidInputException("item %llu has %llu %s but capacity has %llu dimensions — each item needs "
			                            "exactly one per dimension",
			                            static_cast<uint64_t>(i + 1), static_cast<uint64_t>(row.size()), what,
			                            static_cast<uint64_t>(m));
		}
		for (idx_t d = 0; d < m; d++) {
			const double x = Number(row[d], what, i, d);
			if (x < 0) {
				throw InvalidInputException("item %llu has %s %f in dimension %llu — it must be >= 0; a negative "
				                            "amount would 'free up' capacity that does not exist",
				                            static_cast<uint64_t>(i + 1), what, x, static_cast<uint64_t>(d + 1));
			}
			out[d][i] = x;
		}
	}
	return out;
}

Value NullableDouble(double x) {
	return std::isfinite(x) ? Value::DOUBLE(x) : Value(LogicalType::DOUBLE);
}

void AppendCertificate(vector<Value> &fields, const Certificate &c) {
	fields.push_back(Value(GuaranteeName(c.guarantee)));
	fields.push_back(NullableDouble(c.bound));
	fields.push_back(NullableDouble(c.gap));
}

// ── registration ─────────────────────────────────────────────────────────────

LogicalType KnapsackType() {
	child_list_t<LogicalType> children = {{"selected", LogicalType::LIST(LogicalType::BOOLEAN)},
	                                      {"total_value", LogicalType::DOUBLE},
	                                      {"total_weight", LogicalType::LIST(LogicalType::DOUBLE)}};
	AppendCertificateFields(children);
	return LogicalType::STRUCT(std::move(children));
}

LogicalType PackType() {
	child_list_t<LogicalType> children = {{"bins_used", LogicalType::BIGINT},
	                                      {"assignment", LogicalType::LIST(LogicalType::BIGINT)},
	                                      {"loads", LogicalType::LIST(LogicalType::LIST(LogicalType::DOUBLE))}};
	AppendCertificateFields(children);
	return LogicalType::STRUCT(std::move(children));
}

Value KnapsackValue(const LogicalType &type, const Knapsack &k, const Selection &s) {
	vector<Value> fields;
	if (s.refused) {
		fields = {Value(LogicalType::LIST(LogicalType::BOOLEAN)), Value(LogicalType::DOUBLE),
		          Value(LogicalType::LIST(LogicalType::DOUBLE))};
	} else {
		vector<Value> selected, weight;
		const vector<bool> taken = s.taken.empty() ? vector<bool>(k.n, false) : s.taken;
		const auto members = Members(taken);
		for (idx_t i = 0; i < k.n; i++) {
			selected.push_back(Value::BOOLEAN(taken[i]));
		}
		for (idx_t d = 0; d < k.m; d++) {
			weight.push_back(Value::DOUBLE(ItemOrderLoad(k.weights[d], members)));
		}
		fields = {Value::LIST(LogicalType::BOOLEAN, std::move(selected)), Value::DOUBLE(ValueOf(k, taken)),
		          Value::LIST(LogicalType::DOUBLE, std::move(weight))};
	}
	AppendCertificate(fields, s.cert);
	return Value::STRUCT(type, std::move(fields));
}

Value PackValue(const LogicalType &type, const Vectors &v, const Packing &p) {
	vector<Value> fields;
	const auto load_type = LogicalType::LIST(LogicalType::DOUBLE);
	if (p.refused) {
		fields = {Value(LogicalType::BIGINT), Value(LogicalType::LIST(LogicalType::BIGINT)),
		          Value(LogicalType::LIST(load_type))};
	} else {
		vector<vector<idx_t>> members(p.bins);
		vector<Value> assignment;
		for (idx_t i = 0; i < v.n; i++) {
			members[p.assignment[i]].push_back(i);
			assignment.push_back(Value::BIGINT(static_cast<int64_t>(p.assignment[i] + 1)));
		}
		vector<Value> loads;
		for (auto &bin : members) {
			vector<Value> load;
			for (idx_t d = 0; d < v.m; d++) {
				load.push_back(Value::DOUBLE(ItemOrderLoad(v.sizes[d], bin)));
			}
			loads.push_back(Value::LIST(LogicalType::DOUBLE, std::move(load)));
		}
		fields = {Value::BIGINT(static_cast<int64_t>(p.bins)), Value::LIST(LogicalType::BIGINT, std::move(assignment)),
		          Value::LIST(load_type, std::move(loads))};
	}
	AppendCertificate(fields, p.cert);
	return Value::STRUCT(type, std::move(fields));
}

std::map<std::string, std::string> ScalarTags(bool knapsack) {
	return {{"anofox.requires", knapsack ? REQUIRES_KNAPSACK : REQUIRES_PACK},
	        {"anofox.assumes", knapsack ? ASSUMES_KNAPSACK : ASSUMES_PACK}};
}

void AddKnapsack(ExtensionLoader &loader, const string &name, KnapsackMember fn, const string &description,
                 const string &example, const string &alias_of) {
	const auto type = KnapsackType();
	ScalarFunction function(
	    duckdb_compat::FunctionName(name),
	    {LogicalType::LIST(LogicalType::DOUBLE), LogicalType::LIST(LogicalType::LIST(LogicalType::DOUBLE)),
	     LogicalType::LIST(LogicalType::DOUBLE)},
	    type, [fn, name, type](DataChunk &args, ExpressionState &state, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		    PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		    auto &context = state.GetContext();
		    result.SetVectorType(VectorType::FLAT_VECTOR);
		    for (idx_t row = 0; row < args.size(); row++) {
			    const auto values = args.data[0].GetValue(row);
			    const auto weights = args.data[1].GetValue(row);
			    const auto capacity = args.data[2].GetValue(row);
			    if (values.IsNull() || weights.IsNull() || capacity.IsNull()) {
				    result.SetValue(row, Value(type));
				    continue;
			    }
			    Knapsack k;
			    k.capacity = ReadCapacity(capacity, false);
			    k.m = k.capacity.size();
			    const auto &vs = Children(values);
			    k.n = vs.size();
			    if (Children(weights).size() != k.n) {
				    throw InvalidInputException("values and weights must be the same length, got %llu and %llu — "
				                                "each item needs exactly one of each",
				                                static_cast<uint64_t>(k.n),
				                                static_cast<uint64_t>(Children(weights).size()));
			    }
			    for (idx_t i = 0; i < k.n; i++) {
				    k.values.push_back(Number(vs[i], "value", i, DConstants::INVALID_INDEX));
			    }
			    k.weights = ReadMatrix(weights, k.m, "weights");
			    result.SetValue(row, KnapsackValue(type, k, fn(k, context)));
		    }
		    FinishResult(args, result);
	    });
	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of,
	                      {"values", "weights", "capacity"}, {"optimize", "knapsack"});
	contract::RegisterFunctionTags(name, ScalarTags(true));
}

void AddPack(ExtensionLoader &loader, const string &name, PackMember fn, const string &description,
             const string &example, const string &alias_of) {
	const auto type = PackType();
	ScalarFunction function(
	    duckdb_compat::FunctionName(name),
	    {LogicalType::LIST(LogicalType::LIST(LogicalType::DOUBLE)), LogicalType::LIST(LogicalType::DOUBLE)}, type,
	    [fn, name, type](DataChunk &args, ExpressionState &state, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		    PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		    auto &context = state.GetContext();
		    result.SetVectorType(VectorType::FLAT_VECTOR);
		    for (idx_t row = 0; row < args.size(); row++) {
			    const auto sizes = args.data[0].GetValue(row);
			    const auto capacity = args.data[1].GetValue(row);
			    if (sizes.IsNull() || capacity.IsNull()) {
				    result.SetValue(row, Value(type));
				    continue;
			    }
			    Vectors v;
			    v.capacity = ReadCapacity(capacity, true);
			    v.m = v.capacity.size();
			    v.sizes = ReadMatrix(sizes, v.m, "sizes");
			    v.n = Children(sizes).size();
			    for (idx_t i = 0; i < v.n; i++) {
				    for (idx_t d = 0; d < v.m; d++) {
					    if (v.sizes[d][i] > v.capacity[d]) {
						    throw InvalidInputException("item %llu of size %f in dimension %llu exceeds capacity %f — "
						                                "no packing exists",
						                                static_cast<uint64_t>(i + 1), v.sizes[d][i],
						                                static_cast<uint64_t>(d + 1), v.capacity[d]);
					    }
				    }
			    }
			    result.SetValue(row, PackValue(type, v, fn(v, context)));
		    }
		    FinishResult(args, result);
	    });
	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of, {"sizes", "capacity"},
	                      {"optimize", "packing"});
	contract::RegisterFunctionTags(name, ScalarTags(false));
}

const string KNAPSACK_COMMON =
    " Signature shared by every knapsack_md_* member: values DOUBLE[] (one per item), weights DOUBLE[][] "
    "([item][dimension]), capacity DOUBLE[] (one per dimension). Returns selected (one boolean per item), "
    "total_value, total_weight (one sum per dimension), then guarantee, bound, gap. A selection fits when, in "
    "EVERY dimension, its weights summed in item order in doubles are at most that capacity, with no "
    "tolerance. Items of value <= 0 are never taken by the greedy members. bound is the LP relaxation's value "
    "(an upper bound on total_value; the smallest single-dimension fractional bound when the LP is not "
    "solved), gap the relative distance to it; an answer that meets the bound (to a relative 1e-9) is "
    "reported as exact.";

const string PACK_COMMON =
    " Signature shared by every pack_vector_* member: sizes DOUBLE[][] ([item][dimension]), capacity DOUBLE[] "
    "(one per dimension, every bin identical). Returns bins_used, assignment (a 1-based bin per item), loads "
    "([bin][dimension], each summed in item order), then guarantee, bound, gap. A bin fits when, in EVERY "
    "dimension, its sizes summed in item order in doubles are at most that capacity, with no tolerance. bound "
    "is the largest over dimensions of ceil(total size / capacity), a lower bound on the bins any packing "
    "needs; it ignores how dimensions interact, so it can be well below the optimum, and a heuristic answer "
    "above it is not necessarily suboptimal. An item over the capacity in any dimension is an error.";

void AddKnapsackMember(ExtensionLoader &loader, const string &member, KnapsackMember fn, const string &text) {
	const string canonical = "anofox_optimize_knapsack_md_" + member;
	const string description = text + KNAPSACK_COMMON;
	const string args = "([6.0, 6.0, 10.0], [[5.0, 1.0], [1.0, 5.0], [4.0, 4.0]], [6.0, 6.0])";
	AddKnapsack(loader, canonical, fn, description, canonical + args, "");
	AddKnapsack(loader, "opt_knapsack_md_" + member, fn, description, "opt_knapsack_md_" + member + args, canonical);
}

void AddPackMember(ExtensionLoader &loader, const string &member, PackMember fn, const string &text) {
	const string canonical = "anofox_optimize_pack_vector_" + member;
	const string description = text + PACK_COMMON;
	const string args = "([[6.0, 1.0], [1.0, 6.0], [5.0, 5.0]], [7.0, 7.0])";
	AddPack(loader, canonical, fn, description, canonical + args, "");
	AddPack(loader, "opt_pack_vector_" + member, fn, description, "opt_pack_vector_" + member + args, canonical);
}

// ── the producers ────────────────────────────────────────────────────────────
//
// One row per item and dimension; the capacities come as a second table, one
// row per dimension, with the fixed columns (dim, capacity). Dimensions are
// ordered by dim, items by item_col, within each group.

using contract::Dyn;

//! The CTEs up to `_sol AS (`: per group _n, _keys, _sizes ([item][dim]),
//! _vals (knapsack only), _capv and _dims. The capacity table appears as the
//! marker CAPACITY_DATA, the amount column as {q:amount_col}.
std::string ProducerPrefix(const std::string &fn, bool with_value) {
	const std::string err = "error('" + fn + ": ";
	std::string sql =
	    "WITH _cap AS (SELECT dim AS _dim, CAST(capacity AS DOUBLE) AS _c FROM (FROM CAPACITY_DATA)), "
	    "_cd AS (SELECT _dim, CASE WHEN _dim IS NULL THEN " +
	    err + "capacity_data has a NULL dim. Fix: name every dimension.') WHEN count(*) OVER (PARTITION BY _dim) > 1 "
	          "THEN " +
	    err +
	    "dimension ''' || _dim::VARCHAR || ''' appears more than once in capacity_data. Fix: keep one row per "
	    "dim.') ELSE _c END AS _c, row_number() OVER (ORDER BY _dim) AS _d FROM _cap), "
	    "_caps AS (SELECT list(_c ORDER BY _d) AS _capv, list(_dim ORDER BY _d) AS _dims, count(*) AS _nd FROM _cd), "
	    "_in AS (SELECT {gin} AS _g, {q:item_col} AS _key, {q:dim_col} AS _dim" +
	    std::string(with_value ? ", CAST({q:value_col} AS DOUBLE) AS _val" : "") +
	    ", CAST({q:amount_col} AS DOUBLE) AS _v FROM (FROM {data})), "
	    "_ix AS (SELECT i.*, c._d, CASE WHEN c._d IS NULL THEN " +
	    err +
	    "dimension ''' || coalesce(i._dim::VARCHAR, 'NULL') || ''' of item ''' || i._key::VARCHAR || ''' is not "
	    "in capacity_data. Fix: give every dimension a row (dim, capacity).') WHEN count(*) OVER (PARTITION BY "
	    "i._g, i._key, c._d) > 1 THEN " +
	    err +
	    "item ''' || i._key::VARCHAR || ''' has more than one row for dimension ''' || i._dim::VARCHAR || '''' "
	    "|| CASE WHEN i._g IS NULL THEN '' ELSE ' in group ''' || i._g::VARCHAR || '''' END || '. Fix: one row "
	    "per item and dimension, or pass group_col.') ELSE i._v END AS _vv FROM _in i LEFT JOIN _cd c ON i._dim = "
	    "c._dim), "
	    "_items AS (SELECT _g, _key, list(_vv ORDER BY _d) AS _vec, count(*) AS _cnt" +
	    (with_value ? ", CASE WHEN count(DISTINCT _val) > 1 THEN " + err +
	                      "item ''' || _key::VARCHAR || ''' has more than one value across its dimension rows. Fix: "
	                      "repeat the same value on every row of an item.') ELSE any_value(_val) END AS _value"
	                : std::string()) +
	    " FROM _ix GROUP BY _g, _key), "
	    "_s AS (SELECT _g, count(*) AS _n, list(_key ORDER BY _key) AS _keys, list(CASE WHEN _cnt <> _nd THEN " +
	    err +
	    "item ''' || _key::VARCHAR || ''' has no row for every dimension in capacity_data. Fix: give every item "
	    "one row per dimension (0 where it uses none).') ELSE _vec END ORDER BY _key) AS _sizes" +
	    std::string(with_value ? ", list(_value ORDER BY _key) AS _vals" : "") +
	    ", any_value(_capv) AS _capv, any_value(_dims) AS _dims FROM _items, _caps GROUP BY _g), _sol AS (";
	return sql;
}

//! Dyn() for a template that names the capacity table as CAPACITY_DATA (its
//! argument goes in as given, like {data}).
std::string DynWithCapacity(const std::string &sql) {
	const std::string marker = "CAPACITY_DATA";
	const auto at = sql.find(marker);
	return Dyn(sql.substr(0, at)) +
	       " || CASE WHEN capacity_data IS NULL THEN error('capacity_data is NULL. Fix: pass a table or ''(SELECT "
	       "...)'' with columns dim, capacity.') ELSE capacity_data END || " +
	       Dyn(sql.substr(at + marker.size()));
}

struct Producer {
	std::string name; // knapsack_md, pack_vector
	vector<std::string> algorithms;
	const char *const *parameters;
	vector<std::string> parameter_names;
	bool with_value;
	std::string call;
	std::string long_tail;
	std::string objectives_tail;
	std::string output;
	std::string long_description;
	std::string objectives_description;
	std::string long_example;
	std::string objectives_example;
	const char *category;
	const char *requires_text;
	const char *assumes_text;
};

std::string ProducerBody(const std::string &fn, const Producer &p, const std::string &tail) {
	std::string valid = "[", listed;
	for (auto &a : p.algorithms) {
		valid += (valid.size() > 1 ? ", '" : "'") + a + "'";
		listed += (listed.empty() ? "" : ", ") + a;
	}
	valid += "]";
	const std::string checked =
	    "CASE WHEN algorithms IS NULL OR len(algorithms) = 0 THEN error('" + fn +
	    ": algorithms is empty. Fix: pass a list of " + p.name + "_* algorithms: " + listed +
	    ".') WHEN len([x FOR x IN algorithms IF NOT list_contains(" + valid + ", x)]) > 0 THEN error('" + fn +
	    ": unknown algorithm ''' || [x FOR x IN algorithms IF NOT list_contains(" + valid +
	    ", x)][1] || '''. Fix: pass a list of " + p.name + "_* algorithms: " + listed +
	    ".') ELSE algorithms::VARCHAR[] END";
	const auto prefix = StringUtil::Replace(ProducerPrefix(fn, p.with_value), "{q:amount_col}",
	                                        p.with_value ? "{q:weight_col}" : "{q:size_col}");
	return "SELECT * FROM query(" + DynWithCapacity(prefix) + " || array_to_string([" + Dyn(p.call) + " FOR _a IN " +
	       checked + "], ' UNION ALL ') || " + Dyn(tail) + ")";
}

const char *const PRODUCER_DEFAULTS[] = {"group_col=NULL", "algorithms=['best_of']", nullptr};

void RegisterProducer(ExtensionLoader &loader, const Producer &p) {
	for (auto &kind : {std::string("_by"), std::string("_objectives_by")}) {
		const bool is_long = kind == "_by";
		const std::string suffix = p.name + kind;
		const std::string primary = "anofox_optimize_" + suffix;
		const std::string schema = " (the anofox integration contract's `" + (is_long ? p.output : "summary") +
		                           "` schema" + (is_long ? ", for anofox_plot)" : ")");
		const auto description =
		    StringUtil::Replace(is_long ? p.long_description : p.objectives_description, "{schema}", schema);
		for (auto &name : {primary, "opt_" + suffix}) {
			const auto body = ProducerBody(name, p, is_long ? p.long_tail : p.objectives_tail);
			auto info = anofox_optimize::MakeTableMacroInfo(name, p.parameters, PRODUCER_DEFAULTS, body.c_str());
			info->temporary = true;
			info->internal = true;
			info->alias_of = duckdb_compat::Ident(name == primary ? std::string() : primary);
			FunctionDescription fd;
			fd.parameter_names = p.parameter_names;
			fd.description = description;
			fd.examples = {is_long ? p.long_example : p.objectives_example};
			fd.categories = {"optimize", p.category};
			info->descriptions.push_back(std::move(fd));
			loader.RegisterFunction(*info);
			contract::RegisterFunctionTags(name, {{"anofox.contract", contract::PRODUCER_CONTRACT_VERSION},
			                                      {"anofox.output", is_long ? p.output : "summary"},
			                                      {"anofox.requires", p.requires_text},
			                                      {"anofox.assumes", p.assumes_text}});
		}
	}
}

const char *const KNAPSACK_MD_PARAMETERS[] = {"data",       "item_col",      "dim_col", "value_col",
                                              "weight_col", "capacity_data", nullptr};
const char *const PACK_VECTOR_PARAMETERS[] = {"data", "item_col", "dim_col", "size_col", "capacity_data", nullptr};

const char *const CERTIFICATE_METRICS = "'bound', 'gap', 'proven_optimal'";
const char *const CERTIFICATE_VALUES = "_r.bound, _r.gap, CASE WHEN _r.guarantee = 'exact' AND _r.bound IS NOT NULL THEN 1.0 ELSE 0.0 END";

const char *const PRODUCER_NOTE =
    " capacity_data is a table or '(SELECT ...)' with columns dim, capacity: one row per dimension, the same for "
    "every group; every item needs one row per dimension (0 where it uses none). Each group of data is one "
    "instance, solved by every algorithm in algorithms (default ['best_of']); data is a table name or a "
    "'(SELECT ...)' string, the column arguments are column names. guarantee, bound and gap are the result's "
    "certificate, repeated on each of its rows.";

Producer KnapsackMdProducer() {
	return {"knapsack_md",
	        {"best_of", "exact", "greedy_dominant", "greedy_surrogate"},
	        KNAPSACK_MD_PARAMETERS,
	        {"data", "item_col", "dim_col", "value_col", "weight_col", "capacity_data", "group_col", "algorithms"},
	        true,
	        "SELECT *, '{a}' AS model_id, anofox_optimize_knapsack_md_{a}(_vals, _sizes, _capv) AS _r FROM _s",
	        ") SELECT {gout}model_id, item, dim, value, weight, selected, capacity, guarantee, bound, gap, "
	        "row_number() OVER (ORDER BY _g, model_id, item, _j) AS row_order FROM (SELECT _g, model_id, _j, "
	        "_keys[_k] AS item, _dims[_j] AS dim, _vals[_k] AS value, _sizes[_k][_j] AS weight, _r.selected[_k] AS "
	        "selected, _capv[_j] AS capacity, _r.guarantee AS guarantee, _r.bound AS bound, _r.gap AS gap FROM _sol, "
	        "generate_series(1, _n) a(_k), generate_series(1, len(_capv)) b(_j)) ORDER BY row_order",
	        ") " + contract::Objectives(std::string("'items_selected', 'total_value', ") + CERTIFICATE_METRICS,
	                                    std::string("len([x FOR x IN _r.selected IF x])::DOUBLE, _r.total_value, ") +
	                                        CERTIFICATE_VALUES,
	                                    "_sol"),
	        "selection",
	        std::string("Table macro: the multi-dimensional knapsack as one row per item and dimension{schema}: the "
	                    "group column, model_id (the algorithm), item, dim, value, weight, selected, capacity, "
	                    "guarantee, bound, gap. value_col is the item's value, repeated on each of its rows (an "
	                    "error when they differ).") +
	            PRODUCER_NOTE,
	        "Table macro: the objectives of the multi-dimensional knapsack per group and algorithm{schema}: the group "
	        "column, model_id (the algorithm), metric (bound, gap, items_selected, proven_optimal, total_value), "
	        "value, conf_low, conf_high. Same arguments as knapsack_md_by.",
	        "SELECT * FROM opt_knapsack_md_by('consignment_dims', 'item', 'dim', 'value', 'amount', 'truck', "
	        "algorithms := ['greedy_dominant', 'best_of']);",
	        "SELECT * FROM opt_knapsack_md_objectives_by('consignment_dims', 'item', 'dim', 'value', 'amount', "
	        "'truck');",
	        "knapsack",
	        REQUIRES_KNAPSACK,
	        ASSUMES_KNAPSACK};
}

Producer PackVectorProducer() {
	return {"pack_vector",
	        {"best_of", "exact", "first_fit_decreasing", "next_fit"},
	        PACK_VECTOR_PARAMETERS,
	        {"data", "item_col", "dim_col", "size_col", "capacity_data", "group_col", "algorithms"},
	        false,
	        "SELECT *, '{a}' AS model_id, anofox_optimize_pack_vector_{a}(_sizes, _capv) AS _r FROM _s",
	        ") SELECT {gout}model_id, bin, item, dim, size, capacity, guarantee, bound, gap, row_number() OVER "
	        "(ORDER BY _g, model_id, bin, item, _j) AS row_order FROM (SELECT _g, model_id, _j, _r.assignment[_k] "
	        "AS bin, _keys[_k] AS item, _dims[_j] AS dim, _sizes[_k][_j] AS size, _capv[_j] AS capacity, "
	        "_r.guarantee AS guarantee, _r.bound AS bound, _r.gap AS gap FROM _sol, generate_series(1, _n) a(_k), "
	        "generate_series(1, len(_capv)) b(_j)) ORDER BY row_order",
	        ") " + contract::Objectives(std::string("'bins_used', ") + CERTIFICATE_METRICS,
	                                    std::string("_r.bins_used::DOUBLE, ") + CERTIFICATE_VALUES, "_sol"),
	        "assignment",
	        std::string("Table macro: vector bin packing as one row per item and dimension{schema}: the group column, "
	                    "model_id (the algorithm), bin (1-based), item, dim, size, capacity, guarantee, bound, gap. A "
	                    "bin fits when, in every dimension, its sizes summed in item_col order in doubles are at most "
	                    "the capacity.") +
	            PRODUCER_NOTE,
	        "Table macro: the objectives of vector bin packing per group and algorithm{schema}: the group column, "
	        "model_id (the algorithm), metric (bins_used, bound, gap, proven_optimal), value, conf_low, conf_high. "
	        "Same arguments as pack_vector_by.",
	        "SELECT * FROM opt_pack_vector_by('vm_demand', 'vm', 'resource', 'amount', 'host_size', "
	        "algorithms := ['next_fit', 'best_of']);",
	        "SELECT * FROM opt_pack_vector_objectives_by('vm_demand', 'vm', 'resource', 'amount', 'host_size');",
	        "packing",
	        REQUIRES_PACK,
	        ASSUMES_PACK};
}

} // namespace

void RegisterMultidimFunctions(ExtensionLoader &loader) {
	AddKnapsackMember(
	    loader, "greedy_dominant", GreedyDominant,
	    "Multi-dimensional 0/1 knapsack, greedy by value per DOMINANT weight: items in descending value / (the "
	    "largest of weight / capacity over dimensions), each taken if it still fits in every dimension. The "
	    "deliberately weak member: it looks at one dimension per item and is blind to complementary items (a "
	    "heavy-but-small item and a light-but-bulky one that together fill both dimensions), so it can fall far "
	    "short of the optimum; heuristic, no optimality guarantee. Solves the LP relaxation only for its bound.");
	AddKnapsackMember(
	    loader, "greedy_surrogate", GreedySurrogate,
	    "Multi-dimensional 0/1 knapsack, greedy by value per SURROGATE weight: solves the LP relaxation, weighs "
	    "each dimension by the dual price of its capacity (a dimension the LP leaves slack costs nothing), and "
	    "takes items in descending value / (sum of dual price * weight) while they fit in every dimension. When "
	    "the LP is not solved or every dual is 0, each dimension is weighed by 1 / capacity. Often better than "
	    "greedy_dominant where the dimensions trade off, but still heuristic, with no optimality guarantee, and "
	    "it can also lose to greedy_dominant.");
	AddKnapsackMember(
	    loader, "exact", ExactKnapsack,
	    "Multi-dimensional 0/1 knapsack solved exactly as a MIP (HiGHS, one binary per item). LIMIT: at most 100 "
	    "items; above that it returns guarantee 'refused' with every other field NULL (use best_of). The "
	    "solver's answer is checked by the item-order rule and, if its tolerance let a dimension run over (0.1 + "
	    "0.2 + 0.3 > 0.6 in doubles), repaired by dropping items, after which it is reported as heuristic. Hitting "
	    "anofox_optimize_time_limit returns the incumbent as guarantee 'feasible' with the solver's bound; that "
	    "answer may differ between machines.");
	AddKnapsackMember(
	    loader, "best_of", BestOfKnapsack,
	    "Multi-dimensional 0/1 knapsack: runs greedy_dominant, greedy_surrogate and, within its 100-item limit, "
	    "exact, and returns the most valuable selection, so it never loses to another member. Above 100 items it "
	    "is the better greedy answer, heuristic, with the LP bound.");
	AddPackMember(
	    loader, "next_fit", NextFitMember,
	    "Vector bin packing by next-fit, in the given item order: an item goes into the most recently opened bin "
	    "if it fits in every dimension, else into a new bin; earlier bins are never revisited. The deliberately "
	    "weak member, a poor-but-valid baseline for a search to move away from; heuristic.");
	AddPackMember(
	    loader, "first_fit_decreasing", FirstFitDecreasingMember,
	    "Vector bin packing by first-fit-decreasing: items sorted by their LARGEST normalized size (size / "
	    "capacity, maximized over dimensions; ties by the sum of normalized sizes, then item order), each put "
	    "into the first bin it fits in every dimension. Fast; ignores how dimensions complement each other, so "
	    "it can open bins that a better pairing avoids; heuristic.");
	AddPackMember(
	    loader, "exact", ExactPack,
	    "Vector bin packing solved as a MIP (HiGHS). Returns first_fit_decreasing's packing directly when that "
	    "already meets the bound; otherwise first tries, for a quarter of anofox_optimize_time_limit (at least "
	    "0.5 s), to pack into exactly the bound's bin count (optimal if found), then solves the full model: items "
	    "assigned to at most first_fit_decreasing's bin count, minimizing the bins used. LIMIT: at most 40 items; above that it returns guarantee 'refused' with every other field NULL "
	    "(use best_of). The solver's packing is checked by the item-order rule and, where its tolerance let a "
	    "bin run over, settled by moving items, after which it is reported as heuristic. Proving optimality can "
	    "take long when the bound is below the optimum: at anofox_optimize_time_limit it returns its incumbent "
	    "(guarantee 'feasible', machine-dependent) or, with none better, first_fit_decreasing's packing "
	    "(heuristic).");
	AddPackMember(
	    loader, "best_of", BestOfPack,
	    "Vector bin packing: runs next_fit, first_fit_decreasing and, within its 40-item limit, exact, and returns "
	    "the packing with the fewest bins, so it never loses to another member. Above 40 items it is the better "
	    "of next_fit and first_fit_decreasing, heuristic, with the L1 bound.");
	RegisterProducer(loader, KnapsackMdProducer());
	RegisterProducer(loader, PackVectorProducer());
}

} // namespace duckdb
