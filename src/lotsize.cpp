// lotsize.cpp — capacitated lot sizing (#41): how much of each item to make in
// each period, against capacity per resource and period, setup cost and time,
// holding cost, lot rules, an optional BOM and demand scenarios.
//
// One signature for every member (AGENTS.md):
//   lotsize_<m>(demand DOUBLE[][][] [scenario][item][period],
//               items STRUCT(holding_cost, setup_cost, setup_time, min_lot, max_lot, lot_multiple,
//                            initial_inventory, backlog_cost)[],
//               usage DOUBLE[][] [item][resource], capacity DOUBLE[][] [resource][period],
//               bom DOUBLE[][] [parent][child])
// Members: lot_for_lot (deliberately weak), silver_meal_capacitated, exact (a MIP
// through the solver wrapper, refused above a column limit) and best_of.
//
// The inventory balance is generated here, never supplied by the caller: a plan's
// inventory and backlog are computed from its production, so conservation holds by
// construction. Production is first-stage (shared by every scenario); inventory and
// backlog are the recourse of each scenario, and the cost is the mean over them.
//
// The producers lotsize_by (contract schema `plan`) and lotsize_objectives_by
// (`summary`) are registered here too, as query() text over the caller's demand,
// items, usage, capacity and BOM tables.

#include "lotsize.hpp"

#include "contract_core.hpp"
#include "duckdb_compat/list_vector.hpp"
#include "duckdb_compat/struct_vector.hpp" // guarantee.hpp needs StructChild
#include "guarantee.hpp"
#include "register_alias.hpp"
#include "settings.hpp"
#include "solver/highs_model.hpp"
#include "table_macro.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb_compat.hpp"

#ifdef ANOFOX_TELEMETRY_ENABLED
#include "telemetry.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace duckdb {

namespace {

//! exact refuses (and the heuristics skip their LP bound and duals) above this many variables.
constexpr int64_t LOTSIZE_MAX_COLUMNS = 5000;
constexpr double NONE = std::numeric_limits<double>::infinity();

// ── the instance ─────────────────────────────────────────────────────────────

struct LotItem {
	double holding = 0;
	double setup = 0;
	double setup_time = 0;
	double min_lot = 0;
	double max_lot = NONE;
	double multiple = 0; // 0: any quantity
	double initial = 0;
	double backlog = 0;
	bool can_backlog = false;
};

struct Instance {
	idx_t S = 0, N = 0, T = 0, R = 0;
	vector<vector<vector<double>>> demand; // [s][i][t]
	vector<LotItem> items;
	vector<vector<double>> usage;    // [i][r]
	vector<vector<double>> capacity; // [r][t]
	vector<vector<double>> bom;      // [p][c]; empty: no BOM
	vector<idx_t> order;             // parents before children
	vector<vector<double>> big_m;    // [i][t]: no lot ever needs more (0: the item cannot be made then)
	vector<double> loose_m;          // [i]: the same without the capacity of the period (for the duals)
	bool clear_end = true;           // backlog must be cleared by the last period (false: a prefix, see Attribute)

	bool Uses(idx_t i, idx_t r) const {
		return usage[i][r] > 0;
	}
	double Bom(idx_t p, idx_t c) const {
		return bom.empty() ? 0.0 : bom[p][c];
	}
};

std::string Num(double v) {
	if (std::isfinite(v) && v == std::floor(v) && std::fabs(v) < 1e15) {
		return std::to_string(static_cast<long long>(v));
	}
	std::ostringstream out;
	out.precision(12);
	out << v;
	return out.str();
}

std::string Ord(idx_t i) {
	return std::to_string(i + 1);
}

const vector<Value> &Children(const Value &v) {
	return ListValue::GetChildren(v);
}

double ReadNumber(const Value &v, const std::string &what, const std::string &where, bool allow_null,
                  double if_null) {
	if (v.IsNull()) {
		if (allow_null) {
			return if_null;
		}
		throw InvalidInputException("lotsize: %s is NULL (%s)", what, where);
	}
	const double x = v.GetValue<double>();
	if (!std::isfinite(x) || x < 0) {
		throw InvalidInputException("lotsize: %s must be finite and >= 0, got %s (%s)", what, Num(x), where);
	}
	return x;
}

double RoundUp(const LotItem &it, double q) {
	if (q <= 0) {
		return 0;
	}
	if (it.multiple > 0) {
		q = std::ceil(q / it.multiple - 1e-9) * it.multiple;
	}
	if (q < it.min_lot) {
		q = it.multiple > 0 ? std::ceil(it.min_lot / it.multiple - 1e-9) * it.multiple : it.min_lot;
	}
	return q;
}

//! The largest valid lot that is at most q (0 when none is).
double RoundDown(const LotItem &it, double q) {
	q = std::min(q, it.max_lot);
	if (q <= 0) {
		return 0;
	}
	if (it.multiple > 0) {
		double k = std::floor(q / it.multiple);
		if ((k + 1) * it.multiple <= q) {
			k += 1;
		}
		q = k * it.multiple;
	}
	return q < it.min_lot || q <= 0 ? 0 : q;
}

//! Parents before children (smallest index first); throws on a cycle.
vector<idx_t> BomOrder(const Instance &in) {
	vector<idx_t> parents(in.N, 0), order;
	for (idx_t p = 0; p < in.N; p++) {
		for (idx_t c = 0; c < in.N; c++) {
			if (in.Bom(p, c) > 0) {
				if (p == c) {
					throw InvalidInputException("lotsize: bom has a cycle: item %s needs itself (bom[%s][%s] = %s). "
					                            "A cyclic BOM has no production order.",
					                            Ord(p), Ord(p), Ord(p), Num(in.Bom(p, c)));
				}
				parents[c]++;
			}
		}
	}
	vector<bool> done(in.N, false);
	for (idx_t step = 0; step < in.N; step++) {
		idx_t next = in.N;
		for (idx_t i = 0; i < in.N; i++) {
			if (!done[i] && parents[i] == 0) {
				next = i;
				break;
			}
		}
		if (next == in.N) {
			idx_t first = 0;
			while (done[first]) {
				first++;
			}
			throw InvalidInputException("lotsize: bom has a cycle through item %s: a cyclic BOM has no production "
			                            "order. Fix: remove the edge that closes the loop.",
			                            Ord(first));
		}
		done[next] = true;
		order.push_back(next);
		for (idx_t c = 0; c < in.N; c++) {
			if (in.Bom(next, c) > 0) {
				parents[c]--;
			}
		}
	}
	return order;
}

Instance Parse(const Value &demand_v, const Value &items_v, const Value &usage_v, const Value &capacity_v,
               const Value &bom_v) {
	Instance in;
	const auto &scenarios = Children(demand_v);
	const auto &items = Children(items_v);
	const auto &usage = Children(usage_v);
	const auto &capacity = Children(capacity_v);
	if (scenarios.empty()) {
		throw InvalidInputException("lotsize: demand needs at least one scenario: demand[scenario][item][period]");
	}
	in.S = scenarios.size();
	in.N = items.size();
	in.R = capacity.size();
	if (in.N == 0) {
		throw InvalidInputException("lotsize: items needs at least one item");
	}
	for (idx_t s = 0; s < in.S; s++) {
		if (scenarios[s].IsNull()) {
			throw InvalidInputException("lotsize: demand has a NULL scenario %s", Ord(s));
		}
		const auto &rows = Children(scenarios[s]);
		if (rows.size() != in.N) {
			throw InvalidInputException("lotsize: demand scenario %s has %llu items, items has %llu", Ord(s),
			                            static_cast<uint64_t>(rows.size()), static_cast<uint64_t>(in.N));
		}
		vector<vector<double>> d(in.N);
		for (idx_t i = 0; i < in.N; i++) {
			if (rows[i].IsNull()) {
				throw InvalidInputException("lotsize: demand has a NULL row (scenario %s, item %s)", Ord(s), Ord(i));
			}
			const auto &cells = Children(rows[i]);
			if (s == 0 && i == 0) {
				in.T = cells.size();
				if (in.T == 0) {
					throw InvalidInputException("lotsize: demand needs at least one period");
				}
			}
			if (cells.size() != in.T) {
				throw InvalidInputException("lotsize: demand scenario %s item %s has %llu periods, the first item "
				                            "has %llu",
				                            Ord(s), Ord(i), static_cast<uint64_t>(cells.size()),
				                            static_cast<uint64_t>(in.T));
			}
			for (idx_t t = 0; t < in.T; t++) {
				const auto where = "scenario " + Ord(s) + ", item " + Ord(i) + ", period " + Ord(t);
				if (cells[t].IsNull()) {
					throw InvalidInputException("lotsize: demand has a NULL (%s). Give 0 where nothing is due.",
					                            where);
				}
				d[i].push_back(ReadNumber(cells[t], "demand", where, false, 0));
			}
		}
		in.demand.push_back(std::move(d));
	}
	for (idx_t r = 0; r < in.R; r++) {
		if (capacity[r].IsNull()) {
			throw InvalidInputException("lotsize: capacity row %s is NULL. A missing capacity is an error, never 0.",
			                            Ord(r));
		}
		const auto &cells = Children(capacity[r]);
		if (cells.size() != in.T) {
			throw InvalidInputException("lotsize: capacity row %s has %llu periods, demand has %llu", Ord(r),
			                            static_cast<uint64_t>(cells.size()), static_cast<uint64_t>(in.T));
		}
		vector<double> row;
		for (idx_t t = 0; t < in.T; t++) {
			if (cells[t].IsNull()) {
				throw InvalidInputException("lotsize: capacity has a NULL for resource %s in period %s. A missing "
				                            "capacity is an error, never 0: give the time available (0 if the "
				                            "resource is down).",
				                            Ord(r), Ord(t));
			}
			row.push_back(ReadNumber(cells[t], "capacity", "resource " + Ord(r) + ", period " + Ord(t), false, 0));
		}
		in.capacity.push_back(std::move(row));
	}

	if (usage.size() != in.N) {
		throw InvalidInputException("lotsize: usage has %llu rows, items has %llu: one row per item",
		                            static_cast<uint64_t>(usage.size()), static_cast<uint64_t>(in.N));
	}
	for (idx_t i = 0; i < in.N; i++) {
		if (usage[i].IsNull()) {
			throw InvalidInputException("lotsize: usage row %s is NULL", Ord(i));
		}
		const auto &cells = Children(usage[i]);
		if (cells.size() != in.R) {
			throw InvalidInputException("lotsize: usage row %s has %llu resources, capacity has %llu", Ord(i),
			                            static_cast<uint64_t>(cells.size()), static_cast<uint64_t>(in.R));
		}
		vector<double> row;
		for (idx_t r = 0; r < in.R; r++) {
			if (cells[r].IsNull()) {
				throw InvalidInputException("lotsize: usage has a NULL (item %s, resource %s). Give 0 where the item "
				                            "does not use the resource.",
				                            Ord(i), Ord(r));
			}
			row.push_back(ReadNumber(cells[r], "usage", "item " + Ord(i) + ", resource " + Ord(r), false, 0));
		}
		in.usage.push_back(std::move(row));
	}

	for (idx_t i = 0; i < in.N; i++) {
		if (items[i].IsNull()) {
			throw InvalidInputException("lotsize: items has a NULL item %s", Ord(i));
		}
		const auto &f = StructValue::GetChildren(items[i]);
		const auto where = "item " + Ord(i);
		LotItem it;
		it.holding = ReadNumber(f[0], "holding_cost", where, false, 0);
		it.setup = ReadNumber(f[1], "setup_cost", where, false, 0);
		it.setup_time = ReadNumber(f[2], "setup_time", where, true, 0);
		it.min_lot = ReadNumber(f[3], "min_lot", where, true, 0);
		it.max_lot = ReadNumber(f[4], "max_lot", where, true, NONE);
		it.multiple = ReadNumber(f[5], "lot_multiple", where, true, 0);
		it.initial = ReadNumber(f[6], "initial_inventory", where, true, 0);
		it.can_backlog = !f[7].IsNull();
		it.backlog = ReadNumber(f[7], "backlog_cost", where, true, 0);
		if (it.max_lot < it.min_lot) {
			throw InvalidInputException("lotsize: item %s: max_lot %s is below min_lot %s, so no lot is valid", Ord(i),
			                            Num(it.max_lot), Num(it.min_lot));
		}
		in.items.push_back(it);
	}

	if (!bom_v.IsNull() && !Children(bom_v).empty()) {
		const auto &rows = Children(bom_v);
		if (rows.size() != in.N) {
			throw InvalidInputException("lotsize: bom has %llu rows, items has %llu: bom[parent][child] is items x "
			                            "items (or [] for none)",
			                            static_cast<uint64_t>(rows.size()), static_cast<uint64_t>(in.N));
		}
		for (idx_t p = 0; p < in.N; p++) {
			if (rows[p].IsNull()) {
				throw InvalidInputException("lotsize: bom row %s is NULL", Ord(p));
			}
			const auto &cells = Children(rows[p]);
			if (cells.size() != in.N) {
				throw InvalidInputException("lotsize: bom row %s has %llu entries, items has %llu", Ord(p),
				                            static_cast<uint64_t>(cells.size()), static_cast<uint64_t>(in.N));
			}
			vector<double> row;
			for (idx_t c = 0; c < in.N; c++) {
				row.push_back(
				    ReadNumber(cells[c], "bom quantity_per", "parent " + Ord(p) + ", child " + Ord(c), false, 0));
			}
			in.bom.push_back(std::move(row));
		}
		bool any = false;
		for (auto &row : in.bom) {
			for (auto q : row) {
				any = any || q > 0;
			}
		}
		if (!any) {
			in.bom.clear();
		}
	}
	in.order = BomOrder(in);

	// big-M: one lot never needs more than the item's whole requirement over the horizon (a larger lot could be
	// cut back without raising any cost), with its parents' production at their own bounds in every period.
	vector<double> lot_bound(in.N, 0);
	for (auto i : in.order) {
		double total = 0;
		for (idx_t s = 0; s < in.S; s++) {
			double sum = 0;
			for (idx_t t = 0; t < in.T; t++) {
				sum += in.demand[s][i][t];
			}
			total = std::max(total, sum);
		}
		for (idx_t p = 0; p < in.N; p++) {
			total += in.Bom(p, i) * lot_bound[p] * static_cast<double>(in.T);
		}
		lot_bound[i] = RoundUp(in.items[i], total);
	}
	in.big_m.assign(in.N, vector<double>(in.T, 0));
	in.loose_m.assign(in.N, 0);
	for (idx_t i = 0; i < in.N; i++) {
		const auto &it = in.items[i];
		in.loose_m[i] = RoundDown(it, std::min(lot_bound[i], it.max_lot));
		for (idx_t t = 0; t < in.T; t++) {
			double m = std::min(lot_bound[i], it.max_lot);
			for (idx_t r = 0; r < in.R; r++) {
				if (in.Uses(i, r)) {
					m = std::min(m, (in.capacity[r][t] - it.setup_time) / in.usage[i][r]);
				}
			}
			in.big_m[i][t] = RoundDown(it, m);
		}
	}
	return in;
}

// ── plans and their evaluation ───────────────────────────────────────────────

struct Plan {
	vector<vector<double>> x; // [i][t]
	vector<vector<bool>> y;
	Plan(idx_t n, idx_t t) : x(n, vector<double>(t, 0.0)), y(n, vector<bool>(t, false)) {
	}
};

//! The load of resource r in period t: per item that uses r, usage * production + the setup time when it sets
//! up, summed in item order in doubles (the rule a checker uses: list_sum in item order).
double Load(const Instance &in, const Plan &p, idx_t r, idx_t t) {
	double load = 0;
	for (idx_t i = 0; i < in.N; i++) {
		if (in.Uses(i, r)) {
			load += in.usage[i][r] * p.x[i][t] + (p.y[i][t] ? in.items[i].setup_time : 0.0);
		}
	}
	return load;
}

bool PeriodFits(const Instance &in, const Plan &p, idx_t t) {
	for (idx_t r = 0; r < in.R; r++) {
		if (Load(in, p, r, t) > in.capacity[r][t]) {
			return false;
		}
	}
	return true;
}

//! Rounding noise in a quantity of this size: relative, with no absolute floor, so a shortfall is never
//! waved through because the demand is small (a floor of 1 accepted 1e-8 short at demand 1e3 as met).
double Tolerance(double scale) {
	return solver::CERTIFY_TOLERANCE * std::fabs(scale);
}

enum class Kind { PLAN, INFEASIBLE, NOT_FOUND, REFUSED };

struct Outcome {
	Kind kind = Kind::NOT_FOUND;
	Plan plan;
	vector<vector<double>> dependent;         // [i][t]
	vector<vector<vector<double>>> inv, back; // [s][i][t]
	vector<double> scenario_cost;
	double setup_cost = 0, holding_cost = 0, backlog_cost = 0, total = 0;
	vector<vector<double>> utilization; // [r][t], NAN -> NULL
	vector<vector<double>> dual;        // [r][t]; empty -> NULL
	std::string status, violated;
	Certificate cert;
	explicit Outcome(const Instance &in) : plan(in.N, in.T) {
	}
};

//! Fill the outcome's inventory, backlog and costs from its plan. False when the plan does not meet the
//! demand (a shortage where backlog is forbidden, a backlog left at the end, or a parent's assembly without
//! the child in stock).
bool Evaluate(const Instance &in, Outcome &o) {
	const auto &p = o.plan;
	o.dependent.assign(in.N, vector<double>(in.T, 0));
	for (idx_t c = 0; c < in.N; c++) {
		for (idx_t t = 0; t < in.T; t++) {
			double dep = 0;
			for (idx_t q = 0; q < in.N; q++) {
				dep += in.Bom(q, c) * p.x[q][t];
			}
			o.dependent[c][t] = dep;
		}
	}
	o.setup_cost = 0;
	for (idx_t i = 0; i < in.N; i++) {
		for (idx_t t = 0; t < in.T; t++) {
			o.setup_cost += p.y[i][t] ? in.items[i].setup : 0.0;
		}
	}
	o.inv.assign(in.S, vector<vector<double>>(in.N, vector<double>(in.T, 0)));
	o.back = o.inv;
	o.scenario_cost.assign(in.S, 0);
	double holding = 0, backlog = 0;
	for (idx_t s = 0; s < in.S; s++) {
		double hold_s = 0, back_s = 0;
		for (idx_t i = 0; i < in.N; i++) {
			const auto &it = in.items[i];
			double inv = it.initial, late = 0;
			for (idx_t t = 0; t < in.T; t++) {
				double avail = inv + p.x[i][t] - o.dependent[i][t];
				if (avail < 0) {
					if (avail < -Tolerance(p.x[i][t] + o.dependent[i][t])) {
						return false; // a parent assembles without the child in stock
					}
					avail = 0;
				}
				const double due = late + in.demand[s][i][t];
				if (avail >= due) {
					inv = avail - due;
					late = 0;
				} else {
					inv = 0;
					late = due - avail;
					const bool must_meet = !it.can_backlog || t + 1 == in.T;
					if (must_meet && late <= Tolerance(due)) {
						late = 0;
					}
					if (must_meet && late > 0) {
						return false;
					}
				}
				o.inv[s][i][t] = inv;
				o.back[s][i][t] = late;
				hold_s += it.holding * inv;
				back_s += it.backlog * late;
			}
		}
		o.scenario_cost[s] = o.setup_cost + hold_s + back_s;
		holding += hold_s;
		backlog += back_s;
	}
	o.holding_cost = holding / static_cast<double>(in.S);
	o.backlog_cost = backlog / static_cast<double>(in.S);
	o.total = o.setup_cost + o.holding_cost + o.backlog_cost;
	o.utilization.assign(in.R, vector<double>(in.T, NAN));
	for (idx_t r = 0; r < in.R; r++) {
		for (idx_t t = 0; t < in.T; t++) {
			if (in.capacity[r][t] > 0) {
				o.utilization[r][t] = Load(in, p, r, t) / in.capacity[r][t];
			}
		}
	}
	return true;
}

// ── the MIP template ─────────────────────────────────────────────────────────

struct Model {
	solver::LinearTemplate lp;
	vector<vector<int64_t>> x, y, z;      // [i][t]; z = -1 without lot_multiple
	vector<vector<int64_t>> capacity_row; // [r][t]; -1 when no item uses r
};

std::string Group(const char *kind, const std::string &a, idx_t t) {
	return std::string(kind) + "[" + a + ",p" + Ord(t) + "]";
}

//! The MIP. tight: a lot's bound includes its period's capacity (a stronger LP). Loose, only the lot rules and
//! the requirement bound a lot, so the capacity rows alone carry the capacity: their duals are not absorbed by
//! column bounds, and an infeasible model can name the capacity row that needs slack (a column bound cannot be
//! named).
//! soft_from: capacity rows of earlier periods are held hard, so an infeasible model can only be explained by
//! a capacity row of period soft_from or later (see Attribute).
Model BuildModel(const Instance &in, bool tight = true, idx_t soft_from = 0) {
	Model m;
	auto &lp = m.lp;
	const double weight = 1.0 / static_cast<double>(in.S);
	m.x.assign(in.N, vector<int64_t>(in.T, -1));
	m.y = m.x;
	m.z = m.x;
	for (idx_t i = 0; i < in.N; i++) {
		const auto &it = in.items[i];
		const auto name = "i" + Ord(i);
		for (idx_t t = 0; t < in.T; t++) {
			const double big = tight ? in.big_m[i][t] : in.loose_m[i];
			m.x[i][t] = lp.AddColumn(0.0, 0.0, big, false);
			m.y[i][t] = lp.AddColumn(it.setup, 0.0, big > 0 ? 1.0 : 0.0, true);
			if (it.multiple > 0) {
				m.z[i][t] = lp.AddColumn(0.0, 0.0, std::floor(big / it.multiple + 1e-9), true);
				solver::LinearRow row;
				row.group = Group("lot", name, t);
				row.coef = {{m.x[i][t], 1.0}, {m.z[i][t], -it.multiple}};
				row.lower = row.upper = 0;
				row.can_violate = false;
				lp.AddRow(std::move(row));
			}
			if (big > 0) {
				solver::LinearRow link;
				link.group = Group("setup", name, t);
				link.coef = {{m.x[i][t], 1.0}, {m.y[i][t], -big}};
				link.upper = 0;
				link.can_violate = false;
				lp.AddRow(std::move(link));
				if (it.min_lot > 0) {
					solver::LinearRow low;
					low.group = Group("min_lot", name, t);
					low.coef = {{m.x[i][t], 1.0}, {m.y[i][t], -it.min_lot}};
					low.lower = 0;
					low.can_violate = false;
					lp.AddRow(std::move(low));
				}
			}
		}
	}
	for (idx_t s = 0; s < in.S; s++) {
		for (idx_t i = 0; i < in.N; i++) {
			const auto &it = in.items[i];
			const auto name = "i" + Ord(i) + ",s" + Ord(s);
			int64_t inv_prev = -1, back_prev = -1;
			for (idx_t t = 0; t < in.T; t++) {
				const auto inv = lp.AddColumn(it.holding * weight, 0.0, solver::INF, false);
				int64_t back = -1;
				if (it.can_backlog) {
					// Backlog is cleared by the last period: demand is never dropped.
					back = lp.AddColumn(it.backlog * weight, 0.0, t + 1 == in.T && in.clear_end ? 0.0 : solver::INF,
					                    false);
				}
				// inv[t] - back[t] = inv[t-1] - back[t-1] + x[t] - dependent[t] - demand[t]
				solver::LinearRow bal;
				bal.group = Group("balance", name, t);
				bal.can_violate = false;
				bal.coef.emplace_back(inv, 1.0);
				if (back >= 0) {
					bal.coef.emplace_back(back, -1.0);
				}
				if (inv_prev >= 0) {
					bal.coef.emplace_back(inv_prev, -1.0);
				}
				if (back_prev >= 0) {
					bal.coef.emplace_back(back_prev, 1.0);
				}
				bal.coef.emplace_back(m.x[i][t], -1.0);
				for (idx_t p = 0; p < in.N; p++) {
					if (in.Bom(p, i) > 0) {
						bal.coef.emplace_back(m.x[p][t], in.Bom(p, i));
					}
				}
				bal.lower = bal.upper = (t == 0 ? it.initial : 0.0) - in.demand[s][i][t];
				lp.AddRow(std::move(bal));
				if (back >= 0) {
					// What is delivered (to demand or backlog) is >= 0: a parent's assembly is never backlogged.
					solver::LinearRow del;
					del.group = Group("delivery", name, t);
					del.can_violate = false;
					if (inv_prev >= 0) {
						del.coef.emplace_back(inv_prev, 1.0);
					}
					del.coef.emplace_back(m.x[i][t], 1.0);
					for (idx_t p = 0; p < in.N; p++) {
						if (in.Bom(p, i) > 0) {
							del.coef.emplace_back(m.x[p][t], -in.Bom(p, i));
						}
					}
					del.coef.emplace_back(inv, -1.0);
					del.lower = t == 0 ? -it.initial : 0.0;
					lp.AddRow(std::move(del));
				}
				inv_prev = inv;
				back_prev = back;
			}
		}
	}
	m.capacity_row.assign(in.R, vector<int64_t>(in.T, -1));
	for (idx_t r = 0; r < in.R; r++) {
		for (idx_t t = 0; t < in.T; t++) {
			solver::LinearRow cap;
			cap.group = Group("capacity", "r" + Ord(r), t);
			for (idx_t i = 0; i < in.N; i++) {
				if (in.Uses(i, r)) {
					cap.coef.emplace_back(m.x[i][t], in.usage[i][r]);
					if (in.items[i].setup_time > 0) {
						cap.coef.emplace_back(m.y[i][t], in.items[i].setup_time);
					}
				}
			}
			if (cap.coef.empty()) {
				continue;
			}
			cap.upper = in.capacity[r][t];
			cap.can_violate = t >= soft_from;
			m.capacity_row[r][t] = static_cast<int64_t>(lp.rows.size());
			lp.AddRow(std::move(cap));
		}
	}
	return m;
}

//! True when an item with a lot multiple uses resource r: its capacity rows hold a lot that the fixed-setup LP
//! cannot move (the lot count is fixed with the setup).
bool FixedLotOn(const Instance &in, idx_t r) {
	for (idx_t i = 0; i < in.N; i++) {
		if (in.items[i].multiple > 0 && in.Uses(i, r)) {
			return true;
		}
	}
	return false;
}

//! The cost saved by one more unit of each capacity, from the duals of the LP with the setups fixed. NAN (NULL)
//! on a resource an item with a lot multiple uses.
vector<vector<double>> CapacityDuals(const Instance &in, const Model &m, const std::vector<double> &row_dual) {
	if (row_dual.size() != m.lp.rows.size()) {
		return {};
	}
	vector<vector<double>> out(in.R, vector<double>(in.T, 0.0));
	for (idx_t r = 0; r < in.R; r++) {
		for (idx_t t = 0; t < in.T; t++) {
			const auto row = m.capacity_row[r][t];
			if (row >= 0 && FixedLotOn(in, r)) {
				// The lot counts are fixed too, so a multiple item's production cannot move: its row has no
				// marginal value to report, and a 0 would read as free capacity.
				out[r][t] = NAN;
			} else if (row >= 0) {
				// HiGHS: the dual of a binding <= row of a minimisation is <= 0. Report the saving, >= 0.
				const double v = -row_dual[static_cast<size_t>(row)];
				out[r][t] = std::fabs(v) < 1e-9 ? 0.0 : v;
			}
		}
	}
	return out;
}

//! The duals of the LP with this plan's setups (and lot counts) fixed.
vector<vector<double>> FixedSetupDuals(const Instance &in, const Plan &plan, const solver::SolveOptions &options) {
	auto m = BuildModel(in, false);
	if (static_cast<int64_t>(m.lp.objective.size()) > LOTSIZE_MAX_COLUMNS) {
		return {};
	}
	for (idx_t i = 0; i < in.N; i++) {
		for (idx_t t = 0; t < in.T; t++) {
			const double y = plan.y[i][t] ? 1.0 : 0.0;
			m.lp.col_lower[m.y[i][t]] = m.lp.col_upper[m.y[i][t]] = y;
			if (m.z[i][t] >= 0) {
				const double z = std::round(plan.x[i][t] / in.items[i].multiple);
				m.lp.col_lower[m.z[i][t]] = m.lp.col_upper[m.z[i][t]] = z;
			}
		}
	}
	m.lp.integer.clear();
	const auto r = solver::SolveRelaxation(m.lp, options);
	if (r.status != solver::SolveStatus::OPTIMAL) {
		return {};
	}
	return CapacityDuals(in, m, r.row_dual);
}

// ── the heuristics ───────────────────────────────────────────────────────────

//! The largest valid lot of item i in period t that fits the capacity the other items left (0 when none).
double MaxLot(const Instance &in, Plan &p, idx_t i, idx_t t) {
	const auto &it = in.items[i];
	if (in.big_m[i][t] <= 0) {
		return 0;
	}
	const double keep_x = p.x[i][t];
	const bool keep_y = p.y[i][t];
	p.x[i][t] = 0;
	p.y[i][t] = false;
	double q = it.max_lot;
	for (idx_t r = 0; r < in.R; r++) {
		if (in.Uses(i, r)) {
			const double room = in.capacity[r][t] - Load(in, p, r, t) - it.setup_time;
			q = std::min(q, room / in.usage[i][r]);
		}
	}
	q = std::isfinite(q) ? RoundDown(it, q) : RoundDown(it, in.big_m[i][t]);
	// The ordered sum in doubles is the judge: shave the analytic answer until it fits.
	for (int k = 0; q > 0 && k < 64; k++) {
		p.x[i][t] = q;
		p.y[i][t] = true;
		if (PeriodFits(in, p, t)) {
			break;
		}
		q = it.multiple > 0 ? RoundDown(it, q - it.multiple) : RoundDown(it, q - std::ldexp(std::fabs(q), -50 + k));
	}
	p.x[i][t] = keep_x;
	p.y[i][t] = keep_y;
	return q;
}

enum class Rule { LOT_FOR_LOT, SILVER_MEAL };

//! Plan every item in BOM order (parents first, so a child sees its dependent demand) against the capacity the
//! earlier items left. False when some requirement could not be placed.
bool PlanHeuristic(const Instance &in, Rule rule, Plan &p) {
	vector<bool> planned(in.N, false);
	for (auto i : in.order) {
		const auto &it = in.items[i];
		Plan reserve = p;
		// Cover-all cumulative requirement: the most any scenario needs by the end of t, net of initial stock.
		vector<double> need(in.T, 0);
		for (idx_t s = 0; s < in.S; s++) {
			double cum = 0;
			for (idx_t t = 0; t < in.T; t++) {
				double dep = 0;
				for (idx_t q = 0; q < in.N; q++) {
					dep += in.Bom(q, i) * p.x[q][t];
				}
				cum += in.demand[s][i][t] + dep;
				need[t] = std::max(need[t], cum - it.initial);
			}
		}
		// 1. Lots, forward.
		vector<double> lot(in.T, 0);
		double made = 0;
		for (idx_t t = 0; t < in.T;) {
			const double open = need[t] - made;
			if (open <= Tolerance(need[t])) {
				t++;
				continue;
			}
			idx_t last = t;
			if (rule == Rule::SILVER_MEAL) {
				// Room to grow the lot: what the planned items left, less what the items still to plan need in
				// this period for their own demand (a lot that takes it would push them into earlier periods).
				for (idx_t j = 0; j < in.N; j++) {
					if (!planned[j] && j != i) {
						double due = 0;
						for (idx_t s = 0; s < in.S; s++) {
							due = std::max(due, in.demand[s][j][t]);
						}
						reserve.x[j][t] = RoundUp(in.items[j], due);
						reserve.y[j][t] = reserve.x[j][t] > 0;
					}
				}
				const double room = MaxLot(in, reserve, i, t);
				double best = it.setup, hold = 0;
				for (idx_t k = t + 1; k < in.T; k++) {
					hold += it.holding * static_cast<double>(k - t) * std::max(0.0, need[k] - need[k - 1]);
					const double avg = (it.setup + hold) / static_cast<double>(k - t + 1);
					if (avg > best || RoundUp(it, need[k] - made) > room) {
						break;
					}
					best = avg;
					last = k;
				}
			}
			lot[t] = RoundUp(it, need[last] - made);
			made += lot[t];
			t = last + 1;
		}
		// 2. Capacity, backward: what does not fit in its period moves to the one before.
		double carry = 0;
		for (idx_t t = in.T; t-- > 0;) {
			const double want = RoundUp(it, lot[t] + carry);
			p.x[i][t] = 0;
			p.y[i][t] = false;
			if (want <= 0) {
				carry = 0;
				continue;
			}
			const double room = MaxLot(in, p, i, t);
			const double put = want <= room ? want : room;
			p.x[i][t] = put;
			p.y[i][t] = put > 0;
			carry = want - put;
		}
		if (carry > Tolerance(need.back())) {
			if (!it.can_backlog) {
				return false;
			}
			// 3. With a backlog cost: what still does not fit is made in the earliest periods with room, late.
			for (idx_t t = 0; t < in.T && carry > Tolerance(need.back()); t++) {
				const double room = MaxLot(in, p, i, t);
				if (room <= p.x[i][t]) {
					continue;
				}
				const double add = RoundDown(it, std::min(room, RoundUp(it, p.x[i][t] + carry)));
				if (add > p.x[i][t]) {
					carry -= add - p.x[i][t];
					p.x[i][t] = add;
					p.y[i][t] = true;
				}
			}
			if (carry > Tolerance(need.back())) {
				return false;
			}
		}
		planned[i] = true;
	}
	return true;
}

// ── the members ──────────────────────────────────────────────────────────────

//! The first periods of an instance, with backlog allowed to remain at the end unless they are all of it.
Instance Truncate(const Instance &in, idx_t periods) {
	Instance p = in;
	p.T = periods;
	p.clear_end = periods == in.T;
	for (auto &scenario : p.demand) {
		for (auto &row : scenario) {
			row.resize(periods);
		}
	}
	for (auto &row : p.capacity) {
		row.resize(periods);
	}
	for (auto &row : p.big_m) {
		row.resize(periods);
	}
	return p;
}

//! Which capacity row an infeasible instance violates: the first period t by which the demand cannot be met
//! (the shortest infeasible prefix, by bisection; a longer prefix only adds demand), and in it the resource that
//! needs the most slack when only period t's capacity may be exceeded. Naming the period where the demand falls
//! due, rather than whichever earlier period a least-slack solve happens to load, makes the answer stable.
std::string Attribute(const Instance &in, const solver::SolveOptions &options) {
	auto infeasible = [&](idx_t periods) {
		return solver::Solve(BuildModel(Truncate(in, periods)).lp, options).status ==
		       solver::SolveStatus::INFEASIBLE;
	};
	idx_t lo = 1, hi = in.T; // prefix hi is infeasible
	while (lo < hi) {
		const idx_t mid = lo + (hi - lo) / 2;
		if (infeasible(mid)) {
			hi = mid;
		} else {
			lo = mid + 1;
		}
	}
	const auto r = solver::Solve(BuildModel(Truncate(in, hi), false, hi - 1).lp, options);
	return r.status == solver::SolveStatus::INFEASIBLE ? r.violated : std::string();
}

//! A heuristic outcome that found no plan: 'infeasible' when the LP relaxation proves none exists, else
//! 'not_found'.
void NoPlan(const Instance &in, Outcome &o, const solver::SolveOptions &options) {
	o.kind = Kind::NOT_FOUND;
	o.status = "not_found";
	o.cert = Certificate();
	const auto m = BuildModel(in);
	const auto r = solver::SolveRelaxation(m.lp, options);
	if (r.status == solver::SolveStatus::INFEASIBLE) {
		o.kind = Kind::INFEASIBLE;
		o.status = "infeasible";
		o.violated = Attribute(in, options);
		o.cert = Certificate::ProvenInfeasible();
	}
}

double LpBound(const Instance &in, const solver::SolveOptions &options) {
	const auto m = BuildModel(in);
	const auto r = solver::SolveRelaxation(m.lp, options);
	return r.status == solver::SolveStatus::OPTIMAL ? r.objective : NAN;
}

Outcome Heuristic(const Instance &in, Rule rule, const solver::SolveOptions &options, bool certify) {
	Outcome o(in);
	if (!PlanHeuristic(in, rule, o.plan) || !Evaluate(in, o)) {
		if (certify) {
			NoPlan(in, o, options);
		} else {
			o.kind = Kind::NOT_FOUND;
		}
		return o;
	}
	o.kind = Kind::PLAN;
	o.status = "feasible";
	if (certify) {
		o.cert = Certificate::Heuristic(o.total, LpBound(in, options));
		o.dual = FixedSetupDuals(in, o.plan, options);
	} else {
		o.cert = Certificate::Heuristic(o.total);
	}
	return o;
}

//! Read the solver's plan: lots snapped to their multiple, setups where something is made, and any capacity
//! the solver's tolerance overran by a hair taken back from the largest free lot of that period.
bool ReadPlan(const Instance &in, const Model &m, const std::vector<double> &x, Plan &p) {
	for (idx_t i = 0; i < in.N; i++) {
		const auto &it = in.items[i];
		for (idx_t t = 0; t < in.T; t++) {
			double q = std::max(0.0, x[static_cast<size_t>(m.x[i][t])]);
			if (it.multiple > 0) {
				q = std::round(q / it.multiple) * it.multiple;
			} else if (std::fabs(q - std::round(q)) <= Tolerance(q)) {
				q = std::round(q);
			}
			if (q <= Tolerance(in.big_m[i][t])) {
				q = 0;
			}
			p.x[i][t] = q;
			p.y[i][t] = q > 0;
		}
	}
	for (idx_t t = 0; t < in.T; t++) {
		for (int k = 0; k < 64 && !PeriodFits(in, p, t); k++) {
			idx_t worst = in.N;
			for (idx_t i = 0; i < in.N; i++) {
				if (p.x[i][t] > 0 && in.items[i].multiple == 0 && (worst == in.N || p.x[i][t] > p.x[worst][t])) {
					worst = i;
				}
			}
			if (worst == in.N) {
				return false;
			}
			p.x[worst][t] -= std::ldexp(std::max(1.0, p.x[worst][t]), -50 + k);
		}
		if (!PeriodFits(in, p, t)) {
			return false;
		}
	}
	return true;
}

//! The plan for the setups the MIP decided, re-solved with those setups FIXED. The setup link is
//! x <= big_m * y, and the solver accepts y as integral within its tolerance (1e-6): with a big big_m a lot
//! can ride on y = 9e-9 and pay almost none of its setup. Reading that lot (y = q > 0) then charged the full
//! setup the solver never paid, and the costlier plan was labelled 'exact' (horizon demand 1e8: 2000
//! against 1180). Rounding y first and producing only where a setup was really decided removes the leak.
bool FixedSetupPlan(const Instance &in, const Model &m, const std::vector<double> &x,
                    const solver::SolveOptions &options, Outcome &o) {
	auto fixed = BuildModel(in);
	for (idx_t i = 0; i < in.N; i++) {
		for (idx_t t = 0; t < in.T; t++) {
			const auto col = m.y[i][t];
			const double y = x[static_cast<size_t>(col)] > 0.5 ? 1.0 : 0.0;
			fixed.lp.col_lower[fixed.y[i][t]] = fixed.lp.col_upper[fixed.y[i][t]] = y;
		}
	}
	const auto r = solver::Solve(fixed.lp, options);
	if (r.status != solver::SolveStatus::OPTIMAL && r.status != solver::SolveStatus::FEASIBLE) {
		return false;
	}
	return ReadPlan(in, fixed, r.x, o.plan) && Evaluate(in, o);
}

Outcome Exact(const Instance &in, const solver::SolveOptions &options) {
	Outcome o(in);
	const auto m = BuildModel(in);
	const auto r = solver::Solve(m.lp, options);
	if (r.status == solver::SolveStatus::REFUSED) {
		o.kind = Kind::REFUSED;
		o.cert = Certificate::Refused();
		return o;
	}
	if (r.status == solver::SolveStatus::INFEASIBLE) {
		o.kind = Kind::INFEASIBLE;
		o.status = "infeasible";
		o.violated = Attribute(in, options);
		o.cert = Certificate::ProvenInfeasible();
		return o;
	}
	// Two readings of the solver's answer: its lots as they are (setups where something is made), and the
	// plan re-solved with its rounded setups fixed. The cheaper plan that meets the demand is the answer.
	Outcome fixed(in);
	const bool fixed_ok = FixedSetupPlan(in, m, r.x, options, fixed);
	const bool read_ok = ReadPlan(in, m, r.x, o.plan) && Evaluate(in, o);
	if (fixed_ok && (!read_ok || fixed.total < o.total)) {
		o = std::move(fixed);
	} else if (!read_ok) {
		o.kind = Kind::NOT_FOUND;
		o.status = "not_found";
		o.cert = Certificate();
		return o;
	}
	o.kind = Kind::PLAN;
	o.dual = FixedSetupDuals(in, o.plan, options);
	// The claim is judged on the plan actually returned, against the solver's dual bound: a plan that does
	// not meet it is 'feasible' with the real gap, never 'exact' by the solver's word alone.
	const double bound = r.status == solver::SolveStatus::OPTIMAL ? r.objective : r.bound;
	const bool has_bound = r.status == solver::SolveStatus::OPTIMAL || r.has_bound;
	if (has_bound && (o.total <= bound || solver::Agrees(o.total, bound, solver::SOLVER_CERTIFY_TOLERANCE))) {
		o.status = "optimal";
		o.cert = Certificate::Exact(o.total);
	} else {
		o.status = "feasible";
		o.cert = Certificate();
		o.cert.guarantee = Guarantee::FEASIBLE;
		if (has_bound) {
			o.cert.bound = bound;
			o.cert.gap = solver::RelativeGap(o.total, bound);
		}
	}
	return o;
}

Outcome LotForLot(const Instance &in, const solver::SolveOptions &options) {
	return Heuristic(in, Rule::LOT_FOR_LOT, options, true);
}

Outcome SilverMeal(const Instance &in, const solver::SolveOptions &options) {
	return Heuristic(in, Rule::SILVER_MEAL, options, true);
}

Outcome BestOf(const Instance &in, const solver::SolveOptions &options) {
	auto exact = Exact(in, options);
	if (exact.kind == Kind::INFEASIBLE) {
		return exact;
	}
	Outcome best = exact;
	bool from_exact = exact.kind == Kind::PLAN;
	for (auto rule : {Rule::SILVER_MEAL, Rule::LOT_FOR_LOT}) {
		auto h = Heuristic(in, rule, options, false);
		if (h.kind == Kind::PLAN && (best.kind != Kind::PLAN || h.total < best.total)) {
			best = std::move(h);
			from_exact = false;
		}
	}
	if (best.kind != Kind::PLAN) {
		// exact was refused and no heuristic placed everything: prove infeasibility when the LP can.
		NoPlan(in, best, options);
		return best;
	}
	if (!from_exact) {
		// A heuristic plan: above exact's limit (with the LP bound when the LP is within it), or cheaper than a
		// solve its time limit stopped (with that solve's bound).
		const double bound = exact.kind == Kind::PLAN ? exact.cert.bound : LpBound(in, options);
		best.cert = Certificate::Heuristic(best.total, bound);
		best.dual = FixedSetupDuals(in, best.plan, options);
	}
	return best;
}

using Member = Outcome (*)(const Instance &, const solver::SolveOptions &);

// ── the result ───────────────────────────────────────────────────────────────

LogicalType D1() {
	return LogicalType::LIST(LogicalType::DOUBLE);
}
LogicalType D2() {
	return LogicalType::LIST(D1());
}
LogicalType D3() {
	return LogicalType::LIST(D2());
}

LogicalType ItemsType() {
	child_list_t<LogicalType> f;
	for (auto name : {"holding_cost", "setup_cost", "setup_time", "min_lot", "max_lot", "lot_multiple",
	                  "initial_inventory", "backlog_cost"}) {
		f.emplace_back(name, LogicalType::DOUBLE);
	}
	return LogicalType::LIST(LogicalType::STRUCT(std::move(f)));
}

LogicalType ResultType() {
	child_list_t<LogicalType> f = {{"production", D2()},
	                               {"setup", LogicalType::LIST(LogicalType::LIST(LogicalType::BOOLEAN))},
	                               {"dependent_demand", D2()},
	                               {"inventory", D3()},
	                               {"backlog", D3()},
	                               {"utilization", D2()},
	                               {"capacity_dual", D2()},
	                               {"setup_cost", LogicalType::DOUBLE},
	                               {"holding_cost", LogicalType::DOUBLE},
	                               {"backlog_cost", LogicalType::DOUBLE},
	                               {"total_cost", LogicalType::DOUBLE},
	                               {"scenario_cost", D1()},
	                               {"status", LogicalType::VARCHAR},
	                               {"violated", LogicalType::VARCHAR}};
	AppendCertificateFields(f);
	return LogicalType::STRUCT(std::move(f));
}

Value Number(double v) {
	return std::isfinite(v) ? Value::DOUBLE(v + 0.0) : Value(LogicalType::DOUBLE);
}

Value Doubles(const vector<double> &v) {
	vector<Value> out;
	for (auto x : v) {
		out.push_back(Number(x));
	}
	return Value::LIST(LogicalType::DOUBLE, std::move(out));
}

Value Doubles2(const vector<vector<double>> &v) {
	vector<Value> out;
	for (auto &row : v) {
		out.push_back(Doubles(row));
	}
	return Value::LIST(D1(), std::move(out));
}

Value Doubles3(const vector<vector<vector<double>>> &v) {
	vector<Value> out;
	for (auto &m : v) {
		out.push_back(Doubles2(m));
	}
	return Value::LIST(D2(), std::move(out));
}

Value Bools2(const vector<vector<bool>> &v) {
	vector<Value> out;
	for (auto &row : v) {
		vector<Value> cells;
		for (bool b : row) {
			cells.push_back(Value::BOOLEAN(b));
		}
		out.push_back(Value::LIST(LogicalType::BOOLEAN, std::move(cells)));
	}
	return Value::LIST(LogicalType::LIST(LogicalType::BOOLEAN), std::move(out));
}

Value ToValue(const Outcome &o) {
	const auto type = ResultType();
	vector<Value> v;
	for (auto &f : StructType::GetChildTypes(type)) {
		v.emplace_back(f.second);
	}
	if (o.kind == Kind::PLAN) {
		v[0] = Doubles2(o.plan.x);
		v[1] = Bools2(o.plan.y);
		v[2] = Doubles2(o.dependent);
		v[3] = Doubles3(o.inv);
		v[4] = Doubles3(o.back);
		v[5] = Doubles2(o.utilization);
		if (!o.dual.empty()) {
			v[6] = Doubles2(o.dual);
		}
		v[7] = Number(o.setup_cost);
		v[8] = Number(o.holding_cost);
		v[9] = Number(o.backlog_cost);
		v[10] = Number(o.total);
		v[11] = Doubles(o.scenario_cost);
	}
	if (o.kind != Kind::REFUSED) {
		v[12] = Value(o.status);
		if (!o.violated.empty()) {
			v[13] = Value(o.violated);
		}
		v[15] = Number(o.cert.bound);
		v[16] = Number(o.cert.gap);
	}
	v[14] = Value(std::string(GuaranteeName(o.cert.guarantee)));
	return Value::STRUCT(type, std::move(v));
}

// ── registration ─────────────────────────────────────────────────────────────

const char *const REQUIRES = "demand per item and period (and scenario); per item a holding cost and a setup cost; "
                             "the capacity each unit uses per resource; the capacity of every resource in every "
                             "period. Optional: setup time, min/max lot, lot multiple, initial inventory, backlog "
                             "cost, a BOM.";
const char *const ASSUMES = "Lead time 0 (a period's production serves that period, its parents' assembly "
                            "included); holding is charged on end-of-period stock; no variable production cost; "
                            "demand is met on time, or with a backlog cost late but by the last period; demand "
                            "scenarios are equally likely and production is decided before any is known.";

const char *const SIGNATURE =
    " Capacitated lot sizing: how much of each item to make in each period. demand[scenario][item][period] (one "
    "scenario for a deterministic plan); items[i] = {holding_cost, setup_cost, setup_time, min_lot, max_lot, "
    "lot_multiple, initial_inventory, backlog_cost}, where NULL means no setup time, no lot rule, no initial stock, "
    "backlog forbidden (holding_cost and setup_cost are required); usage[item][resource] = capacity used per unit "
    "(> 0: the item uses the resource); capacity[resource][period], where a NULL is an error, never 0; "
    "bom[parent][child] = units of child per parent ([] or NULL: no BOM). Lead time 0. A lot is a multiple of "
    "lot_multiple, at least min_lot and at most max_lot; a setup costs setup_cost and takes setup_time on every "
    "resource the item uses. Holding is charged on end-of-period stock. Without backlog_cost every demand is met "
    "on time; with it, demand may be met late at backlog_cost per unit and period, but by the last period. A "
    "resource fits a period when its load -- per item, usage * production plus the setup time when it sets up, "
    "summed in item order in doubles -- is within capacity, with no tolerance. Returns production and setup "
    "[item][period], dependent_demand [item][period] (what parents' production draws), inventory and backlog "
    "[scenario][item][period], utilization [resource][period] (load / capacity, NULL at capacity 0), "
    "capacity_dual [resource][period]: the cost saved by one more unit of capacity in the LP with the setups fixed "
    "at this plan (a sensitivity of that LP, not of the integer problem; NULL above 5000 variables; NULL on a "
    "resource an item with a lot_multiple uses, in every period, because that LP fixes the lot counts too, so the "
    "item's production cannot move and the row has no marginal value to report), setup_cost, "
    "holding_cost, backlog_cost, total_cost (the mean over the scenarios), scenario_cost per scenario, status "
    "('optimal', 'feasible', 'infeasible', 'not_found': a heuristic placed no plan, which does not prove there is "
    "none), violated (when infeasible: the capacity row 'capacity[r<resource>,p<period>]' of the first period by "
    "which the demand cannot be met, on the resource that needs the most slack there), and guarantee, bound (on "
    "the total cost) and gap. An infeasible result has no plan, guarantee 'exact' (proven by the MIP or its LP "
    "relaxation) and NULL bound and gap. With more than one scenario this is a two-stage sample average "
    "approximation: production and setups are decided before the scenario is known and shared by all; inventory "
    "and backlog are each scenario's recourse; the costs are the mean over the given, equally likely scenarios. "
    "The plan is optimal for that sample, not for the demand distribution, and the model grows with the number of "
    "scenarios.";

void AddMember(ExtensionLoader &loader, const std::string &short_name, Member member, const std::string &text) {
	const std::string canonical = "anofox_optimize_lotsize_" + short_name;
	const std::string description = text + SIGNATURE;
	for (const auto &name : {canonical, "opt_lotsize_" + short_name}) {
		ScalarFunction fn(duckdb_compat::FunctionName(name), {D3(), ItemsType(), D2(), D2(), D2()}, ResultType(),
		                  [member, name](DataChunk &args, ExpressionState &state, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
			                  PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
			                  const auto options = ReadSolveOptions(state.GetContext(), LOTSIZE_MAX_COLUMNS);
			                  result.SetVectorType(VectorType::FLAT_VECTOR);
			                  for (idx_t row = 0; row < args.size(); row++) {
				                  const auto d = args.data[0].GetValue(row);
				                  const auto it = args.data[1].GetValue(row);
				                  const auto u = args.data[2].GetValue(row);
				                  const auto c = args.data[3].GetValue(row);
				                  if (d.IsNull() || it.IsNull() || u.IsNull() || c.IsNull()) {
					                  result.SetValue(row, Value(result.GetType()));
					                  continue;
				                  }
				                  const auto in = Parse(d, it, u, c, args.data[4].GetValue(row));
				                  result.SetValue(row, ToValue(member(in, options)));
			                  }
			                  FinishResult(args, result);
		                  });
		duckdb_compat::SetNullHandling(fn, FunctionNullHandling::SPECIAL_HANDLING);
		const auto example = name + "([[[30.0, 20.0, 40.0]]], [{'holding_cost': 0.5, 'setup_cost': 60.0, "
		                            "'setup_time': 20.0, 'min_lot': NULL, 'max_lot': NULL, 'lot_multiple': 10.0, "
		                            "'initial_inventory': 0.0, 'backlog_cost': NULL}], [[1.0]], [[140.0, 140.0, "
		                            "60.0]], [])";
		RegisterScalarOrAlias(loader, std::move(fn), description, example, name == canonical ? "" : canonical,
		                      {"demand", "items", "usage", "capacity", "bom"}, {"optimize", "lotsize"});
		contract::RegisterFunctionTags(name, {{"anofox.requires", REQUIRES}, {"anofox.assumes", ASSUMES}});
	}
}

// ── the producers ────────────────────────────────────────────────────────────

//! As contract::Dyn, with this family's placeholders: {demand} {items} {usage} {capacity} {bom} (the table
//! arguments as given), {sin} (the scenario column as an input expression), {sout} (its output select item),
//! {back} (the backlog_cost argument as a DOUBLE literal), {a} (the algorithm). A brace followed by a quote is a
//! struct literal, not a placeholder.
std::string Expr(const std::string &token) {
	if (token == "demand" || token == "items" || token == "usage" || token == "capacity") {
		return token + "_data";
	}
	if (token == "bom") {
		return "coalesce(bom_data, '(SELECT NULL AS parent_material_id, NULL AS child_material_id, "
		       "NULL::DOUBLE AS quantity_per WHERE false)')";
	}
	if (token == "sin") {
		return "CASE WHEN scenario_col IS NULL THEN 'NULL' ELSE " + contract::Q("scenario_col") + " END";
	}
	if (token == "sout") {
		return "CASE WHEN scenario_col IS NULL THEN '' ELSE 'sc._sv AS ' || " + contract::Q("scenario_col") +
		       " || ', ' END";
	}
	if (token == "back") {
		return "coalesce('CAST(''' || CAST(backlog_cost AS DOUBLE)::VARCHAR || ''' AS DOUBLE)', 'NULL::DOUBLE')";
	}
	if (token == "a") {
		return "_a";
	}
	throw InternalException("lotsize: unknown placeholder {%s}", token);
}

std::string Text(const std::string &sql) {
	std::string out = "'";
	for (size_t i = 0; i < sql.size(); i++) {
		if (sql[i] == '{' && sql.compare(i, 2, "{'") != 0) {
			const auto end = sql.find('}', i);
			out += "' || " + Expr(sql.substr(i + 1, end - i - 1)) + " || '";
			i = end;
		} else {
			out += sql[i] == '\'' ? std::string("''") : std::string(1, sql[i]);
		}
	}
	return out + "'";
}

const char *const FN = "opt_lotsize_by";

std::string Prefix() {
	const std::string f = FN;
	return "WITH _it0 AS (SELECT * FROM (FROM {items}) UNION ALL BY NAME SELECT NULL::DOUBLE AS setup_time, "
	       "NULL::DOUBLE AS min_lot, NULL::DOUBLE AS max_lot, NULL::DOUBLE AS lot_multiple, NULL::DOUBLE AS "
	       "initial_inventory, NULL::DOUBLE AS backlog_cost WHERE false), "
	       "_it AS (SELECT item, _i, CASE WHEN item IS NULL THEN error('" +
	       f +
	       ": items_data has a NULL item. Fix: give every item an id.') "
	       "WHEN count(*) OVER (PARTITION BY item) > 1 THEN error('" +
	       f +
	       ": item ''' || item::VARCHAR || ''' appears more than once in items_data. Fix: keep one row per item.') "
	       "WHEN holding_cost IS NULL OR setup_cost IS NULL THEN error('" +
	       f +
	       ": item ''' || item::VARCHAR || ''' has no holding_cost or setup_cost in items_data. Fix: give both (0 "
	       "is a value).') "
	       "ELSE {'holding_cost': CAST(holding_cost AS DOUBLE), 'setup_cost': CAST(setup_cost AS DOUBLE), "
	       "'setup_time': CAST(setup_time AS DOUBLE), 'min_lot': CAST(min_lot AS DOUBLE), 'max_lot': CAST(max_lot "
	       "AS DOUBLE), 'lot_multiple': CAST(lot_multiple AS DOUBLE), 'initial_inventory': CAST(initial_inventory "
	       "AS DOUBLE), 'backlog_cost': coalesce(CAST(backlog_cost AS DOUBLE), {back})} END AS _spec "
	       "FROM (SELECT *, row_number() OVER (ORDER BY item) AS _i FROM _it0)), "
	       "_dm AS (SELECT {sin} AS _sv, item, period, CAST(qty AS DOUBLE) AS qty FROM (FROM {demand})), "
	       "_per AS (SELECT period, row_number() OVER (ORDER BY period) AS _t FROM (SELECT period FROM _dm WHERE "
	       "period IS NOT NULL UNION SELECT period FROM (FROM {capacity}) WHERE period IS NOT NULL)), "
	       "_res AS (SELECT resource, row_number() OVER (ORDER BY resource) AS _r FROM (SELECT resource FROM (FROM "
	       "{usage}) WHERE resource IS NOT NULL UNION SELECT resource FROM (FROM {capacity}) WHERE resource IS NOT "
	       "NULL)), "
	       "_sc AS (SELECT _sv, row_number() OVER (ORDER BY _sv) AS _s FROM (SELECT DISTINCT _sv FROM _dm)), "
	       "_dmc AS (SELECT s._s, i._i, p._t, CASE WHEN d.period IS NULL THEN error('" +
	       f +
	       ": demand_data has a NULL period. Fix: give every demand row a period.') WHEN i._i IS NULL THEN error('" +
	       f +
	       ": item ''' || coalesce(d.item::VARCHAR, 'NULL') || ''' in demand_data is not in items_data. Fix: add "
	       "it to items_data, or drop its demand.') "
	       "WHEN count(*) OVER (PARTITION BY d._sv, d.item, d.period) > 1 THEN error('" +
	       f +
	       ": the demand of item ''' || d.item::VARCHAR || ''' in period ' || d.period::VARCHAR || CASE WHEN d._sv "
	       "IS NULL THEN '' ELSE ' of scenario ''' || d._sv::VARCHAR || '''' END || ' appears more than once in "
	       "demand_data. Fix: keep one row per item and period (and scenario).') "
	       "WHEN d.qty IS NULL THEN error('" +
	       f +
	       ": the demand of item ''' || d.item::VARCHAR || ''' in period ' || d.period::VARCHAR || ' is NULL. Fix: "
	       "give 0, or drop the row.') ELSE d.qty END AS qty "
	       "FROM _dm d LEFT JOIN _it i ON d.item = i.item LEFT JOIN _per p ON d.period = p.period "
	       "LEFT JOIN _sc s ON d._sv IS NOT DISTINCT FROM s._sv), "
	       "_d AS (SELECT CASE WHEN (SELECT count(qty) FROM _dmc) >= 0 THEN list(_m ORDER BY _s) END AS _demand "
	       "FROM (SELECT _s, list(_row ORDER BY _i) AS _m FROM (SELECT s._s, i._i, list(coalesce(d.qty, 0.0) ORDER "
	       "BY p._t) AS _row FROM _sc s CROSS JOIN _it i CROSS JOIN _per p LEFT JOIN _dmc d ON d._s = s._s AND "
	       "d._i = i._i AND d._t = p._t GROUP BY s._s, i._i) GROUP BY _s)), "
	       "_il AS (SELECT list(_spec ORDER BY _i) AS _items FROM _it), "
	       "_um AS (SELECT i._i, r._r, CASE WHEN i._i IS NULL THEN error('" +
	       f +
	       ": item ''' || coalesce(u.item::VARCHAR, 'NULL') || ''' in usage_data is not in items_data. Fix: add it "
	       "to items_data, or drop its usage.') "
	       "WHEN count(*) OVER (PARTITION BY u.item, u.resource) > 1 THEN error('" +
	       f +
	       ": the usage of item ''' || u.item::VARCHAR || ''' on resource ''' || u.resource::VARCHAR || ''' appears "
	       "more than once in usage_data. Fix: keep one row per item and resource.') "
	       "ELSE CAST(u.time_per_unit AS DOUBLE) END AS tpu "
	       "FROM (FROM {usage}) u LEFT JOIN _it i ON u.item = i.item LEFT JOIN _res r ON u.resource = r.resource), "
	       "_ul AS (SELECT CASE WHEN (SELECT count(tpu) FROM _um) >= 0 THEN list(_row ORDER BY _i) END AS _usage "
	       "FROM (SELECT i._i, list(coalesce(m.tpu, 0.0) ORDER BY r._r) AS _row FROM _it i CROSS JOIN _res r LEFT "
	       "JOIN _um m ON m._i = i._i AND m._r = r._r GROUP BY i._i)), "
	       "_cm AS (SELECT c.resource, c.period, CASE WHEN count(*) OVER (PARTITION BY c.resource, c.period) > 1 "
	       "THEN error('" +
	       f +
	       ": the capacity of resource ''' || c.resource::VARCHAR || ''' in period ' || c.period::VARCHAR || ' "
	       "appears more than once in capacity_data. Fix: keep one row per resource and period.') ELSE "
	       "CAST(c.available AS DOUBLE) END AS avail FROM (FROM {capacity}) c), "
	       "_cl AS (SELECT CASE WHEN count(*) = 0 THEN error('" +
	       f +
	       ": usage_data and capacity_data name no resource. Fix: give at least one resource, its usage per unit "
	       "and its capacity.') ELSE list(_row ORDER BY _r) END AS _capacity, list(resource ORDER BY _r) AS "
	       "_rnames FROM (SELECT r._r, r.resource, list(CASE WHEN m.avail IS NULL THEN error('" +
	       f +
	       ": capacity_data has no row for resource ''' || r.resource::VARCHAR || ''' in period ' || "
	       "p.period::VARCHAR || '. Fix: give its available capacity in every period (0 when it is down); a "
	       "missing capacity is never read as 0.') ELSE m.avail END ORDER BY p._t) AS _row FROM _res r CROSS JOIN "
	       "_per p LEFT JOIN _cm m ON m.resource = r.resource AND m.period = p.period GROUP BY r._r, r.resource)), "
	       "_bm AS (SELECT a._i AS _p, c._i AS _c, CASE WHEN a._i IS NULL OR c._i IS NULL THEN error('" +
	       f +
	       ": bom_data names ''' || coalesce(CASE WHEN a._i IS NULL THEN b.parent_material_id::VARCHAR END, "
	       "b.child_material_id::VARCHAR, 'NULL') || ''', which is not in items_data. Fix: add it to items_data.') "
	       "WHEN count(*) OVER (PARTITION BY b.parent_material_id, b.child_material_id) > 1 THEN error('" +
	       f +
	       ": the BOM edge ''' || b.parent_material_id::VARCHAR || ''' -> ''' || b.child_material_id::VARCHAR || "
	       "''' appears more than once in bom_data. Fix: keep one row per parent and child.') ELSE "
	       "CAST(b.quantity_per AS DOUBLE) END AS q FROM (FROM {bom}) b LEFT JOIN _it a ON b.parent_material_id = "
	       "a.item LEFT JOIN _it c ON b.child_material_id = c.item), "
	       "_bl AS (SELECT CASE WHEN (SELECT count(q) FROM _bm) >= 0 THEN list(_row ORDER BY _p) END AS _bom FROM "
	       "(SELECT a._i AS _p, list(coalesce(m.q, 0.0) ORDER BY c._i) AS _row FROM _it a CROSS JOIN _it c LEFT JOIN "
	       "_bm m ON m._p = a._i AND m._c = c._i GROUP BY a._i)), "
	       "_pl AS (SELECT list(period ORDER BY _t) AS _pnames FROM _per), "
	       "_sol AS (";
}

const char *const CALL = "SELECT '{a}' AS model_id, anofox_optimize_lotsize_{a}(_demand, _items, _usage, _capacity, "
                         "_bom) AS _r, _demand, _rnames, _pnames FROM _d, _il, _ul, _cl, _bl, _pl";

// The violated row with the caller's names: capacity[r2,p3] -> capacity[oven,p<the third period>].
const char *const NAMED =
    "), _v AS (SELECT *, CASE WHEN regexp_matches(_r.violated, '^capacity\\[r[0-9]+,p[0-9]+\\]$') THEN 'capacity[' "
    "|| _rnames[CAST(regexp_extract(_r.violated, 'r([0-9]+),', 1) AS BIGINT)]::VARCHAR || ',p' || "
    "_pnames[CAST(regexp_extract(_r.violated, ',p([0-9]+)\\]', 1) AS BIGINT)]::VARCHAR || ']' ELSE _r.violated END "
    "AS _viol FROM _sol) ";

std::string LongTail() {
	return std::string(NAMED) +
	       "SELECT model_id, it.item, p.period, {sout}_demand[sc._s][it._i][p._t] AS demand, "
	       "_r.dependent_demand[it._i][p._t] AS dependent_demand, _r.production[it._i][p._t] AS production, "
	       "_r.setup[it._i][p._t] AS setup, _r.inventory[sc._s][it._i][p._t] AS inventory, "
	       "_r.backlog[sc._s][it._i][p._t] AS backlog, _r.status AS status, _viol AS violated, _r.guarantee AS "
	       "guarantee, _r.bound AS bound, _r.gap AS gap, row_number() OVER (ORDER BY model_id, it._i, p._t, sc._s) "
	       "AS row_order FROM _v, _it it, _per p, _sc sc ORDER BY row_order";
}

std::string ObjectivesTail() {
	return std::string(NAMED) +
	       "SELECT model_id, metric, value, NULL::DOUBLE AS conf_low, NULL::DOUBLE AS conf_high, row_number() OVER "
	       "(ORDER BY model_id, metric) AS row_order FROM (SELECT model_id, unnest(['backlog_cost', 'bound', 'gap', "
	       "'holding_cost', 'proven_optimal', 'setup_cost', 'setups', 'total_cost']) AS metric, "
	       "unnest([_r.backlog_cost, _r.bound, _r.gap, _r.holding_cost, CASE WHEN _r.guarantee = 'exact' AND _r.bound IS NOT NULL "
	       "THEN 1.0 ELSE 0.0 END, _r.setup_cost, CAST(list_sum(CAST(flatten(_r.setup) AS INTEGER[])) AS DOUBLE), "
	       "_r.total_cost]) AS value FROM _v UNION ALL SELECT model_id, 'utilization[' || _rnames[a.r]::VARCHAR || "
	       "',p' || _pnames[b.t]::VARCHAR || ']', _r.utilization[a.r][b.t] FROM _v, range(1, len(_rnames) + 1) "
	       "a(r), range(1, len(_pnames) + 1) b(t)) ORDER BY row_order";
}

const char *const BY_PARAMETERS[] = {"demand_data", "items_data", "usage_data", "capacity_data", nullptr};
const char *const BY_DEFAULTS[] = {"bom_data=NULL", "scenario_col=NULL", "backlog_cost=NULL",
                                   "algorithms=['best_of']", nullptr};

const char *const TABLES =
    " demand_data: item, period, qty (plus the column named by scenario_col, one demand per scenario; a missing "
    "row is 0); items_data: item, holding_cost, setup_cost and optionally setup_time, min_lot, max_lot, "
    "lot_multiple, initial_inventory, backlog_cost (a missing column or NULL means none; backlog_cost := is the "
    "default for an item with none); usage_data: item, resource, time_per_unit; capacity_data: resource, period, "
    "available -- every resource needs a row for every period, a missing one is an error, never 0; bom_data: "
    "parent_material_id, child_material_id, quantity_per (anofox-similarity's shape; lead time 0; a cyclic BOM is "
    "an error). Each table argument is a table name or a '(SELECT ...)' string. Items are ordered by id, periods "
    "by value. The whole input is one instance, solved by every lotsize_* algorithm in algorithms (default "
    "['best_of']). violated names the capacity row as capacity[<resource>,p<period>].";

void RegisterProducers(ExtensionLoader &loader) {
	contract::Family family;
	family.name = "lotsize";
	family.algorithms = {"best_of", "exact", "lot_for_lot", "silver_meal_capacitated"};
	const auto algorithms = contract::CheckedAlgorithms(FN, family);
	const auto body = [&](const std::string &tail) {
		return "SELECT * FROM query(" + Text(Prefix()) + " || array_to_string([" + Text(CALL) + " FOR _a IN " +
		       algorithms + "], ' UNION ALL ') || " + Text(tail) + ")";
	};
	const vector<std::string> names = {"demand_data", "items_data",   "usage_data",   "capacity_data",
	                                   "bom_data",    "scenario_col", "backlog_cost", "algorithms"};
	struct Producer {
		std::string suffix, output, tail, description, example;
	};
	const vector<Producer> producers = {
	    {"lotsize_by", "plan", LongTail(),
	     "Table macro: a lot-sizing plan as one row per item and period (and scenario) (the anofox integration "
	     "contract's `plan` schema, for anofox_plot): model_id (the algorithm), item, period, [the scenario "
	     "column], demand, dependent_demand, production, setup, inventory, backlog, status, violated, guarantee, "
	     "bound, gap, row_order. Production and setup are shared by every scenario; inventory and backlog are per "
	     "scenario. When a plan is infeasible or refused, its rows carry the status and NULL plan columns." +
	         std::string(TABLES),
	     "SELECT * FROM opt_lotsize_by('lot_demand', 'lot_items', 'lot_usage', 'lot_capacity', "
	     "algorithms := ['lot_for_lot', 'best_of']);"},
	    {"lotsize_objectives_by", "summary", ObjectivesTail(),
	     "Table macro: the objectives of lot sizing per algorithm (the anofox integration contract's `summary` "
	     "schema): model_id (the algorithm), metric (backlog_cost, bound, gap, holding_cost, proven_optimal, "
	     "setup_cost, setups, total_cost, and utilization[<resource>,p<period>] for every resource and period), "
	     "value, conf_low, conf_high. Costs are the mean over the scenarios; bound and gap are NULL when unknown. "
	     "Same arguments as lotsize_by.",
	     "SELECT * FROM opt_lotsize_objectives_by('lot_demand', 'lot_items', 'lot_usage', 'lot_capacity');"},
	};
	for (auto &p : producers) {
		const std::string canonical = "anofox_optimize_" + p.suffix;
		const auto text = body(p.tail);
		for (const auto &name : {canonical, "opt_" + p.suffix}) {
			auto info = anofox_optimize::MakeTableMacroInfo(name, BY_PARAMETERS, BY_DEFAULTS, text.c_str());
			info->temporary = true;
			info->internal = true;
			info->alias_of = duckdb_compat::Ident(name == canonical ? std::string() : canonical);
			FunctionDescription fd;
			fd.parameter_names = names;
			fd.description = p.description;
			fd.examples = {p.example};
			fd.categories = {"optimize", "lotsize"};
			info->descriptions.push_back(std::move(fd));
			loader.RegisterFunction(*info);
			contract::RegisterFunctionTags(name, {{"anofox.contract", contract::PRODUCER_CONTRACT_VERSION},
			                                      {"anofox.output", p.output},
			                                      {"anofox.requires", REQUIRES},
			                                      {"anofox.assumes", ASSUMES}});
		}
	}
}

} // namespace

void RegisterLotsizeFunctions(ExtensionLoader &loader) {
	AddMember(loader, "lot_for_lot", LotForLot,
	          "Lot-for-lot, the weakest member, deliberately: makes each period's net requirement in that period "
	          "(rounded up to the lot rules) and pulls what does not fit into earlier periods, item by item in BOM "
	          "order against the capacity earlier items left. It sets up in nearly every period, so it is a "
	          "poor-but-valid baseline to move away from. Heuristic: it can fail where a plan exists (status "
	          "'not_found'; 'infeasible' only when the LP relaxation proves no plan exists). bound is the LP "
	          "relaxation, which is weak for setups. With demand scenarios it plans to the largest cumulative demand of "
	          "any scenario, so it backlogs only where capacity forces it, never to save holding.");
	AddMember(loader, "silver_meal_capacitated", SilverMeal,
	          "Silver-Meal lots, capacitated: a lot grows into later periods while the setup-plus-holding cost per "
	          "period falls and the larger lot still fits the capacity left in its period; whatever overloads a "
	          "period is then pulled into earlier periods. Items are planned one at a time in BOM order against the "
	          "capacity the earlier items left, so an early item can take capacity a later one needed, and a "
	          "pulled-forward lot costs an extra setup the optimum may avoid. Heuristic: it can fail where a plan "
	          "exists (status 'not_found'; 'infeasible' only when the LP relaxation proves no plan exists). bound "
	          "is the LP relaxation, which is weak for setups. With demand scenarios it plans to the largest "
	          "cumulative demand of any scenario, so it backlogs only where capacity forces it, never to save holding.");
	AddMember(loader, "exact", Exact,
	          "Mixed-integer program over the whole plan (HiGHS): the minimum total cost, proven (guarantee "
	          "'exact'), unless anofox_optimize_time_limit stops it first: then the best plan so far with guarantee "
	          "'feasible' and the proven bound and gap, which may differ between machines. An infeasible instance "
	          "is proven so (status 'infeasible', violated names the capacity row). LIMITS: refused above 5000 "
	          "variables (guarantee 'refused', every other field NULL). The variables are, per item and period, "
	          "production and setup (and a lot count with lot_multiple), plus per scenario, item and period "
	          "inventory (and backlog with a backlog cost). With demand scenarios the optimum is optimal for the sample "
	          "of scenarios given, not for the distribution they were drawn from.");
	AddMember(loader, "best_of", BestOf,
	          "Runs exact and both heuristics and returns the cheapest plan: exact's proven optimum within its "
	          "5000-variable limit and time limit; above the limit the better heuristic plan, with guarantee "
	          "'heuristic' and no proof. Never worse than a heuristic member. With demand scenarios, optimal for the "
	          "sample of scenarios given, not for the distribution they were drawn from.");
	RegisterProducers(loader);
}

} // namespace duckdb
