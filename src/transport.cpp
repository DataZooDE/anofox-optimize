// transport.cpp — allocation of a scarce supply to demand over lanes (#42).
//
//   opt_transport_<member>(supply DOUBLE[], demand DOUBLE[], priority DOUBLE[],
//                          lane_source BIGINT[], lane_sink BIGINT[], lane_cost DOUBLE[],
//                          objective VARCHAR, single_source BOOLEAN)
//   members: proportional (weak, pro-rata), priority_fill (weak greedy), lp, mip, best_of
//
// THE OBJECTIVES are lexicographic, and every one ends the same way: once its
// own goal is met, ship as much as the lanes allow, then at the least cost.
//   min_cost           1. most units delivered          2. least cost
//   max_priority_fill  1. most priority-weighted units  2. most units  3. least cost
//   fair_share         1. highest lowest fill rate      2. most units  3. least cost
// lp/mip solve one model per stage; each later stage holds the earlier stages
// at their optimum with a row "stage objective <= optimum" (minimisation form).
//
// SHADOW PRICES: d(total_cost)/d(supply_i) under the chosen objective. With
// V_k(s) the optimum of stage k, the envelope theorem gives
//   dV_k/ds_i = dual_k(supply row i) + sum_{l<k} dual_k(stage row l) * dV_l/ds_i,
// because stage row l's right-hand side is V_l. The last stage is the cost, so
// its derivative is the shadow price. Valid inside the current basis; at a
// breakpoint a dual is one side's slope. For mip, the same chain over the LP
// of the lanes the MIP chose (single-sourcing held fixed, quantities
// continuous).
//
// Feasibility (AGENTS.md): a source ships at most its supply and a sink
// receives at most its demand, each summed in LANE ORDER in doubles with no
// tolerance. Every plan goes through Repair, which enforces exactly that.

#include "transport.hpp"

#include "contract_core.hpp"
// guarantee.hpp uses StructChild without including its header.
#include "duckdb_compat/struct_vector.hpp"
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
#include <map>
#include <numeric>
#include <string>
#include <vector>

namespace duckdb {

namespace {

constexpr int64_t LP_MAX_COLUMNS = 100000;
constexpr int64_t MIP_MAX_COLUMNS = 20000;

enum class Objective { MIN_COST, MAX_PRIORITY_FILL, FAIR_SHARE };

struct Instance {
	vector<double> supply, demand, priority, cost;
	vector<idx_t> src, snk; // 0-based
	Objective objective = Objective::MIN_COST;
	bool single = false;
	idx_t M() const {
		return supply.size();
	}
	idx_t N() const {
		return demand.size();
	}
	idx_t L() const {
		return cost.size();
	}
};

struct Plan {
	bool refused = false;
	bool infeasible = false;
	string status;
	string violated;
	vector<double> flow;
	vector<double> shadow;
	bool has_shadow = false;
	Certificate cert;
};

struct Metrics {
	vector<double> received, unmet, fill;
	double delivered = 0, cost = 0, priority_value = 0, min_fill = NAN;
};

Metrics Measure(const Instance &in, const vector<double> &flow) {
	Metrics m;
	m.received.assign(in.N(), 0.0);
	for (idx_t k = 0; k < in.L(); k++) {
		m.received[in.snk[k]] += flow[k];
		m.cost += flow[k] * in.cost[k];
	}
	m.unmet.resize(in.N());
	m.fill.resize(in.N());
	for (idx_t j = 0; j < in.N(); j++) {
		m.unmet[j] = std::max(0.0, in.demand[j] - m.received[j]);
		m.fill[j] = in.demand[j] > 0 ? m.received[j] / in.demand[j] : 1.0;
		m.delivered += m.received[j];
		m.priority_value += in.priority[j] * m.received[j];
		if (j == 0 || m.fill[j] < m.min_fill) {
			m.min_fill = m.fill[j];
		}
	}
	return m;
}

//! Cut the flows of `lanes` (in lane order) until their ordered sum is at most
//! `cap`, taking from the last lane first.
void FitGroup(vector<double> &flow, const vector<idx_t> &lanes, double cap) {
	for (;;) {
		double total = 0;
		for (auto k : lanes) {
			total += flow[k];
		}
		if (total <= cap) {
			return;
		}
		const double excess = total - cap;
		bool cut = false;
		for (auto it = lanes.rbegin(); it != lanes.rend(); ++it) {
			auto &x = flow[*it];
			if (x <= 0) {
				continue;
			}
			double next = std::max(0.0, x - excess);
			if (next == x) { // the excess is below x's last bit
				next = std::nextafter(x, 0.0);
			}
			x = next;
			cut = true;
			break;
		}
		if (!cut) {
			return; // every flow is 0 and cap >= 0: unreachable
		}
	}
}

//! Clean a plan: no negative or non-finite flow, solver noise within 1e-7 of
//! a whole unit snapped to it, then every source and sink fitted by the
//! ordered-sum rule.
void Repair(const Instance &in, vector<double> &flow) {
	for (auto &x : flow) {
		if (!(x > 0) || !std::isfinite(x)) {
			x = 0;
			continue;
		}
		const double r = std::round(x);
		if (std::fabs(x - r) <= 1e-7 * std::max(1.0, std::fabs(x))) {
			x = r;
		}
	}
	// A vertex often ships a whole supply or a whole demand down one lane.
	for (idx_t k = 0; k < in.L(); k++) {
		for (double target : {in.supply[in.src[k]], in.demand[in.snk[k]]}) {
			if (flow[k] > 0 && std::fabs(flow[k] - target) <= 1e-7 * std::max(1.0, target)) {
				flow[k] = target;
			}
		}
	}
	vector<vector<idx_t>> by_src(in.M()), by_snk(in.N());
	for (idx_t k = 0; k < in.L(); k++) {
		by_src[in.src[k]].push_back(k);
		by_snk[in.snk[k]].push_back(k);
	}
	for (idx_t i = 0; i < in.M(); i++) {
		FitGroup(flow, by_src[i], in.supply[i]);
	}
	for (idx_t j = 0; j < in.N(); j++) {
		FitGroup(flow, by_snk[j], in.demand[j]);
	}
}

Plan Heuristic(const Instance &in, vector<double> flow) {
	Plan p;
	Repair(in, flow);
	p.flow = std::move(flow);
	p.status = "feasible";
	p.cert = Certificate::Heuristic(0.0); // the member certifies it (BaselineCertificate)
	return p;
}

//! Each sink's cheapest lane (ties: the first), for the single-source baselines.
vector<bool> CheapestLanes(const Instance &in) {
	vector<int64_t> best(in.N(), -1);
	for (idx_t k = 0; k < in.L(); k++) {
		auto &b = best[in.snk[k]];
		if (b < 0 || in.cost[k] < in.cost[static_cast<idx_t>(b)]) {
			b = static_cast<int64_t>(k);
		}
	}
	vector<bool> ok(in.L(), false);
	for (auto b : best) {
		if (b >= 0) {
			ok[static_cast<idx_t>(b)] = true;
		}
	}
	return ok;
}

//! Pro-rata: each source splits its supply over its lanes in proportion to the
//! sinks' demand (never more than a sink's demand per lane); a sink offered
//! more than its demand scales its lanes down. Blind to cost, priority and the
//! objective.
Plan ProportionalPlan(const Instance &in) {
	const vector<bool> ok = in.single ? CheapestLanes(in) : vector<bool>(in.L(), true);
	vector<double> reach(in.M(), 0.0);
	for (idx_t k = 0; k < in.L(); k++) {
		if (ok[k]) {
			reach[in.src[k]] += in.demand[in.snk[k]];
		}
	}
	vector<double> flow(in.L(), 0.0), got(in.N(), 0.0);
	for (idx_t k = 0; k < in.L(); k++) {
		const idx_t i = in.src[k];
		if (ok[k] && reach[i] > 0) {
			flow[k] = in.demand[in.snk[k]] * std::min(1.0, in.supply[i] / reach[i]);
			got[in.snk[k]] += flow[k];
		}
	}
	for (idx_t k = 0; k < in.L(); k++) {
		const idx_t j = in.snk[k];
		if (got[j] > in.demand[j]) {
			flow[k] *= in.demand[j] / got[j];
		}
	}
	return Heuristic(in, std::move(flow));
}

//! Sinks in descending priority (ties: position) each take what they can from
//! their cheapest lanes first. With single_source: from the one lane that can
//! deliver most (ties: cheapest, then first).
Plan PriorityFillPlan(const Instance &in) {
	vector<idx_t> sinks(in.N());
	std::iota(sinks.begin(), sinks.end(), 0);
	std::stable_sort(sinks.begin(), sinks.end(),
	                 [&](idx_t a, idx_t b) { return in.priority[a] > in.priority[b]; });
	vector<vector<idx_t>> into(in.N());
	for (idx_t k = 0; k < in.L(); k++) {
		into[in.snk[k]].push_back(k);
	}
	vector<double> rem = in.supply, flow(in.L(), 0.0);
	for (auto j : sinks) {
		auto lanes = into[j];
		std::stable_sort(lanes.begin(), lanes.end(), [&](idx_t a, idx_t b) { return in.cost[a] < in.cost[b]; });
		if (in.single) {
			int64_t pick = -1;
			double most = 0;
			for (auto k : lanes) {
				const double q = std::min(rem[in.src[k]], in.demand[j]);
				if (q > most) {
					most = q;
					pick = static_cast<int64_t>(k);
				}
			}
			if (pick >= 0) {
				flow[static_cast<idx_t>(pick)] = most;
				rem[in.src[static_cast<idx_t>(pick)]] -= most;
			}
			continue;
		}
		double need = in.demand[j];
		for (auto k : lanes) {
			const double q = std::min(rem[in.src[k]], need);
			if (q > 0) {
				flow[k] += q;
				rem[in.src[k]] -= q;
				need -= q;
			}
		}
	}
	return Heuristic(in, std::move(flow));
}

// ── the solver members ───────────────────────────────────────────────────────

enum class Stage { DELIVERED, PRIORITY, MIN_FILL, COST };

vector<Stage> Stages(Objective o) {
	switch (o) {
	case Objective::MIN_COST:
		return {Stage::DELIVERED, Stage::COST};
	case Objective::MAX_PRIORITY_FILL:
		return {Stage::PRIORITY, Stage::DELIVERED, Stage::COST};
	default:
		return {Stage::MIN_FILL, Stage::DELIVERED, Stage::COST};
	}
}

struct LexResult {
	solver::SolveStatus status = solver::SolveStatus::OPTIMAL;
	bool all_optimal = true;
	string reason, violated;
	vector<double> flow;  // per lane (0 for lanes not used)
	vector<bool> chosen;  // single_source: the lanes whose binary is 1
	vector<double> shadow;
	bool has_shadow = false;
};

//! Solve the objective's stages over the lanes in `use`. `integer`: whole-unit
//! quantities; `single`: at most one lane into each sink.
LexResult SolveLex(const Instance &in, const vector<bool> &use, bool integer, bool single,
                   const solver::SolveOptions &options) {
	LexResult out;
	out.flow.assign(in.L(), 0.0);
	out.chosen.assign(in.L(), false);
	solver::LinearTemplate model;
	vector<int64_t> xcol(in.L(), -1);
	idx_t used = 0;
	for (idx_t k = 0; k < in.L(); k++) {
		if (use[k]) {
			const double ub = std::min(in.supply[in.src[k]], in.demand[in.snk[k]]);
			xcol[k] = model.AddColumn(0.0, 0.0, ub, integer);
			used++;
		}
	}
	if (used == 0) {
		// Nothing can ship: the zero plan is optimal, and no supply has a price.
		out.shadow.assign(in.M(), 0.0);
		out.has_shadow = true;
		return out;
	}
	vector<int64_t> ycol(in.L(), -1);
	if (single) {
		vector<solver::LinearRow> one(in.N());
		for (idx_t k = 0; k < in.L(); k++) {
			if (!use[k]) {
				continue;
			}
			ycol[k] = model.AddColumn(0.0, 0.0, 1.0, true);
			const double ub = std::min(in.supply[in.src[k]], in.demand[in.snk[k]]);
			solver::LinearRow link;
			link.group = "single_source[" + std::to_string(in.snk[k] + 1) + "]";
			link.coef = {{xcol[k], 1.0}, {ycol[k], -ub}};
			link.upper = 0.0;
			link.can_violate = false;
			model.AddRow(std::move(link));
			one[in.snk[k]].coef.emplace_back(ycol[k], 1.0);
		}
		for (idx_t j = 0; j < in.N(); j++) {
			if (!one[j].coef.empty()) {
				one[j].group = "single_source[" + std::to_string(j + 1) + "]";
				one[j].upper = 1.0;
				one[j].can_violate = false;
				model.AddRow(std::move(one[j]));
			}
		}
	}
	vector<solver::LinearRow> supply_rows(in.M()), demand_rows(in.N());
	for (idx_t k = 0; k < in.L(); k++) {
		if (use[k]) {
			supply_rows[in.src[k]].coef.emplace_back(xcol[k], 1.0);
			demand_rows[in.snk[k]].coef.emplace_back(xcol[k], 1.0);
		}
	}
	vector<int64_t> supply_row(in.M(), -1);
	for (idx_t i = 0; i < in.M(); i++) {
		if (!supply_rows[i].coef.empty()) {
			supply_rows[i].group = "supply[" + std::to_string(i + 1) + "]";
			supply_rows[i].upper = in.supply[i];
			supply_row[i] = static_cast<int64_t>(model.rows.size());
			model.AddRow(std::move(supply_rows[i]));
		}
	}
	for (idx_t j = 0; j < in.N(); j++) {
		if (!demand_rows[j].coef.empty()) {
			demand_rows[j].group = "demand[" + std::to_string(j + 1) + "]";
			demand_rows[j].upper = in.demand[j];
			model.AddRow(std::move(demand_rows[j]));
		}
	}
	int64_t tcol = -1;
	if (in.objective == Objective::FAIR_SHARE) {
		tcol = model.AddColumn(0.0, 0.0, 1.0, false);
		vector<solver::LinearRow> fill(in.N());
		for (idx_t k = 0; k < in.L(); k++) {
			if (use[k]) {
				fill[in.snk[k]].coef.emplace_back(xcol[k], 1.0);
			}
		}
		for (idx_t j = 0; j < in.N(); j++) {
			if (in.demand[j] > 0) {
				fill[j].group = "fill[" + std::to_string(j + 1) + "]";
				fill[j].coef.emplace_back(tcol, -in.demand[j]);
				fill[j].lower = 0.0;
				fill[j].can_violate = false;
				model.AddRow(std::move(fill[j]));
			}
		}
	}

	const auto stages = Stages(in.objective);
	vector<int64_t> stage_row;
	vector<vector<double>> grad; // dV_l/ds_i per finished stage
	bool duals_ok = !integer;
	solver::SolveResult r, last; // last: the most recent stage that solved
	for (idx_t s = 0; s < stages.size(); s++) {
		vector<double> f(model.objective.size(), 0.0);
		for (idx_t k = 0; k < in.L(); k++) {
			if (xcol[k] < 0) {
				continue;
			}
			auto &c = f[static_cast<idx_t>(xcol[k])];
			switch (stages[s]) {
			case Stage::DELIVERED:
				c = -1.0;
				break;
			case Stage::PRIORITY:
				c = -in.priority[in.snk[k]];
				break;
			case Stage::COST:
				c = in.cost[k];
				break;
			default:
				break;
			}
		}
		if (stages[s] == Stage::MIN_FILL) {
			f[static_cast<idx_t>(tcol)] = -1.0;
		}
		model.objective = f;
		r = solver::Solve(model, options);
		if (r.status == solver::SolveStatus::INFEASIBLE && !stage_row.empty()) {
			// The earlier stages are held at their optimum exactly; should rounding
			// make that infeasible, give the hold rows a relative 1e-9 of room.
			for (idx_t l = 0; l < stage_row.size(); l++) {
				auto &row = model.rows[static_cast<idx_t>(stage_row[l])];
				row.upper += 1e-9 * std::max(1.0, std::fabs(row.upper));
			}
			r = solver::Solve(model, options);
		}
		if (r.status == solver::SolveStatus::REFUSED || r.status == solver::SolveStatus::INFEASIBLE) {
			if (s > 0) {
				// A later stage failed (time limit, solver error, rounding): the previous stage's plan is
				// feasible and already optimal for the earlier objectives, so it is the answer, unproven.
				// Throwing it away returned 'refused' with no plan where a valid plan was in hand.
				r = std::move(last);
				out.all_optimal = false;
				duals_ok = false;
				break;
			}
			out.status = r.status;
			out.reason = r.reason;
			out.violated = r.violated;
			return out;
		}
		if (r.status != solver::SolveStatus::OPTIMAL) {
			out.all_optimal = false;
		}
		if (duals_ok && r.row_dual.size() == model.rows.size()) {
			vector<double> g(in.M(), 0.0);
			for (idx_t i = 0; i < in.M(); i++) {
				if (supply_row[i] >= 0) {
					g[i] = r.row_dual[static_cast<idx_t>(supply_row[i])];
				}
				for (idx_t l = 0; l < grad.size(); l++) {
					g[i] += r.row_dual[static_cast<idx_t>(stage_row[l])] * grad[l][i];
				}
			}
			grad.push_back(std::move(g));
		} else {
			duals_ok = false;
		}
		last = r;
		if (s + 1 < stages.size()) {
			solver::LinearRow hold;
			hold.group = "objective[" + std::to_string(s + 1) + "]";
			for (idx_t c = 0; c < f.size(); c++) {
				if (f[c] != 0.0) {
					hold.coef.emplace_back(static_cast<int64_t>(c), f[c]);
				}
			}
			hold.upper = r.objective; // exact: room here would be spent on the later stages
			hold.can_violate = false;
			stage_row.push_back(static_cast<int64_t>(model.rows.size()));
			model.AddRow(std::move(hold));
		}
	}
	out.status = out.all_optimal ? solver::SolveStatus::OPTIMAL : solver::SolveStatus::FEASIBLE;
	for (idx_t k = 0; k < in.L(); k++) {
		if (xcol[k] >= 0) {
			out.flow[k] = r.x[static_cast<idx_t>(xcol[k])];
		}
		if (ycol[k] >= 0) {
			out.chosen[k] = r.x[static_cast<idx_t>(ycol[k])] > 0.5;
		}
	}
	if (duals_ok && grad.size() == stages.size()) {
		out.shadow = grad.back();
		out.has_shadow = true;
	}
	return out;
}

double Headline(const Instance &in, const Metrics &m) {
	switch (in.objective) {
	case Objective::MIN_COST:
		return m.cost;
	case Objective::MAX_PRIORITY_FILL:
		return m.priority_value;
	default:
		return m.min_fill;
	}
}

Plan Refused(const string &reason) {
	Plan p;
	p.refused = true;
	p.status = "refused: " + reason;
	p.cert = Certificate::Refused();
	return p;
}

Plan FromLex(const Instance &in, LexResult lex) {
	if (lex.status == solver::SolveStatus::REFUSED) {
		return Refused(lex.reason);
	}
	if (lex.status == solver::SolveStatus::INFEASIBLE) {
		Plan p;
		p.infeasible = true;
		p.status = "infeasible";
		p.violated = lex.violated;
		p.cert = Certificate::ProvenInfeasible(); // 'refused' means outside the documented limits only
		return p;
	}
	Plan p;
	Repair(in, lex.flow);
	p.flow = std::move(lex.flow);
	p.shadow = std::move(lex.shadow);
	p.has_shadow = lex.has_shadow;
	p.status = solver::StatusName(lex.status);
	const auto m = Measure(in, p.flow);
	if (lex.status == solver::SolveStatus::OPTIMAL) {
		p.cert = Certificate::Exact(Headline(in, m));
	} else {
		p.cert.guarantee = Guarantee::FEASIBLE; // a stage stopped at the time limit: no bound on the chain
	}
	return p;
}

Plan Lp(const Instance &in, const solver::SolveOptions &base) {
	if (in.single) {
		return Refused("lp cannot single-source: serving a sink from one source is a whole-lane choice, not a "
		               "linear one; use transport_mip or transport_best_of");
	}
	auto options = base;
	options.max_columns = LP_MAX_COLUMNS;
	return FromLex(in, SolveLex(in, vector<bool>(in.L(), true), false, false, options));
}

Plan Mip(const Instance &in, const solver::SolveOptions &base) {
	auto options = base;
	options.max_columns = MIP_MAX_COLUMNS;
	auto lex = SolveLex(in, vector<bool>(in.L(), true), true, in.single, options);
	if (lex.status == solver::SolveStatus::OPTIMAL || lex.status == solver::SolveStatus::FEASIBLE) {
		// Shadow prices from the LP over the lanes the MIP chose, quantities continuous.
		const vector<bool> use = in.single ? lex.chosen : vector<bool>(in.L(), true);
		auto lp_options = base;
		lp_options.max_columns = LP_MAX_COLUMNS;
		auto relaxed = SolveLex(in, use, false, false, lp_options);
		lex.shadow = std::move(relaxed.shadow);
		lex.has_shadow = relaxed.has_shadow && relaxed.status == solver::SolveStatus::OPTIMAL;
	}
	return FromLex(in, std::move(lex));
}

//! The objective's ranking, as values to MAXIMISE in order.
vector<double> RankKey(const Instance &in, const vector<double> &flow) {
	const auto m = Measure(in, flow);
	switch (in.objective) {
	case Objective::MIN_COST:
		return {m.delivered, -m.cost};
	case Objective::MAX_PRIORITY_FILL:
		return {m.priority_value, m.delivered, -m.cost};
	default:
		return {std::isfinite(m.min_fill) ? m.min_fill : 1.0, m.delivered, -m.cost};
	}
}

vector<double> RankKey(const Instance &in, const Plan &p) {
	return RankKey(in, p.flow);
}

bool Better(const vector<double> &a, const vector<double> &b) {
	for (idx_t i = 0; i < a.size(); i++) {
		const double tol = 1e-9 * std::max({1.0, std::fabs(a[i]), std::fabs(b[i])});
		if (a[i] > b[i] + tol) {
			return true;
		}
		if (a[i] < b[i] - tol) {
			return false;
		}
	}
	return false;
}

//! A baseline's certificate, from the objective's LP over every lane (quantities continuous, no single-sourcing:
//! the LP lp solves, or with single_source its relaxation). bound is that LP's value of the headline, NULL when
//! the LP is refused (above 100000 lanes) or stopped by the time limit, and with single_source under min_cost,
//! where the relaxation ships more and its cost bounds nothing. 'exact' only when the baseline matches the LP on
//! EVERY stage of the objective; meeting the bound on the headline alone (gap 0) is not optimality under a
//! lexicographic objective, so it stays 'heuristic'.
Certificate BaselineCertificate(const Instance &in, const Plan &p, const solver::SolveOptions &base) {
	const double own = Headline(in, Measure(in, p.flow));
	Certificate c = Certificate::Heuristic(own);
	if (in.single && in.objective == Objective::MIN_COST) {
		return c;
	}
	auto options = base;
	options.max_columns = LP_MAX_COLUMNS;
	auto lex = SolveLex(in, vector<bool>(in.L(), true), false, false, options);
	if (lex.status != solver::SolveStatus::OPTIMAL) {
		return c;
	}
	Repair(in, lex.flow);
	if (!Better(RankKey(in, lex.flow), RankKey(in, p.flow))) {
		return Certificate::Exact(own);
	}
	c.bound = Headline(in, Measure(in, lex.flow));
	c.gap = solver::RelativeGap(own, c.bound);
	return c;
}

Plan Proportional(const Instance &in, const solver::SolveOptions &options) {
	auto p = ProportionalPlan(in);
	p.cert = BaselineCertificate(in, p, options);
	return p;
}

Plan PriorityFill(const Instance &in, const solver::SolveOptions &options) {
	auto p = PriorityFillPlan(in);
	p.cert = BaselineCertificate(in, p, options);
	return p;
}

Plan BestOf(const Instance &in, const solver::SolveOptions &options) {
	// The exact member first, so that it wins every tie. It does not always win
	// outright: mip ships whole units, so on quantities below one unit a
	// baseline can deliver more under single_source.
	Plan exact = in.single ? Mip(in, options) : Lp(in, options);
	vector<Plan> candidates;
	if (!exact.refused && !exact.infeasible) {
		candidates.push_back(std::move(exact));
	}
	const idx_t first_baseline = candidates.size();
	candidates.push_back(ProportionalPlan(in));
	candidates.push_back(PriorityFillPlan(in));
	idx_t best = 0;
	auto best_key = RankKey(in, candidates[0]);
	for (idx_t c = 1; c < candidates.size(); c++) {
		auto key = RankKey(in, candidates[c]);
		if (Better(key, best_key)) {
			best = c;
			best_key = std::move(key);
		}
	}
	if (best >= first_baseline) {
		// A baseline won (the solver member was refused, stopped, or held back by whole units): certify it.
		candidates[best].cert = BaselineCertificate(in, candidates[best], options);
	}
	return std::move(candidates[best]);
}

using Member = Plan (*)(const Instance &, const solver::SolveOptions &);

// ── reading the arguments ────────────────────────────────────────────────────

vector<double> ReadDoubles(const Value &v, const char *what, bool nonnegative) {
	vector<double> out;
	const auto &children = ListValue::GetChildren(v);
	out.reserve(children.size());
	for (idx_t i = 0; i < children.size(); i++) {
		if (children[i].IsNull()) {
			throw InvalidInputException("%s entry %llu is NULL — every entry needs a value", what,
			                            static_cast<uint64_t>(i + 1));
		}
		const double x = children[i].GetValue<double>();
		if (!std::isfinite(x)) {
			throw InvalidInputException("%s entry %llu is %f — values must be finite", what,
			                            static_cast<uint64_t>(i + 1), x);
		}
		if (nonnegative && x < 0) {
			throw InvalidInputException("%s must be >= 0, got %f at entry %llu", what, x, static_cast<uint64_t>(i + 1));
		}
		out.push_back(x);
	}
	return out;
}

vector<idx_t> ReadIndices(const Value &v, const char *what, idx_t limit, const char *of) {
	vector<idx_t> out;
	const auto &children = ListValue::GetChildren(v);
	out.reserve(children.size());
	for (idx_t i = 0; i < children.size(); i++) {
		if (children[i].IsNull()) {
			throw InvalidInputException("%s entry %llu is NULL — every lane needs a %s index", what,
			                            static_cast<uint64_t>(i + 1), of);
		}
		const int64_t x = children[i].GetValue<int64_t>();
		if (x < 1 || static_cast<uint64_t>(x) > limit) {
			throw InvalidInputException("%s entry %llu is %lld, outside 1..%llu (the number of %s entries; indices "
			                            "are 1-based)",
			                            what, static_cast<uint64_t>(i + 1), static_cast<long long>(x),
			                            static_cast<uint64_t>(limit), of);
		}
		out.push_back(static_cast<idx_t>(x - 1));
	}
	return out;
}

void SameLength(idx_t got, idx_t want, const char *what, const char *other) {
	if (got != want) {
		throw InvalidInputException("%s has %llu entries but %s has %llu — they must be the same length", what,
		                            static_cast<uint64_t>(got), other, static_cast<uint64_t>(want));
	}
}

Instance ReadInstance(const vector<Value> &a) {
	Instance in;
	in.supply = ReadDoubles(a[0], "supply", true);
	in.demand = ReadDoubles(a[1], "demand", true);
	in.priority = ReadDoubles(a[2], "priority", true);
	SameLength(in.priority.size(), in.demand.size(), "priority", "demand");
	const auto n_lanes = ListValue::GetChildren(a[3]).size();
	SameLength(ListValue::GetChildren(a[4]).size(), n_lanes, "lane_sink", "lane_source");
	SameLength(ListValue::GetChildren(a[5]).size(), n_lanes, "lane_cost", "lane_source");
	in.src = ReadIndices(a[3], "lane_source", in.M(), "supply");
	in.snk = ReadIndices(a[4], "lane_sink", in.N(), "demand");
	in.cost = ReadDoubles(a[5], "lane_cost", false);
	std::map<std::pair<idx_t, idx_t>, idx_t> seen;
	for (idx_t k = 0; k < in.L(); k++) {
		auto ins = seen.emplace(std::make_pair(in.src[k], in.snk[k]), k);
		if (!ins.second) {
			throw InvalidInputException("lane %llu repeats lane %llu (source %llu to sink %llu) — give each (source, "
			                            "sink) pair once",
			                            static_cast<uint64_t>(k + 1), static_cast<uint64_t>(ins.first->second + 1),
			                            static_cast<uint64_t>(in.src[k] + 1), static_cast<uint64_t>(in.snk[k] + 1));
		}
	}
	const auto objective = a[6].ToString();
	if (objective == "min_cost") {
		in.objective = Objective::MIN_COST;
	} else if (objective == "max_priority_fill") {
		in.objective = Objective::MAX_PRIORITY_FILL;
	} else if (objective == "fair_share") {
		in.objective = Objective::FAIR_SHARE;
	} else {
		throw InvalidInputException("objective must be 'min_cost', 'max_priority_fill' or 'fair_share', got '%s'",
		                            objective);
	}
	in.single = a[7].GetValue<bool>();
	return in;
}

LogicalType ResultType() {
	child_list_t<LogicalType> children = {{"flow", LogicalType::LIST(LogicalType::DOUBLE)},
	                                      {"unmet", LogicalType::LIST(LogicalType::DOUBLE)},
	                                      {"shadow_price", LogicalType::LIST(LogicalType::DOUBLE)},
	                                      {"total_cost", LogicalType::DOUBLE},
	                                      {"fill_rate", LogicalType::LIST(LogicalType::DOUBLE)},
	                                      {"min_fill", LogicalType::DOUBLE},
	                                      {"status", LogicalType::VARCHAR},
	                                      {"violated", LogicalType::VARCHAR}};
	AppendCertificateFields(children);
	return LogicalType::STRUCT(std::move(children));
}

Value DoubleList(const vector<double> &xs) {
	vector<Value> values;
	values.reserve(xs.size());
	for (auto x : xs) {
		values.emplace_back(Value::DOUBLE(x));
	}
	return Value::LIST(LogicalType::DOUBLE, std::move(values));
}

Value OptionalDouble(double x) {
	return std::isfinite(x) ? Value::DOUBLE(x) : Value(LogicalType::DOUBLE);
}

Value ResultValue(const Instance &in, const Plan &p) {
	const Value null_list(LogicalType::LIST(LogicalType::DOUBLE));
	child_list_t<Value> v;
	const bool has_plan = !p.refused && !p.infeasible;
	Metrics m;
	if (has_plan) {
		m = Measure(in, p.flow);
	}
	v.emplace_back("flow", has_plan ? DoubleList(p.flow) : null_list);
	v.emplace_back("unmet", has_plan ? DoubleList(m.unmet) : null_list);
	v.emplace_back("shadow_price", has_plan && p.has_shadow ? DoubleList(p.shadow) : null_list);
	v.emplace_back("total_cost", has_plan ? Value::DOUBLE(m.cost) : Value(LogicalType::DOUBLE));
	v.emplace_back("fill_rate", has_plan ? DoubleList(m.fill) : null_list);
	v.emplace_back("min_fill", has_plan ? OptionalDouble(m.min_fill) : Value(LogicalType::DOUBLE));
	v.emplace_back("status", Value(p.status));
	v.emplace_back("violated", p.violated.empty() ? Value(LogicalType::VARCHAR) : Value(p.violated));
	v.emplace_back("guarantee", Value(GuaranteeName(p.cert.guarantee)));
	v.emplace_back("bound", OptionalDouble(p.cert.bound));
	v.emplace_back("gap", OptionalDouble(p.cert.gap));
	return Value::STRUCT(std::move(v));
}

const vector<string> PARAMETER_NAMES = {"supply",    "demand",    "priority",  "lane_source",
                                        "lane_sink", "lane_cost", "objective", "single_source"};

void AddTransportFunction(ExtensionLoader &loader, const string &name, Member fn, const string &description,
                          const string &example, const string &alias_of) {
	const auto dlist = LogicalType::LIST(LogicalType::DOUBLE);
	const auto ilist = LogicalType::LIST(LogicalType::BIGINT);
	ScalarFunction function(
	    duckdb_compat::FunctionName(name),
	    {dlist, dlist, dlist, ilist, ilist, dlist, LogicalType::VARCHAR, LogicalType::BOOLEAN}, ResultType(),
	    [fn, name](DataChunk &args, ExpressionState &state, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		    PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		    const idx_t count = args.size();
		    result.SetVectorType(VectorType::FLAT_VECTOR);
		    const auto options = ReadSolveOptions(state.GetContext(), 0);
		    for (idx_t row = 0; row < count; row++) {
			    vector<Value> a;
			    bool any_null = false;
			    for (idx_t c = 0; c < args.ColumnCount(); c++) {
				    a.push_back(args.data[c].GetValue(row));
				    any_null = any_null || a.back().IsNull();
			    }
			    if (any_null) {
				    result.SetValue(row, Value(result.GetType()));
				    continue;
			    }
			    const auto in = ReadInstance(a);
			    result.SetValue(row, ResultValue(in, fn(in, options)));
		    }
		    FinishResult(args, result);
	    });
	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of, PARAMETER_NAMES,
	                      {"optimize", "transport"});
}

void AddTransportFamily(ExtensionLoader &loader, const string &member, Member fn, const string &description) {
	const string canonical = "anofox_optimize_transport_" + member;
	const string args = "([60.0, 40.0], [50.0, 30.0, 40.0], [1.0, 2.0, 1.0], [1, 1, 2, 2], [1, 2, 2, 3], "
	                    "[4.0, 6.0, 5.0, 3.0], 'min_cost', false)";
	AddTransportFunction(loader, canonical, fn, description, "SELECT " + canonical + args + ";", "");
	AddTransportFunction(loader, "opt_transport_" + member, fn, description,
	                     "SELECT opt_transport_" + member + args + ";", canonical);
}

// ── the producer ─────────────────────────────────────────────────────────────

//! contract::Dyn plus three tokens of this producer's own: {tbl:p} the table
//! argument as given, {lit:p} a VARCHAR argument as a SQL literal, {bool:p} a
//! BOOLEAN argument as a SQL literal (NULL when the argument is NULL).
std::string TDyn(const std::string &sql) {
	std::string out;
	size_t from = 0;
	for (;;) {
		size_t at = std::string::npos;
		for (auto tok : {"{tbl:", "{lit:", "{bool:"}) {
			at = std::min(at, sql.find(tok, from));
		}
		if (at == std::string::npos) {
			return out + contract::Dyn(sql.substr(from));
		}
		const auto colon = sql.find(':', at);
		const auto end = sql.find('}', at);
		const auto kind = sql.substr(at + 1, colon - at - 1);
		const auto param = sql.substr(colon + 1, end - colon - 1);
		std::string expr;
		if (kind == "tbl") {
			expr = param;
		} else if (kind == "lit") {
			expr = "coalesce('''' || replace(" + param + ", '''', '''''') || '''', 'NULL::VARCHAR')";
		} else {
			expr = "coalesce(CAST(" + param + " AS BOOLEAN)::VARCHAR, 'NULL::BOOLEAN')";
		}
		out += contract::Dyn(sql.substr(from, at - from)) + " || " + expr + " || ";
		from = end + 1;
	}
}

std::string Prefix(const std::string &fn) {
	auto dup = [&](const char *noun, const char *table) {
		return std::string("CASE WHEN count(*) OVER (PARTITION BY _id) > 1 THEN error('") + fn + ": " + noun +
		       " ''' || _id::VARCHAR || ''' appears more than once in " + table + ". Fix: give each " + noun +
		       " one row.') ELSE dense_rank() OVER (ORDER BY _id) END";
	};
	return "WITH _su AS (SELECT source AS _id, CAST(qty AS DOUBLE) AS _q FROM (FROM {tbl:supply_data})), "
	       "_sx AS (SELECT _id, _q, " +
	       dup("source", "supply_data") +
	       " AS _i FROM _su), "
	       "_de AS (SELECT sink AS _id, CAST(qty AS DOUBLE) AS _q, CAST(priority AS DOUBLE) AS _p "
	       "FROM (FROM {tbl:demand_data})), "
	       "_dx AS (SELECT _id, _q, _p, " +
	       dup("sink", "demand_data") +
	       " AS _j FROM _de), "
	       "_la AS (SELECT l.source AS _src, l.sink AS _snk, CAST(l.unit_cost AS DOUBLE) AS _c, s._i, d._j "
	       "FROM (FROM {tbl:lanes_data}) l LEFT JOIN _sx s ON s._id = l.source LEFT JOIN _dx d ON d._id = l.sink), "
	       "_lx AS (SELECT _c, _i, _j, CASE WHEN _i IS NULL THEN error('" +
	       fn +
	       ": the lane from ''' || _src::VARCHAR || ''' to ''' || _snk::VARCHAR || ''' names a source that is not "
	       "in supply_data. Fix: add the source, or drop the lane.') WHEN _j IS NULL THEN error('" +
	       fn +
	       ": the lane from ''' || _src::VARCHAR || ''' to ''' || _snk::VARCHAR || ''' names a sink that is not in "
	       "demand_data. Fix: add the sink, or drop the lane.') ELSE row_number() OVER (ORDER BY _i, _j) END AS _k "
	       "FROM _la), "
	       "_s AS (SELECT coalesce((SELECT list(_q ORDER BY _i) FROM _sx), []::DOUBLE[]) AS _sup, "
	       "(SELECT list(_id ORDER BY _i) FROM _sx) AS _sids, "
	       "coalesce((SELECT list(_q ORDER BY _j) FROM _dx), []::DOUBLE[]) AS _dem, "
	       "coalesce((SELECT list(_p ORDER BY _j) FROM _dx), []::DOUBLE[]) AS _pri, "
	       "(SELECT list(_id ORDER BY _j) FROM _dx) AS _dids, "
	       "coalesce((SELECT list(_i::BIGINT ORDER BY _k) FROM _lx), []::BIGINT[]) AS _ls, "
	       "coalesce((SELECT list(_j::BIGINT ORDER BY _k) FROM _lx), []::BIGINT[]) AS _lk, "
	       "coalesce((SELECT list(_c ORDER BY _k) FROM _lx), []::DOUBLE[]) AS _lc, "
	       "(SELECT count(*) FROM _lx) AS _nl), "
	       "_sol AS (";
}

constexpr const char *CALL = "SELECT _s.*, '{a}' AS model_id, anofox_optimize_transport_{a}(_sup, _dem, _pri, _ls, "
                             "_lk, _lc, {lit:objective}, {bool:single_source}) AS _r FROM _s";

constexpr const char *LONG_TAIL =
    "), _rows AS (SELECT *, unnest(range(1, _nl + 1)) AS _k FROM _sol) "
    "SELECT model_id, _sids[_ls[_k]] AS source, _dids[_lk[_k]] AS sink, _r.flow[_k] AS flow, _lc[_k] AS unit_cost, "
    "_r.flow[_k] * _lc[_k] AS cost, _sup[_ls[_k]] AS supply, _dem[_lk[_k]] AS demand, _pri[_lk[_k]] AS priority, "
    "_r.unmet[_lk[_k]] AS unmet, _r.fill_rate[_lk[_k]] AS fill_rate, _r.shadow_price[_ls[_k]] AS shadow_price, "
    "_r.status AS status, _r.guarantee AS guarantee, _r.bound AS bound, _r.gap AS gap, "
    "row_number() OVER (ORDER BY model_id, _k) AS row_order FROM _rows ORDER BY row_order";

constexpr const char *OBJECTIVES_TAIL =
    ") SELECT model_id, metric, value, NULL::DOUBLE AS conf_low, NULL::DOUBLE AS conf_high, "
    "row_number() OVER (ORDER BY model_id, metric) AS row_order FROM (SELECT model_id, "
    "unnest(['bound', 'delivered', 'gap', 'min_fill', 'priority_value', 'proven_optimal', 'total_cost', 'unmet']) "
    "AS metric, unnest([_r.bound, "
    "CASE WHEN _r.flow IS NULL THEN NULL ELSE coalesce(list_sum(_r.flow), 0) END, _r.gap, _r.min_fill, "
    "CASE WHEN _r.flow IS NULL THEN NULL ELSE coalesce(list_sum([_pri[j] * (_dem[j] - _r.unmet[j]) "
    "FOR j IN range(1, len(_dem) + 1)]), 0) END, "
    "CASE WHEN _r.guarantee = 'exact' AND _r.bound IS NOT NULL THEN 1.0 ELSE 0.0 END, _r.total_cost, "
    "CASE WHEN _r.flow IS NULL THEN NULL ELSE coalesce(list_sum(_r.unmet), 0) END]) AS value FROM _sol) "
    "ORDER BY row_order";

const char *const PRODUCER_PARAMETERS[] = {"supply_data", "demand_data", "lanes_data", nullptr};
const char *const PRODUCER_DEFAULTS[] = {"objective='min_cost'", "single_source=false", "algorithms=['best_of']",
                                         nullptr};
const vector<string> MEMBERS = {"best_of", "lp", "mip", "priority_fill", "proportional"};

constexpr const char *REQUIRES =
    "supply_data(source, qty), demand_data(sink, qty, priority), lanes_data(source, sink, unit_cost); one row per "
    "source, per sink and per lane; qty and priority >= 0, all finite";
constexpr const char *ASSUMES =
    "linear lane costs, no lane capacity, unmet demand allowed; a source-sink pair without a lane cannot ship; the "
    "objective is lexicographic and always ends: then ship the most, then at least cost";

void RegisterProducers(ExtensionLoader &loader) {
	contract::Family f {};
	f.name = "transport";
	f.algorithms = MEMBERS;
	for (auto &kind : {std::string("_by"), std::string("_objectives_by")}) {
		const bool is_long = kind == "_by";
		const std::string primary = "anofox_optimize_transport" + kind;
		const std::string body = "SELECT * FROM query(" + TDyn(Prefix(primary)) + " || array_to_string([" +
		                         TDyn(CALL) + " FOR _a IN " + contract::CheckedAlgorithms(primary, f) +
		                         "], ' UNION ALL ') || " + TDyn(is_long ? LONG_TAIL : OBJECTIVES_TAIL) + ")";
		const std::string description =
		    is_long ? "Table macro: an allocation as one row per lane per algorithm (the anofox integration "
		              "contract's `flow` schema, for anofox_plot): model_id (the algorithm), source, sink, flow, "
		              "unit_cost, cost (flow * unit_cost), supply (the source's), demand, priority, unmet and "
		              "fill_rate (the sink's), shadow_price (the source's; NULL for the baselines), status, "
		              "guarantee, bound, gap, row_order. supply_data has columns source, qty; demand_data sink, qty, "
		              "priority; lanes_data source, sink, unit_cost (each a table name or a '(SELECT ...)' string). "
		              "objective is 'min_cost' (default), 'max_priority_fill' or 'fair_share'; single_source "
		              "(default false) serves each sink from at most one source; algorithms (default ['best_of']) "
		              "are transport_* members. A sink without a lane has no row: read its unmet demand from "
		              "transport_objectives_by. A refused algorithm keeps its rows with NULL quantities."
		            : "Table macro: the objectives of an allocation per algorithm (the anofox integration contract's "
		              "`summary` schema): model_id (the algorithm), metric (bound, delivered, gap, min_fill, "
		              "priority_value, proven_optimal, total_cost, unmet), value, conf_low, conf_high. bound and gap "
		              "are NULL when unknown; proven_optimal is 1.0 for guarantee 'exact' with a plan, else 0.0 (a proven-infeasible result is 0.0). Same arguments "
		              "as transport_by.";
		const std::string example =
		    is_long ? "SELECT * FROM opt_transport_by('brake_plants', 'brake_customers', 'brake_freight', "
		              "objective := 'fair_share', algorithms := ['proportional', 'lp']);"
		            : "SELECT * FROM opt_transport_objectives_by('brake_plants', 'brake_customers', 'brake_freight', "
		              "single_source := true, algorithms := ['priority_fill', 'mip']);";
		for (auto &name : {primary, "opt_transport" + kind}) {
			auto info = anofox_optimize::MakeTableMacroInfo(name, PRODUCER_PARAMETERS, PRODUCER_DEFAULTS, body.c_str());
			info->temporary = true;
			info->internal = true;
			info->alias_of = duckdb_compat::Ident(name == primary ? std::string() : primary);
			FunctionDescription fd;
			fd.parameter_names = {"supply_data", "demand_data", "lanes_data", "objective", "single_source",
			                      "algorithms"};
			fd.description = description;
			fd.examples = {example};
			fd.categories = {"optimize", "transport"};
			info->descriptions.push_back(std::move(fd));
			loader.RegisterFunction(*info);
			contract::RegisterFunctionTags(name, {{"anofox.contract", contract::PRODUCER_CONTRACT_VERSION},
			                                      {"anofox.output", is_long ? "flow" : "summary"},
			                                      {"anofox.requires", REQUIRES},
			                                      {"anofox.assumes", ASSUMES}});
		}
	}
}

} // namespace

void RegisterTransportFunctions(ExtensionLoader &loader) {
	const string shape =
	    " Allocates supply (one per source) to demand (one per sink) over lanes: lane k ships from source "
	    "lane_source[k] to sink lane_sink[k] (1-based) at lane_cost[k] per unit, with no lane capacity; a pair "
	    "without a lane cannot ship, and unmet demand is allowed, so every instance is feasible and violated is "
	    "NULL. objective, lexicographic: 'min_cost' ships the most units the lanes allow, then at the least cost; "
	    "'max_priority_fill' maximizes the priority-weighted units delivered (priority = the value of one unit at "
	    "that sink), then ships the most, then at the least cost; 'fair_share' maximizes the lowest fill rate "
	    "(delivered / demand, over sinks with demand), then ships the most, then at the least cost. single_source: "
	    "each sink from at most one source. Returns flow per lane, unmet and fill_rate per sink, shadow_price per "
	    "source (the change in total_cost per extra unit of that supply under the same objective, from LP duals; "
	    "NULL for the baselines), total_cost, min_fill, status, violated, guarantee, bound and gap (on total_cost "
	    "for min_cost, on the priority-weighted delivery for max_priority_fill, on min_fill for fair_share). A "
	    "source ships at most its supply and a sink receives at most its demand, each summed in lane order in "
	    "doubles. The lp/mip solves are deterministic unless anofox_optimize_time_limit is hit.";
	const string baseline_bound =
	    "guarantee 'heuristic'; bound from the objective's LP (the one lp solves, so one LP per stage is solved for "
	    "the certificate; with single_source its relaxation without the one-source rule), NULL above 100000 lanes, "
	    "when the LP is stopped by the time limit, and for min_cost with single_source (the relaxation ships more, "
	    "so its cost bounds nothing). The bound is on the objective's headline only: under min_cost it is the least "
	    "cost of shipping the most units, so a baseline that ships less can cost less than it; under fair_share "
	    "pro-rata can meet the min_fill bound (gap 0) and still pay more freight. guarantee is 'exact' only when "
	    "the plan matches the LP on every stage of the objective.";
	AddTransportFamily(loader, "proportional", Proportional,
	                   "Pro-rata, the spreadsheet rule and a deliberately weak baseline: each source splits its supply "
	                   "over its lanes in proportion to the sinks' demand (never more than a sink's demand), and a "
	                   "sink offered more than its demand scales its lanes down. Blind to lane_cost, priority and the "
	                   "objective: on a complete lane set every sink gets the same fill rate, but freight is paid on "
	                   "every long haul. With single_source each sink is served only over its cheapest lane. "
	                   "No shadow_price. " + baseline_bound +
	                       shape);
	AddTransportFamily(loader, "priority_fill", PriorityFill,
	                   "Deliberately weak greedy: sinks in descending priority (ties by position) each take what "
	                   "they can, cheapest lane first. Blind to the objective: it starves the lowest-priority sinks, "
	                   "so fair_share scores poorly, and it never leaves a cheap lane to a later sink that needs it "
	                   "more. With single_source each sink takes from the one lane that can deliver most. No "
	                   "shadow_price. " + baseline_bound +
	                       shape);
	AddTransportFamily(loader, "lp", Lp,
	                   "Exact linear program (HiGHS): one LP per stage of the objective, each holding the earlier "
	                   "stages at their optimum. Fractional quantities. shadow_price chains the stages' duals; it "
	                   "holds for small changes, and at a breakpoint it is one side's slope. Cannot single-source "
	                   "(choosing one source is a whole-lane decision): with single_source it returns guarantee "
	                   "'refused' and status 'refused: <reason>', every other field NULL. Refused above 100000 "
	                   "lanes." +
	                       shape);
	AddTransportFamily(loader, "mip", Mip,
	                   "Exact mixed-integer program (HiGHS): whole-unit quantities, and with single_source one binary "
	                   "per lane; the stages are solved as in lp. shadow_price is that of the LP over the lanes the "
	                   "MIP chose with quantities continuous, so it ignores the whole-unit rounding. Whole units are "
	                   "a real restriction: a sink of 0.5 gets nothing, and fair_share cannot split 10 units 2.5 "
	                   "each. Refused above "
	                   "20000 columns (the lanes, twice with single_source). A solve stopped by "
	                   "anofox_optimize_time_limit returns its incumbent as guarantee 'feasible' with no bound." +
	                       shape);
	AddTransportFamily(loader, "best_of", BestOf,
	                   "The best of lp (mip with single_source), proportional and priority_fill under the objective's "
	                   "own ranking, with the winner's guarantee; the solver member wins ties. In practice the solver "
	                   "member, except when it is refused (over its size limit), stopped by the time limit, or, with "
	                   "single_source, held back by mip's whole units on quantities below one unit." +
	                       shape);
	RegisterProducers(loader);
}

} // namespace duckdb
