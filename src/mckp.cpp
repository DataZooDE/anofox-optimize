// mckp.cpp — the multiple-choice knapsack family (#40)
//
//   mckp_<member>(unit BIGINT[], value DOUBLE[], cost DOUBLE[][], budget DOUBLE[])
//
// One entry per OPTION: unit[i] names the unit the option belongs to, value[i]
// its value, cost[i] its cost under each budget. Every unit takes exactly one
// of its options; each budget's chosen costs, summed in OPTION order in
// doubles, must be within the budget (no tolerance), as AGENTS.md requires of
// every family. Members: greedy_incremental (the deliberately weak classical
// LP greedy), lp_rounding, exact (DP for one integer budget, otherwise a MIP),
// best_of. Producers: mckp_by / mckp_objectives_by (output schema `choice`).

#include "mckp.hpp"

#include "contract_core.hpp"
#include "duckdb_compat/struct_vector.hpp" // guarantee.hpp uses StructChild without including it
#include "guarantee.hpp"
#include "register_alias.hpp"
#include "settings.hpp"
#include "solver/highs_model.hpp"
#include "table_macro.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb_compat.hpp"

#ifdef ANOFOX_TELEMETRY_ENABLED
#include "telemetry.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace duckdb {

namespace {

// ── limits ───────────────────────────────────────────────────────────────────
constexpr int64_t MIP_MAX_COLUMNS = 20000; // exact's MIP: one binary per option
constexpr int64_t LP_MAX_COLUMNS = 100000; // the LP relaxation behind bound, shadow_price, lp_rounding
constexpr double DP_MAX_CELLS = 2e7;       // units * (budget + 1), 2 bytes each for the back-pointers
constexpr double DP_MAX_WORK = 2e8;        // options * (budget + 1)
constexpr idx_t DP_MAX_OPTIONS_PER_UNIT = 65535;
constexpr double NEG_INF = -std::numeric_limits<double>::infinity();
constexpr double POS_INF = std::numeric_limits<double>::infinity();

struct Instance {
	idx_t n = 0;                // options
	idx_t m = 0;                // budgets
	vector<int64_t> label;      // unit -> the caller's unit id
	vector<vector<idx_t>> rows; // unit -> its options, in option order (units numbered by first appearance)
	vector<double> value;
	vector<double> cost; // n * m, row-major
	vector<double> budget;
	vector<double> scale; // per budget: what one unit of aggregate cost is
	vector<double> agg;   // per option: sum over budgets of cost / scale

	double C(idx_t i, idx_t k) const {
		return cost[i * m + k];
	}
	idx_t Units() const {
		return rows.size();
	}
};

struct Plan {
	bool ok = false;    // fits every budget by the ordered sum
	vector<idx_t> pick; // per unit: the chosen option
	double value = 0;
	vector<double> totals; // per budget, summed in option order
};

//! Totals of `p`, each summed in OPTION order over the chosen options: exactly
//! what list_sum over the chosen costs in option order returns.
void Evaluate(const Instance &in, Plan &p) {
	vector<bool> chosen(in.n, false);
	for (auto i : p.pick) {
		chosen[i] = true;
	}
	p.value = 0;
	p.totals.assign(in.m, 0.0);
	for (idx_t i = 0; i < in.n; i++) {
		if (!chosen[i]) {
			continue;
		}
		p.value += in.value[i];
		for (idx_t k = 0; k < in.m; k++) {
			p.totals[k] += in.C(i, k);
		}
	}
	p.ok = true;
	for (idx_t k = 0; k < in.m; k++) {
		if (p.totals[k] > in.budget[k]) {
			p.ok = false;
		}
	}
}

//! The budget most over, relative to its size (named by a heuristic's failure).
idx_t WorstBudget(const Instance &in, const Plan &p) {
	idx_t worst = 0;
	double most = NEG_INF;
	for (idx_t k = 0; k < in.m; k++) {
		const double over = (p.totals[k] - in.budget[k]) / in.scale[k];
		if (over > most) {
			most = over;
			worst = k;
		}
	}
	return worst;
}

double Excess(const Instance &in, const vector<double> &totals) {
	double e = 0;
	for (idx_t k = 0; k < in.m; k++) {
		e += std::max(0.0, totals[k] - in.budget[k]) / in.scale[k];
	}
	return e;
}

std::string BudgetName(idx_t k) {
	return "budget[" + std::to_string(k + 1) + "]";
}

//! Proven infeasibility: a budget below the sum of each unit's cheapest cost
//! under it. Returns the first such budget, or -1.
int64_t TriviallyInfeasible(const Instance &in) {
	for (idx_t k = 0; k < in.m; k++) {
		Plan p;
		for (auto &rows : in.rows) {
			idx_t best = rows[0];
			for (auto i : rows) {
				if (in.C(i, k) < in.C(best, k)) {
					best = i;
				}
			}
			p.pick.push_back(best);
		}
		Evaluate(in, p);
		if (p.totals[k] > in.budget[k]) {
			return static_cast<int64_t>(k);
		}
	}
	return -1;
}

//! Downgrade until every budget fits by the ordered sum: each step takes the
//! switch that loses the least value per unit of normalized overrun removed.
//! Returns whether it fits.
bool Repair(const Instance &in, Plan &p) {
	Evaluate(in, p);
	vector<double> t(in.m);
	for (idx_t guard = 0; !p.ok && guard < 4 * in.n + 16; guard++) {
		const double before = Excess(in, p.totals);
		double best_ratio = POS_INF;
		idx_t best_u = 0, best_j = 0;
		bool found = false;
		for (idx_t u = 0; u < in.Units(); u++) {
			const idx_t cur = p.pick[u];
			for (auto j : in.rows[u]) {
				if (j == cur) {
					continue;
				}
				for (idx_t k = 0; k < in.m; k++) {
					t[k] = p.totals[k] - in.C(cur, k) + in.C(j, k);
				}
				const double removed = before - Excess(in, t);
				if (removed <= 0) {
					continue;
				}
				const double ratio = (in.value[cur] - in.value[j]) / removed;
				if (ratio < best_ratio) {
					best_ratio = ratio;
					best_u = u;
					best_j = j;
					found = true;
				}
			}
		}
		if (!found) {
			return false;
		}
		p.pick[best_u] = best_j;
		Evaluate(in, p);
	}
	return p.ok;
}

//! Spend what is left: upgrades of any unit to any more valuable option that
//! fits, best value per aggregate cost first, in up to three passes. Each
//! accepted switch is checked by the ordered sum.
void Improve(const Instance &in, Plan &p) {
	struct Move {
		double eff, dv;
		idx_t u, j;
	};
	vector<double> t(in.m);
	for (int pass = 0; pass < 3; pass++) {
		vector<Move> moves;
		for (idx_t u = 0; u < in.Units(); u++) {
			const idx_t cur = p.pick[u];
			for (auto j : in.rows[u]) {
				const double dv = in.value[j] - in.value[cur];
				if (dv <= 0) {
					continue;
				}
				const double da = in.agg[j] - in.agg[cur];
				moves.push_back({da <= 0 ? POS_INF : dv / da, dv, u, j});
			}
		}
		std::stable_sort(moves.begin(), moves.end(),
		                 [](const Move &a, const Move &b) { return a.eff > b.eff || (a.eff == b.eff && a.dv > b.dv); });
		bool changed = false;
		for (auto &mv : moves) {
			const idx_t cur = p.pick[mv.u];
			if (in.value[mv.j] <= in.value[cur]) {
				continue;
			}
			bool fits = true;
			for (idx_t k = 0; k < in.m && fits; k++) {
				t[k] = p.totals[k] - in.C(cur, k) + in.C(mv.j, k);
				fits = t[k] <= in.budget[k];
			}
			if (!fits) {
				continue;
			}
			p.pick[mv.u] = mv.j;
			Evaluate(in, p);
			if (!p.ok) { // the running sum fit, the ordered one does not: undo
				p.pick[mv.u] = cur;
				Evaluate(in, p);
				continue;
			}
			changed = true;
		}
		if (!changed) {
			break;
		}
	}
}

// ── the LP / MIP model ───────────────────────────────────────────────────────

solver::LinearTemplate BuildModel(const Instance &in) {
	solver::LinearTemplate t;
	t.maximize = true;
	for (idx_t i = 0; i < in.n; i++) {
		t.AddColumn(in.value[i], 0.0, 1.0, true);
	}
	for (idx_t k = 0; k < in.m; k++) { // rows 0..m-1: the budgets, so their duals are row_dual[0..m-1]
		solver::LinearRow row;
		row.group = BudgetName(k);
		for (idx_t i = 0; i < in.n; i++) {
			if (in.C(i, k) != 0.0) {
				row.coef.emplace_back(static_cast<int64_t>(i), in.C(i, k));
			}
		}
		row.upper = in.budget[k];
		t.AddRow(std::move(row));
	}
	for (idx_t u = 0; u < in.Units(); u++) { // exactly one option per unit: definitional, held hard
		solver::LinearRow row;
		row.group = "one_option[" + std::to_string(in.label[u]) + "]";
		for (auto i : in.rows[u]) {
			row.coef.emplace_back(static_cast<int64_t>(i), 1.0);
		}
		row.lower = row.upper = 1.0;
		row.can_violate = false;
		t.AddRow(std::move(row));
	}
	return t;
}

//! Each unit's option with the largest x (ties: the cheaper by aggregate cost, then the earlier option).
vector<idx_t> ArgMax(const Instance &in, const std::vector<double> &x) {
	vector<idx_t> pick;
	for (auto &rows : in.rows) {
		idx_t best = rows[0];
		for (auto i : rows) {
			if (x[i] > x[best] + 1e-9 || (std::fabs(x[i] - x[best]) <= 1e-9 && in.agg[i] < in.agg[best])) {
				best = i;
			}
		}
		pick.push_back(best);
	}
	return pick;
}

// ── one call's shared state ──────────────────────────────────────────────────

struct Outcome {
	enum class Kind { PLAN, INFEASIBLE, REFUSED } kind = Kind::REFUSED;
	Plan plan;
	std::string status = "refused";
	std::string violated;
	Certificate cert = Certificate::Refused();
};

class Call {
public:
	Call(const Instance &in, ClientContext &context) : in(in), context(context) {
	}

	const Instance &in;
	ClientContext &context;

	//! The LP relaxation, solved once per call (when within its limit).
	const solver::SolveResult &Lp() {
		if (!lp_done) {
			lp_done = true;
			if (in.n > 0) {
				lp = solver::SolveRelaxation(Model(), ReadSolveOptions(context, LP_MAX_COLUMNS));
			}
		}
		return lp;
	}
	bool LpOptimal() {
		return in.n > 0 && Lp().status == solver::SolveStatus::OPTIMAL;
	}
	double LpBound() {
		return LpOptimal() ? Lp().objective : NAN;
	}
	//! Per budget: the LP relaxation's dual, as value gained per unit of budget (>= 0); empty when unknown.
	vector<double> ShadowPrices() {
		if (in.n == 0) {
			return vector<double>(in.m, 0.0);
		}
		if (!LpOptimal() || Lp().row_dual.size() < in.m) {
			return {};
		}
		vector<double> s(in.m);
		for (idx_t k = 0; k < in.m; k++) {
			const double d = std::fabs(Lp().row_dual[k]);
			s[k] = d < 1e-12 ? 0.0 : d;
		}
		return s;
	}
	const solver::LinearTemplate &Model() {
		if (!model_built) {
			model = BuildModel(in);
			model_built = true;
		}
		return model;
	}

private:
	bool lp_done = false;
	solver::SolveResult lp;
	bool model_built = false;
	solver::LinearTemplate model;
};

Outcome ProvenInfeasible(const std::string &violated) {
	Outcome o;
	o.kind = Outcome::Kind::INFEASIBLE;
	o.status = "infeasible";
	o.violated = violated;
	o.cert.guarantee = Guarantee::EXACT; // the infeasibility is proven
	o.cert.bound = NAN;
	o.cert.gap = NAN;
	return o;
}

//! A heuristic that found no plan that fits, without a proof that none exists.
Outcome HeuristicFailure(Call &call, const Plan &attempt) {
	Outcome o;
	o.kind = Outcome::Kind::INFEASIBLE;
	o.status = "infeasible";
	o.violated = BudgetName(WorstBudget(call.in, attempt));
	o.cert.guarantee = Guarantee::HEURISTIC;
	o.cert.bound = call.LpBound();
	o.cert.gap = NAN;
	return o;
}

//! An LP bound within the solver's tolerance of a plan's value (or, by
//! rounding, below it) IS that value: the plan proves the bound cannot be lower.
double Snap(double bound, double value) {
	if (std::isfinite(bound) && bound <= value + 1e-9 * std::max(1.0, std::fabs(value))) {
		return value;
	}
	return bound;
}

Outcome HeuristicPlan(Call &call, Plan plan) {
	Outcome o;
	o.kind = Outcome::Kind::PLAN;
	o.status = "heuristic";
	o.cert = Certificate::Heuristic(plan.value, Snap(call.LpBound(), plan.value));
	o.plan = std::move(plan);
	return o;
}

//! Checks shared by every member: the empty instance, and a budget below its
//! cheapest plan. Returns true when `out` is the answer.
bool Preflight(Call &call, Outcome &out) {
	if (call.in.n == 0) {
		out.kind = Outcome::Kind::PLAN;
		out.plan.ok = true;
		out.plan.totals.assign(call.in.m, 0.0);
		out.status = "optimal";
		out.cert = Certificate::Exact(0.0);
		return true;
	}
	const auto k = TriviallyInfeasible(call.in);
	if (k >= 0) {
		out = ProvenInfeasible(BudgetName(static_cast<idx_t>(k)));
		return true;
	}
	return false;
}

//! An infeasible LP proves the instance infeasible.
bool LpProvesInfeasible(Call &call, Outcome &out) {
	if (call.Lp().status == solver::SolveStatus::INFEASIBLE) {
		out = ProvenInfeasible(call.Lp().violated.empty() ? BudgetName(0) : call.Lp().violated);
		return true;
	}
	return false;
}

// ── greedy_incremental ───────────────────────────────────────────────────────

Outcome GreedyIncremental(Call &call) {
	Outcome out;
	if (Preflight(call, out) || LpProvesInfeasible(call, out)) {
		return out;
	}
	const auto &in = call.in;
	struct Step {
		double eff;
		idx_t u, step, to, from;
	};
	vector<Step> steps;
	Plan p;
	for (idx_t u = 0; u < in.Units(); u++) {
		idx_t cur = in.rows[u][0];
		for (auto i : in.rows[u]) { // the cheapest by aggregate cost; ties: more value, then the earlier option
			if (in.agg[i] < in.agg[cur] || (in.agg[i] == in.agg[cur] && in.value[i] > in.value[cur])) {
				cur = i;
			}
		}
		p.pick.push_back(cur);
		// The LP-dominance path: from cur, the option with the steepest value per aggregate cost, repeatedly.
		for (idx_t step = 0;; step++) {
			double best_eff = NEG_INF;
			idx_t best = cur;
			for (auto j : in.rows[u]) {
				const double dv = in.value[j] - in.value[cur];
				if (dv <= 0) {
					continue;
				}
				const double da = in.agg[j] - in.agg[cur];
				const double eff = da <= 0 ? POS_INF : dv / da;
				if (eff > best_eff || (eff == best_eff && in.value[j] > in.value[best])) {
					best_eff = eff;
					best = j;
				}
			}
			if (best == cur) {
				break;
			}
			steps.push_back({best_eff, u, step, best, cur});
			cur = best;
		}
	}
	std::stable_sort(steps.begin(), steps.end(), [](const Step &a, const Step &b) {
		return a.eff > b.eff || (a.eff == b.eff && (a.u < b.u || (a.u == b.u && a.step < b.step)));
	});
	Evaluate(in, p);
	if (!p.ok) {
		return HeuristicFailure(call, p);
	}
	vector<double> load = p.totals, t(in.m);
	for (auto &s : steps) {
		bool fits = true;
		for (idx_t k = 0; k < in.m && fits; k++) {
			t[k] = load[k] - in.C(s.from, k) + in.C(s.to, k);
			fits = t[k] <= in.budget[k];
		}
		if (!fits) {
			break; // the classical greedy stops here, leaving the rest of the budget idle
		}
		load = t;
		p.pick[s.u] = s.to;
	}
	if (!Repair(in, p)) { // the running sum can differ from the ordered one by rounding
		return HeuristicFailure(call, p);
	}
	return HeuristicPlan(call, std::move(p));
}

// ── lp_rounding ──────────────────────────────────────────────────────────────

Outcome LpRounding(Call &call) {
	Outcome out;
	if (Preflight(call, out) || LpProvesInfeasible(call, out)) {
		return out;
	}
	const auto &lp = call.Lp();
	if (lp.status != solver::SolveStatus::OPTIMAL && lp.status != solver::SolveStatus::FEASIBLE) {
		return Outcome(); // refused: over the LP limit, or the LP did not solve
	}
	Plan p;
	p.pick = ArgMax(call.in, lp.x);
	if (!Repair(call.in, p)) {
		return HeuristicFailure(call, p);
	}
	Improve(call.in, p);
	return HeuristicPlan(call, std::move(p));
}

// ── exact ────────────────────────────────────────────────────────────────────

//! One budget, whole-number costs: the most value at a spend of at most c,
//! unit by unit. Returns false when the instance is not for the DP or is over
//! its limits.
bool ExactDP(const Instance &in, Plan &p) {
	if (in.m != 1) {
		return false;
	}
	double total_max = 0;
	idx_t most_options = 0;
	for (auto &rows : in.rows) {
		double mx = 0;
		for (auto i : rows) {
			const double c = in.C(i, 0);
			if (c != std::floor(c) || c > 2147483647.0) {
				return false;
			}
			mx = std::max(mx, c);
		}
		total_max += mx;
		most_options = std::max<idx_t>(most_options, rows.size());
	}
	const double cap = std::floor(std::min(in.budget[0], total_max));
	if (cap < 0 || static_cast<double>(in.Units()) * (cap + 1) > DP_MAX_CELLS ||
	    static_cast<double>(in.n) * (cap + 1) > DP_MAX_WORK || most_options > DP_MAX_OPTIONS_PER_UNIT) {
		return false;
	}
	const idx_t width = static_cast<idx_t>(cap) + 1;
	vector<double> prev(width, 0.0), cur(width);
	vector<uint16_t> choice(in.Units() * width);
	for (idx_t u = 0; u < in.Units(); u++) {
		const auto &rows = in.rows[u];
		for (idx_t c = 0; c < width; c++) {
			double best = NEG_INF;
			uint16_t bj = 0;
			for (idx_t t = 0; t < rows.size(); t++) {
				const auto w = static_cast<idx_t>(in.C(rows[t], 0));
				if (w > c || prev[c - w] == NEG_INF) {
					continue;
				}
				const double v = prev[c - w] + in.value[rows[t]];
				if (v > best) { // ties: the earlier option
					best = v;
					bj = static_cast<uint16_t>(t);
				}
			}
			cur[c] = best;
			choice[u * width + c] = bj;
		}
		std::swap(prev, cur);
	}
	if (prev[width - 1] == NEG_INF) {
		return false; // cannot happen past Preflight; the MIP would explain it
	}
	p.pick.assign(in.Units(), 0);
	idx_t c = width - 1;
	for (idx_t u = in.Units(); u-- > 0;) {
		const idx_t row = in.rows[u][choice[u * width + c]];
		p.pick[u] = row;
		c -= static_cast<idx_t>(in.C(row, 0));
	}
	Evaluate(in, p);
	return p.ok;
}

Outcome Exact(Call &call) {
	Outcome out;
	if (Preflight(call, out)) {
		return out;
	}
	const auto &in = call.in;
	Plan p;
	if (ExactDP(in, p)) {
		out.kind = Outcome::Kind::PLAN;
		out.status = "optimal";
		out.cert = Certificate::Exact(p.value);
		out.plan = std::move(p);
		return out;
	}
	// The MIP judges a budget by its own tolerance, the family by the sum in option order in doubles: a plan
	// at the budget in decimal (0.1 + 0.2 against 0.3) can pass the one and fail the other. Such a plan is cut
	// off (its options may not all be chosen again) and the MIP solved again, so the answer is the best plan
	// that fits by the ordered sum. After MAX_CUTS, the last plan is repaired instead and claims only 'feasible'.
	constexpr int MAX_CUTS = 16;
	auto model = call.Model();
	const auto options = ReadSolveOptions(call.context, MIP_MAX_COLUMNS);
	solver::SolveResult r;
	for (int cut = 0;; cut++) {
		r = solver::Solve(model, options);
		if (r.status == solver::SolveStatus::INFEASIBLE) {
			return ProvenInfeasible(r.violated.empty() ? BudgetName(0) : r.violated);
		}
		if (r.status == solver::SolveStatus::REFUSED) {
			return Outcome();
		}
		p.pick = ArgMax(in, r.x);
		Evaluate(in, p);
		if (p.ok || cut == MAX_CUTS || r.status != solver::SolveStatus::OPTIMAL) {
			break;
		}
		solver::LinearRow no_good;
		no_good.group = "fits_in_doubles";
		for (auto i : p.pick) {
			no_good.coef.emplace_back(static_cast<int64_t>(i), 1.0);
		}
		no_good.upper = static_cast<double>(in.Units()) - 1.0;
		no_good.can_violate = false;
		model.AddRow(std::move(no_good));
	}
	out.kind = Outcome::Kind::PLAN;
	out.cert = Certificate::FromSolve(r);
	out.status = solver::StatusName(r.status);
	if (!p.ok) {
		// Still over a budget by the solver's tolerance: repair, and claim no more than the bound.
		if (!Repair(in, p)) {
			return HeuristicFailure(call, p);
		}
		Improve(in, p);
		out.status = "feasible";
		out.cert.guarantee = Guarantee::FEASIBLE;
		out.cert.bound = r.has_bound ? r.bound : r.objective;
		out.cert.gap = solver::RelativeGap(p.value, out.cert.bound);
	} else if (out.cert.guarantee == Guarantee::EXACT) {
		out.cert = Certificate::Exact(p.value);
	}
	out.plan = std::move(p);
	return out;
}

// ── best_of ──────────────────────────────────────────────────────────────────

Outcome BestOf(Call &call) {
	Outcome out;
	if (Preflight(call, out)) {
		return out;
	}
	auto ex = Exact(call);
	if (ex.kind == Outcome::Kind::INFEASIBLE ||
	    (ex.kind == Outcome::Kind::PLAN && ex.status == "optimal" && ex.cert.guarantee == Guarantee::EXACT)) {
		return ex;
	}
	vector<Outcome> tried;
	tried.push_back(std::move(ex));
	tried.push_back(LpRounding(call));
	tried.push_back(GreedyIncremental(call));
	const Outcome *best = nullptr;
	for (auto &o : tried) { // ties go to the earlier: exact, then lp_rounding
		if (o.kind == Outcome::Kind::PLAN && (!best || o.plan.value > best->plan.value)) {
			best = &o;
		}
	}
	if (!best) {
		for (auto &o : tried) {
			if (o.kind == Outcome::Kind::INFEASIBLE && o.cert.guarantee == Guarantee::EXACT) {
				return o;
			}
		}
		for (auto &o : tried) {
			if (o.kind == Outcome::Kind::INFEASIBLE) {
				return o;
			}
		}
		return Outcome();
	}
	Outcome result = *best;
	// The tightest proven bound: the LP relaxation's, and the MIP's when it stopped early.
	double bound = call.LpBound();
	const auto &mip = tried[0];
	if (mip.kind == Outcome::Kind::PLAN && std::isfinite(mip.cert.bound)) {
		bound = std::isfinite(bound) ? std::min(bound, mip.cert.bound) : mip.cert.bound;
	}
	const bool from_mip = best == &tried[0];
	result.cert = Certificate::Heuristic(result.plan.value, Snap(bound, result.plan.value));
	if (result.cert.guarantee == Guarantee::EXACT) {
		result.status = "optimal";
	} else if (from_mip) {
		result.cert.guarantee = Guarantee::FEASIBLE;
	}
	return result;
}

using Member = Outcome (*)(Call &);

// ── input and output ─────────────────────────────────────────────────────────

double ReadNumber(const Value &v, const char *what, idx_t i, const char *fix) {
	if (v.IsNull()) {
		throw InvalidInputException("mckp: %s %llu is NULL. Fix: %s", what, static_cast<uint64_t>(i + 1), fix);
	}
	const double d = v.GetValue<double>();
	if (!std::isfinite(d)) {
		throw InvalidInputException("mckp: %s %llu is %s; it must be finite. Fix: %s", what,
		                            static_cast<uint64_t>(i + 1), v.ToString(), fix);
	}
	return d;
}

Instance ReadInstance(const Value &units, const Value &values, const Value &costs, const Value &budgets) {
	Instance in;
	const auto &u = ListValue::GetChildren(units);
	const auto &v = ListValue::GetChildren(values);
	const auto &c = ListValue::GetChildren(costs);
	const auto &b = ListValue::GetChildren(budgets);
	if (u.size() != v.size() || u.size() != c.size()) {
		throw InvalidInputException("mckp: unit, value and cost must have the same length (one entry per option), "
		                            "got %llu, %llu and %llu",
		                            static_cast<uint64_t>(u.size()), static_cast<uint64_t>(v.size()),
		                            static_cast<uint64_t>(c.size()));
	}
	if (b.empty()) {
		throw InvalidInputException("mckp: budget needs at least one budget. Fix: pass e.g. [100.0], and give "
		                            "every option one cost per budget");
	}
	in.n = u.size();
	in.m = b.size();
	for (idx_t k = 0; k < in.m; k++) {
		const double d = ReadNumber(b[k], "budget", k, "give every budget as a finite number >= 0");
		if (d < 0) {
			throw InvalidInputException("mckp: budget %llu is %g; a budget must be >= 0", static_cast<uint64_t>(k + 1),
			                            d);
		}
		in.budget.push_back(d);
		in.scale.push_back(d > 0 ? d : 1e-12);
	}
	std::map<int64_t, idx_t> unit_index;
	in.value.reserve(in.n);
	in.cost.reserve(in.n * in.m);
	for (idx_t i = 0; i < in.n; i++) {
		if (u[i].IsNull()) {
			throw InvalidInputException("mckp: unit %llu is NULL. Fix: name the unit every option belongs to",
			                            static_cast<uint64_t>(i + 1));
		}
		const auto id = u[i].GetValue<int64_t>();
		auto it = unit_index.find(id);
		if (it == unit_index.end()) {
			it = unit_index.emplace(id, in.rows.size()).first;
			in.rows.emplace_back();
			in.label.push_back(id);
		}
		in.rows[it->second].push_back(i);
		in.value.push_back(ReadNumber(v[i], "value of option", i, "give every option a finite value"));
		if (c[i].IsNull()) {
			throw InvalidInputException("mckp: the cost of option %llu is NULL. Fix: give every option one cost "
			                            "per budget",
			                            static_cast<uint64_t>(i + 1));
		}
		const auto &ci = ListValue::GetChildren(c[i]);
		if (ci.size() != in.m) {
			throw InvalidInputException("mckp: option %llu has %llu costs for %llu budgets. Fix: give every "
			                            "option one entry per budget, in budget order",
			                            static_cast<uint64_t>(i + 1), static_cast<uint64_t>(ci.size()),
			                            static_cast<uint64_t>(in.m));
		}
		double agg = 0;
		for (idx_t k = 0; k < in.m; k++) {
			const double d = ReadNumber(ci[k], "cost of option", i, "give every cost as a finite number >= 0");
			if (d < 0) {
				throw InvalidInputException("mckp: option %llu has cost %g under budget %llu; costs must be >= 0, "
				                            "as a negative cost would create budget that does not exist",
				                            static_cast<uint64_t>(i + 1), d, static_cast<uint64_t>(k + 1));
			}
			in.cost.push_back(d);
			agg += d / in.scale[k];
		}
		in.agg.push_back(agg);
	}
	return in;
}

LogicalType ResultType() {
	child_list_t<LogicalType> children = {{"chosen", LogicalType::LIST(LogicalType::BOOLEAN)},
	                                      {"total_value", LogicalType::DOUBLE},
	                                      {"total_cost", LogicalType::LIST(LogicalType::DOUBLE)},
	                                      {"shadow_price", LogicalType::LIST(LogicalType::DOUBLE)},
	                                      {"status", LogicalType::VARCHAR},
	                                      {"violated", LogicalType::VARCHAR}};
	AppendCertificateFields(children);
	return LogicalType::STRUCT(children);
}

Value DoubleOrNull(double d) {
	return std::isfinite(d) ? Value::DOUBLE(d) : Value(LogicalType::DOUBLE);
}

Value ListOfDoubles(const vector<double> &xs) {
	vector<Value> vals;
	for (auto x : xs) {
		vals.push_back(Value::DOUBLE(x));
	}
	return Value::LIST(LogicalType::DOUBLE, std::move(vals));
}

Value ToValue(const LogicalType &type, Call &call, const Outcome &o) {
	const auto null_bools = Value(LogicalType::LIST(LogicalType::BOOLEAN));
	const auto null_doubles = Value(LogicalType::LIST(LogicalType::DOUBLE));
	if (o.kind == Outcome::Kind::REFUSED) {
		return Value::STRUCT(type, {null_bools, Value(LogicalType::DOUBLE), null_doubles, null_doubles,
		                            Value("refused"), Value(LogicalType::VARCHAR), Value("refused"),
		                            Value(LogicalType::DOUBLE), Value(LogicalType::DOUBLE)});
	}
	const auto cert = Value(GuaranteeName(o.cert.guarantee));
	if (o.kind == Outcome::Kind::INFEASIBLE) {
		return Value::STRUCT(type, {null_bools, Value(LogicalType::DOUBLE), null_doubles, null_doubles, Value(o.status),
		                            Value(o.violated), cert, DoubleOrNull(o.cert.bound), DoubleOrNull(o.cert.gap)});
	}
	vector<Value> chosen(call.in.n, Value::BOOLEAN(false));
	for (auto i : o.plan.pick) {
		chosen[i] = Value::BOOLEAN(true);
	}
	const auto shadow = call.ShadowPrices();
	return Value::STRUCT(type, {Value::LIST(LogicalType::BOOLEAN, std::move(chosen)), Value::DOUBLE(o.plan.value),
	                            ListOfDoubles(o.plan.totals), shadow.empty() ? null_doubles : ListOfDoubles(shadow),
	                            Value(o.status), Value(LogicalType::VARCHAR), cert, DoubleOrNull(o.cert.bound),
	                            DoubleOrNull(o.cert.gap)});
}

// ── descriptions ─────────────────────────────────────────────────────────────

const char *const COMMON =
    "Multiple-choice knapsack (MCKP): every unit takes exactly one of its options, maximizing total value while "
    "each budget's total cost stays within it. One entry per OPTION: unit[i] is the unit option i belongs to (a "
    "unit's options need not be adjacent), value[i] its value (finite; may be negative), cost[i] its cost under "
    "each budget (one entry per budget, finite, >= 0), budget the budgets (finite, >= 0). A plan fits when each "
    "budget's chosen costs, summed in option order in doubles, are within the budget, with no tolerance. Returns "
    "chosen (one boolean per option, exactly one true per unit), total_value, total_cost (per budget, that ordered "
    "sum), shadow_price (per budget, from the LP RELAXATION: its dual, the relaxation's value gained per extra unit "
    "of that budget, >= 0, the same for every member, NULL when the relaxation was not solved; not the integer "
    "plan's marginal value, which can be 0 or much larger, and not unique when the LP is degenerate), status "
    "('optimal', 'feasible' = a solver stopped early, 'heuristic', 'infeasible', 'refused'), violated (with status "
    "'infeasible': the budget, 'budget[k]', that cannot be met), guarantee, bound (an upper bound on the optimal "
    "value: the LP relaxation's, or the MIP's) and gap. status 'infeasible' returns NO plan (chosen, total_value, "
    "total_cost NULL); its guarantee 'exact' means infeasibility is proven (a budget below the sum of its cheapest "
    "options, or an infeasible LP/MIP), 'heuristic' that this member found no plan that fits although one may "
    "exist. A unit that may also do nothing needs an explicit do-nothing option (value 0, costs 0). The LP "
    "relaxation is solved by HiGHS up to 100000 options and within anofox_optimize_time_limit; past either, bound "
    "and shadow_price of a heuristic are NULL.";

const char *const TIME_CAVEAT =
    "The MIP stops at anofox_optimize_time_limit seconds (default 10, 5 in DuckDB-Wasm) or at "
    "anofox_optimize_mip_gap: its answer is then the incumbent at that moment, with status and guarantee "
    "'feasible' and the proven bound and gap, and can differ between machines; otherwise the solve is "
    "deterministic (one thread, fixed seed). ";

const char *const EXACT_TEXT =
    "Proven optimum. With ONE budget and whole-number costs, a dynamic program over units x (budget + 1) cells, "
    "used while that is at most 20 million cells, options x (budget + 1) at most 200 million and no unit has over "
    "65535 options; otherwise a MIP (one binary per option) solved by HiGHS, REFUSED above 20000 options (status "
    "and guarantee 'refused', every other field NULL; best_of then still answers). A MIP plan over a budget by the "
    "solver's tolerance in the ordered sum (decimal costs: 0.1 + 0.2 > 0.3 in doubles) is cut off and the MIP solved "
    "again, up to 16 times; past that it is repaired by downgrading and reported as 'feasible'. ";

struct MemberSpec {
	const char *name;
	Member fn;
	std::string text;
	const char *example;
};

vector<MemberSpec> Members() {
	return {
	    {"greedy_incremental", GreedyIncremental,
	     std::string("The deliberately weak member, for a search to move away from: the classical LP greedy. Each "
	                 "unit starts at its cheapest option by aggregate cost (each cost divided by its budget, "
	                 "summed); each unit's upgrades follow its LP-dominance path (the upper hull of value over "
	                 "aggregate cost), and all upgrades are taken in descending value per aggregate cost until the "
	                 "FIRST one that does not fit, where it stops: budget is left idle, and an option off the hull "
	                 "(the first step of an S-shaped response, say) is never used. bound is the LP relaxation. ") +
	         COMMON,
	     "mckp_greedy_incremental([1, 1, 2, 2], [0.0, 5.0, 0.0, 4.0], [[0.0], [3.0], [0.0], [2.0]], [4.0])"},
	    {"lp_rounding", LpRounding,
	     std::string("Solves the LP relaxation (HiGHS), gives each unit its option with the largest LP share, repairs "
	                 "any budget overrun with the downgrades that lose the least value per unit of overrun, then "
	                 "spends what budget is left on upgrades to any option that fits, best value per aggregate cost "
	                 "first (three passes at most). No optimality guarantee unless it meets the LP bound, and it "
	                 "misses the optimum even on three units of two options under one budget (2 where 3 fits): the "
	                 "repair judges a downgrade by the overrun it removes, not by the budget it frees, so it can drop "
	                 "the wrong unit, and the upgrade passes never swap one unit's option back for another's. REFUSED "
	                 "above 100000 options, or when the LP does not solve. ") +
	         COMMON,
	     "mckp_lp_rounding([1, 1, 2, 2], [0.0, 5.0, 0.0, 4.0], [[0.0], [3.0], [0.0], [2.0]], [4.0])"},
	    {"exact", Exact, std::string(EXACT_TEXT) + TIME_CAVEAT + COMMON,
	     "mckp_exact([1, 1, 1, 2, 2], [0.0, 5.0, 8.0, 0.0, 4.0], [[0.0, 0.0], [3.0, 1.0], [5.0, 2.0], [0.0, 0.0], "
	     "[2.0, 1.0]], [6.0, 2.0])"},
	    {"best_of", BestOf,
	     std::string("Runs exact; unless exact proved its answer optimal, also lp_rounding and greedy_incremental, and "
	                 "returns the most valuable plan that fits (ties to exact). Never below any member. Past exact's "
	                 "limits (see mckp_exact) it answers from the heuristics, with the LP bound. ") +
	         TIME_CAVEAT + COMMON,
	     "mckp_best_of([1, 1, 2, 2], [0.0, 5.0, 0.0, 4.0], [[0.0], [3.0], [0.0], [2.0]], [4.0])"},
	};
}

const char *const REQUIRES = "one row per option: unit, option, value, and one cost per budget (>= 0); one budget "
                             "per cost";
const char *const ASSUMES = "values and costs add up across units; each unit takes exactly one of its options (add a "
                            "do-nothing option where doing nothing is allowed); budgets are hard";

void AddMember(ExtensionLoader &loader, const std::string &name, Member fn, const std::string &description,
               const std::string &example, const std::string &alias_of) {
	const auto type = ResultType();
	ScalarFunction function(duckdb_compat::FunctionName(name),
	                        {LogicalType::LIST(LogicalType::BIGINT), LogicalType::LIST(LogicalType::DOUBLE),
	                         LogicalType::LIST(LogicalType::LIST(LogicalType::DOUBLE)),
	                         LogicalType::LIST(LogicalType::DOUBLE)},
	                        type, [fn, name, type](DataChunk &args, ExpressionState &state, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		                        PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		                        auto &context = state.GetContext();
		                        result.SetVectorType(VectorType::FLAT_VECTOR);
		                        for (idx_t row = 0; row < args.size(); row++) {
			                        const auto u = args.data[0].GetValue(row);
			                        const auto v = args.data[1].GetValue(row);
			                        const auto c = args.data[2].GetValue(row);
			                        const auto b = args.data[3].GetValue(row);
			                        if (u.IsNull() || v.IsNull() || c.IsNull() || b.IsNull()) {
				                        result.SetValue(row, Value(type));
				                        continue;
			                        }
			                        const auto in = ReadInstance(u, v, c, b);
			                        Call call(in, context);
			                        const auto outcome = fn(call);
			                        result.SetValue(row, ToValue(type, call, outcome));
		                        }
		                        FinishResult(args, result);
	                        });
	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of,
	                      {"unit", "value", "cost", "budget"}, {"optimize", "mckp"});
	contract::RegisterFunctionTags(name, {{"anofox.requires", REQUIRES}, {"anofox.assumes", ASSUMES}});
}

// ── the producers ────────────────────────────────────────────────────────────

const char *const BY_PARAMETERS[] = {"data", "unit_col", "option_col", "value_col", "cost_col", nullptr};
const char *const BY_DEFAULTS[] = {"budget=NULL", "group_col=NULL", "algorithms=['best_of']", nullptr};

// The cost columns as a list of names (one name, or a list of names), and the
// budgets as DOUBLE[] (a number, or a list of numbers), as SQL over the macro's
// parameters.
const char *const COST_NAMES = "coalesce(TRY_CAST(cost_col::VARCHAR AS VARCHAR[]), [cost_col::VARCHAR])";
const char *const BUDGETS = "coalesce(TRY_CAST(budget::VARCHAR AS DOUBLE[]), [TRY_CAST(budget::VARCHAR AS DOUBLE)])";

std::string BudgetText() { // the budgets as a DOUBLE[] literal in the query text
	return std::string("'CAST(''' || ") + BUDGETS + "::VARCHAR || ''' AS DOUBLE[])'";
}

std::string CostText() { // [CAST("c1" AS DOUBLE), ...] in the query text
	return std::string("'[' || array_to_string(['CAST(' || ") + contract::Q("_c") + " || ' AS DOUBLE)' FOR _c IN " +
	       COST_NAMES + "], ', ') || ']'";
}

std::string ByBody(const std::string &fn, const std::string &tail) {
	using contract::Dyn;
	const std::string prefix =
	    Dyn("WITH _in AS (SELECT {gin} AS _g, {q:unit_col} AS _u, {q:option_col} AS _o, CAST({q:value_col} AS "
	        "DOUBLE) AS _v, ") +
	    " || " + CostText() + " || " +
	    Dyn(" AS _c FROM (FROM {data})), _ix AS (SELECT *, CASE WHEN _u IS NULL THEN error('" + fn +
	        ": a row has a NULL unit. Fix: name the unit every option belongs to.') WHEN count(*) OVER (PARTITION BY "
	        "_g, _u, _o) > 1 THEN error('" +
	        fn +
	        ": option ''' || coalesce(_o::VARCHAR, 'NULL') || ''' of unit ''' || _u::VARCHAR || ''' appears more "
	        "than once' || CASE WHEN _g IS NULL THEN '' ELSE ' in group ''' || _g::VARCHAR || '''' END || '. Fix: "
	        "give every option of a unit its own id, or pass group_col so each group is its own instance.') ELSE "
	        "row_number() OVER (PARTITION BY _g ORDER BY _u, _o) END AS _i, dense_rank() OVER (PARTITION BY _g "
	        "ORDER BY _u) AS _ui FROM _in), _s AS (SELECT _g, list(_u ORDER BY _i) AS _us, list(_o ORDER BY _i) AS "
	        "_os, list(_ui ORDER BY _i) AS _uis, list(_v ORDER BY _i) AS _vs, list(_c ORDER BY _i) AS _cs FROM _ix "
	        "GROUP BY _g), _sol AS (");
	contract::Family f {};
	f.name = "mckp";
	f.algorithms = {"best_of", "exact", "greedy_incremental", "lp_rounding"};
	const std::string call = Dyn("SELECT *, '{a}' AS model_id, anofox_optimize_mckp_{a}(_uis, _vs, _cs, ") + " || " +
	                         BudgetText() + " || " + Dyn(") AS _r FROM _s");
	const std::string query = prefix + " || array_to_string([" + call + " FOR _a IN " +
	                          contract::CheckedAlgorithms(fn, f) + "], ' UNION ALL ') || " + tail;
	return std::string("SELECT * FROM query(CASE WHEN budget IS NULL THEN error('") + fn +
	       ": budget is required. Fix: pass budget := <number> for one cost column, or budget := [b1, b2, ...] with "
	       "one budget per cost column.') WHEN len([_b FOR _b IN " +
	       BUDGETS + " IF _b IS NULL]) > 0 THEN error('" + fn +
	       ": budget must be a number or a list of numbers, got ' || budget::VARCHAR || '.') WHEN len(" + BUDGETS +
	       ") <> len(" + COST_NAMES + ") THEN error('" + fn + ": ' || len(" + COST_NAMES +
	       ") || ' cost column(s) but ' || len(" + BUDGETS +
	       ") || ' budget(s). Fix: give one budget per cost column, in the same order.') ELSE " + query + " END)";
}

std::string LongTail() {
	using contract::Dyn;
	return Dyn(") SELECT {gout}model_id, unit, option, value, cost, ") + " || " + BudgetText() + " || " +
	       Dyn(" AS budget, selected, status, violated, guarantee, bound, gap, row_number() OVER (ORDER BY _g, "
	           "model_id, _i) AS row_order FROM (SELECT _g, model_id, _r.status AS status, _r.violated AS violated, "
	           "_r.guarantee AS guarantee, _r.bound AS bound, _r.gap AS gap, unnest(_us) AS unit, unnest(_os) AS "
	           "option, unnest(_vs) AS value, unnest(_cs) AS cost, unnest(_r.chosen) AS selected, "
	           "generate_subscripts(_us, 1) AS _i FROM _sol) ORDER BY row_order");
}

std::string ObjectivesTail() {
	using contract::Dyn;
	return Dyn(") SELECT {gout}model_id, metric, value, conf_low, conf_high, row_number() OVER (ORDER BY _g, "
	           "model_id, metric) AS row_order FROM (SELECT _g, model_id, unnest(_names) AS metric, unnest(_vals) AS "
	           "value, NULL::DOUBLE AS conf_low, NULL::DOUBLE AS conf_high FROM (SELECT _g, model_id, ['total_value', "
	           "'bound', 'gap', 'proven_optimal', 'units'] || ['total_cost[' || _k || ']' FOR _k IN range(1, len(_b) "
	           "+ 1)] || ['shadow_price[' || _k || ']' FOR _k IN range(1, len(_b) + 1)] AS _names, [_r.total_value, "
	           "_r.bound, _r.gap, CASE WHEN _r.guarantee = 'exact' AND _r.status <> 'infeasible' THEN 1.0 ELSE 0.0 "
	           "END, coalesce(list_max(_uis), 0)::DOUBLE] || [_r.total_cost[_k] FOR _k IN range(1, len(_b) + 1)] || "
	           "[_r.shadow_price[_k] FOR _k IN range(1, len(_b) + 1)] AS _vals FROM (SELECT *, ") +
	       " || " + BudgetText() + " || " + Dyn(" AS _b FROM _sol))) ORDER BY row_order");
}

const char *const BY_NOTE =
    " data is a table name or a '(SELECT ...)' string with one row per option; unit_col, option_col and value_col "
    "are column names; cost_col is ONE column name (one budget) or a LIST of column names, one per budget, in budget "
    "order (e.g. ['cash', 'heads']); budget := a number, or a list with one budget per cost column (required). "
    "Options are ordered by unit, then option, and their costs are summed in that order. A (unit, option) pair may "
    "appear once per group. Each group of data is one instance, solved by every mckp_* algorithm in algorithms "
    "(default ['best_of']).";

void RegisterProducers(ExtensionLoader &loader) {
	for (auto is_long : {true, false}) {
		const std::string suffix = is_long ? "mckp_by" : "mckp_objectives_by";
		const std::string primary = "anofox_optimize_" + suffix;
		const std::string description =
		    is_long ? std::string("Table macro: the multiple-choice knapsack as one row per option (the anofox "
		                          "integration contract's `choice` schema): the group column, model_id (the "
		                          "algorithm), unit, option, value, cost (one entry per budget), budget, selected "
		                          "(exactly one true per unit; NULL when there is no plan), status, violated, "
		                          "guarantee, bound, gap. WHERE selected gives the plan. An infeasible group keeps its "
		                          "rows, with selected NULL, status 'infeasible' and the budget to raise in "
		                          "violated.") +
		                  BY_NOTE
		            : std::string("Table macro: the objectives of the multiple-choice knapsack per group and "
		                          "algorithm (the anofox integration contract's `summary` schema): the group column, "
		                          "model_id (the algorithm), metric, value, conf_low, conf_high. Metrics: total_value, "
		                          "total_cost[k] and shadow_price[k] per budget (the LP relaxation's dual), units, "
		                          "bound, gap (NULL when unknown) and proven_optimal (1.0 or 0.0). Same arguments as "
		                          "mckp_by.");
		const std::string example =
		    is_long ? "SELECT * FROM opt_mckp_by('levers', 'warehouse', 'lever', 'saving', ['cash', 'heads'], "
		              "budget := [90, 6], algorithms := ['greedy_incremental', 'best_of']);"
		            : "SELECT * FROM opt_mckp_objectives_by('levers', 'warehouse', 'lever', 'saving', ['cash', "
		              "'heads'], budget := [90, 6]);";
		const auto tail = is_long ? LongTail() : ObjectivesTail();
		for (auto &name : {primary, "opt_" + suffix}) {
			const auto body = ByBody(name, tail);
			auto info = anofox_optimize::MakeTableMacroInfo(name, BY_PARAMETERS, BY_DEFAULTS, body.c_str());
			info->temporary = true;
			info->internal = true;
			if (name != primary) {
				info->alias_of = duckdb_compat::Ident(primary);
			}
			FunctionDescription fd;
			fd.parameter_names = {"data",     "unit_col", "option_col", "value_col",
			                      "cost_col", "budget",   "group_col",  "algorithms"};
			fd.description = description;
			fd.examples = {example};
			fd.categories = {"optimize", "mckp"};
			info->descriptions.push_back(std::move(fd));
			loader.RegisterFunction(*info);
			contract::RegisterFunctionTags(name, {{"anofox.contract", contract::PRODUCER_CONTRACT_VERSION},
			                                      {"anofox.output", is_long ? "choice" : "summary"},
			                                      {"anofox.requires", REQUIRES},
			                                      {"anofox.assumes", ASSUMES}});
		}
	}
}

} // namespace

void RegisterMckpFunctions(ExtensionLoader &loader) {
	for (auto &m : Members()) {
		const std::string canonical = std::string("anofox_optimize_mckp_") + m.name;
		AddMember(loader, canonical, m.fn, m.text, std::string("anofox_optimize_") + m.example, "");
		AddMember(loader, std::string("opt_mckp_") + m.name, m.fn, m.text, std::string("opt_") + m.example, canonical);
	}
	RegisterProducers(loader);
}

} // namespace duckdb
