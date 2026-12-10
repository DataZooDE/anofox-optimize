#include "solver/highs_model.hpp"

#include "Highs.h"

#include <algorithm>
#include <cmath>
#include <map>

namespace duckdb {
namespace solver {

int64_t LinearTemplate::AddColumn(double cost, double lower, double upper, bool is_integer) {
	objective.push_back(cost);
	col_lower.push_back(lower);
	col_upper.push_back(upper);
	if (is_integer || !integer.empty()) {
		integer.resize(objective.size() - 1, false);
		integer.push_back(is_integer);
	}
	return static_cast<int64_t>(objective.size()) - 1;
}

void LinearTemplate::AddRow(LinearRow row) {
	rows.push_back(std::move(row));
}

bool LinearTemplate::HasIntegers() const {
	return std::any_of(integer.begin(), integer.end(), [](bool b) { return b; });
}

const char *StatusName(SolveStatus status) {
	switch (status) {
	case SolveStatus::OPTIMAL:
		return "optimal";
	case SolveStatus::FEASIBLE:
		return "feasible";
	case SolveStatus::INFEASIBLE:
		return "infeasible";
	default:
		return "refused";
	}
}

double RelativeGap(double objective, double bound) {
	return std::fabs(objective - bound) / std::max(std::fabs(objective), 1.0);
}

bool Agrees(double objective, double bound, double rel_tol) {
	if (!std::isfinite(objective) || !std::isfinite(bound)) {
		return false;
	}
	return std::fabs(objective - bound) <= rel_tol * std::max(std::fabs(objective), std::fabs(bound));
}

namespace {

double Clip(double v) {
	return v >= INF ? kHighsInf : (v <= -INF ? -kHighsInf : v);
}

//! The factor the objective is multiplied by before HiGHS sees it. HiGHS
//! judges optimality with ABSOLUTE tolerances (feasibility 1e-6, MIP gap), so on
//! an instance whose costs are all far below 1 it stopped at a fraction of the
//! optimum and called that optimal: mckp_exact with values x1e-10 returned 20495
//! (rescaled) against 23545. Costs are brought up to a largest |cost| of 1; the
//! objective, bound and duals are scaled back. Costs of 1 or more are passed as
//! they are, so ordinary instances solve exactly as before.
double ObjectiveScale(const LinearTemplate &m) {
	double largest = 0;
	for (auto c : m.objective) {
		if (std::isfinite(c)) {
			largest = std::max(largest, std::fabs(c));
		}
	}
	return largest > 0 && largest < 1.0 ? 1.0 / largest : 1.0;
}

HighsLp ToLp(const LinearTemplate &m, bool relax, double scale = 1.0) {
	HighsLp lp;
	lp.num_col_ = static_cast<HighsInt>(m.objective.size());
	lp.num_row_ = static_cast<HighsInt>(m.rows.size());
	lp.sense_ = m.maximize ? ObjSense::kMaximize : ObjSense::kMinimize;
	lp.col_cost_ = m.objective;
	for (auto &c : lp.col_cost_) {
		c *= scale;
	}
	lp.col_lower_.resize(m.col_lower.size());
	lp.col_upper_.resize(m.col_upper.size());
	std::transform(m.col_lower.begin(), m.col_lower.end(), lp.col_lower_.begin(), Clip);
	std::transform(m.col_upper.begin(), m.col_upper.end(), lp.col_upper_.begin(), Clip);
	// Column-wise (HiGHS' native format): a row-wise matrix passed through
	// HighsLp was trimmed as if it were column-wise when the row and column
	// counts differ from what the trimming expects, silently dropping
	// coefficients. Entries of one row that name the same column are summed.
	const size_t n = m.objective.size();
	std::vector<std::vector<std::pair<HighsInt, double>>> by_col(n);
	for (size_t i = 0; i < m.rows.size(); i++) {
		const auto &row = m.rows[i];
		lp.row_lower_.push_back(Clip(row.lower));
		lp.row_upper_.push_back(Clip(row.upper));
		for (auto &c : row.coef) {
			auto &col = by_col.at(static_cast<size_t>(c.first)); // a template bug, never user input
			if (!col.empty() && col.back().first == static_cast<HighsInt>(i)) {
				col.back().second += c.second;
			} else {
				col.emplace_back(static_cast<HighsInt>(i), c.second);
			}
		}
	}
	lp.a_matrix_.format_ = MatrixFormat::kColwise;
	lp.a_matrix_.num_col_ = lp.num_col_;
	lp.a_matrix_.num_row_ = lp.num_row_;
	lp.a_matrix_.start_.assign(1, 0);
	for (auto &col : by_col) {
		for (auto &e : col) {
			if (e.second != 0.0) {
				lp.a_matrix_.index_.push_back(e.first);
				lp.a_matrix_.value_.push_back(e.second);
			}
		}
		lp.a_matrix_.start_.push_back(static_cast<HighsInt>(lp.a_matrix_.index_.size()));
	}
	if (!relax && m.HasIntegers()) {
		lp.integrality_.resize(m.objective.size(), HighsVarType::kContinuous);
		for (size_t j = 0; j < m.integer.size(); j++) {
			if (m.integer[j]) {
				lp.integrality_[j] = HighsVarType::kInteger;
			}
		}
	}
	return lp;
}

void Configure(Highs &h, const SolveOptions &o) {
	h.setOptionValue("output_flag", false);
	h.setOptionValue("threads", 1);
	h.setOptionValue("random_seed", 0);
	h.setOptionValue("presolve", "on");
	h.setOptionValue("time_limit", o.time_limit);
	h.setOptionValue("mip_rel_gap", o.mip_gap);
	// HiGHS' default absolute gap (1e-6) let a solve stop early on small-valued
	// instances; the claim is judged afterwards by Agrees, relative only.
	h.setOptionValue("mip_abs_gap", 0.0);
}

//! Which constraint group cannot be met: minimise total slack over a copy of
//! the model with one nonnegative slack per row side (integrality kept, so a
//! MIP that is LP-feasible but integer-infeasible is still explained), and
//! name the group that needs the most. Deterministic, needs no IIS.
std::string ViolatedGroup(const LinearTemplate &m, const SolveOptions &o) {
	LinearTemplate p = m;
	p.maximize = false;
	std::fill(p.objective.begin(), p.objective.end(), 0.0);
	std::vector<std::pair<int64_t, int64_t>> slack(m.rows.size(), {-1, -1});
	for (size_t i = 0; i < p.rows.size(); i++) {
		auto &row = p.rows[i];
		if (!row.can_violate) {
			continue;
		}
		if (row.lower > -INF) {
			slack[i].first = p.AddColumn(1.0, 0.0, INF, false);
			row.coef.emplace_back(slack[i].first, 1.0); // may lift the row up to its lower bound
		}
		if (row.upper < INF) {
			slack[i].second = p.AddColumn(1.0, 0.0, INF, false);
			row.coef.emplace_back(slack[i].second, -1.0); // may push it down to its upper bound
		}
	}
	Highs h;
	Configure(h, o);
	if (h.passModel(ToLp(p, false)) == HighsStatus::kError || h.run() == HighsStatus::kError) {
		return "";
	}
	const auto &x = h.getSolution().col_value;
	if (x.size() < p.objective.size()) {
		return "";
	}
	std::map<std::string, double> by_group;
	for (size_t i = 0; i < m.rows.size(); i++) {
		double s = 0;
		if (slack[i].first >= 0) {
			s += x[slack[i].first];
		}
		if (slack[i].second >= 0) {
			s += x[slack[i].second];
		}
		by_group[m.rows[i].group] += s;
	}
	std::string worst;
	double most = 1e-9;
	for (auto &g : by_group) { // std::map: ties go to the first group name, deterministically
		if (g.second > most) {
			most = g.second;
			worst = g.first;
		}
	}
	return worst;
}

//! Duals of the LP with every integer column fixed at its incumbent value.
std::vector<double> FixedLpDuals(const LinearTemplate &m, const std::vector<double> &x, const SolveOptions &o) {
	LinearTemplate f = m;
	for (size_t j = 0; j < f.integer.size(); j++) {
		if (f.integer[j]) {
			f.col_lower[j] = f.col_upper[j] = std::round(x[j]);
		}
	}
	f.integer.clear();
	const double scale = ObjectiveScale(f);
	Highs h;
	Configure(h, o);
	if (h.passModel(ToLp(f, true, scale)) == HighsStatus::kError || h.run() == HighsStatus::kError ||
	    h.getModelStatus() != HighsModelStatus::kOptimal) {
		return {};
	}
	auto dual = h.getSolution().row_dual;
	for (auto &d : dual) {
		d /= scale;
	}
	return dual;
}

SolveResult Run(const LinearTemplate &m, const SolveOptions &o, bool relax) {
	SolveResult r;
	if (o.max_columns > 0 && static_cast<int64_t>(m.objective.size()) > o.max_columns) {
		r.reason = "the model has " + std::to_string(m.objective.size()) + " variables, over this family's limit of " +
		           std::to_string(o.max_columns);
		return r;
	}
	const bool mip = !relax && m.HasIntegers();
	const double scale = ObjectiveScale(m);
	Highs h;
	Configure(h, o);
	if (h.passModel(ToLp(m, relax, scale)) == HighsStatus::kError) {
		r.reason = "the solver rejected the generated model";
		return r;
	}
	if (h.run() == HighsStatus::kError) {
		r.reason = "the solver failed: " + h.modelStatusToString(h.getModelStatus());
		return r;
	}
	const auto status = h.getModelStatus();
	const auto &info = h.getInfo();
	const bool has_solution = info.primal_solution_status == kSolutionStatusFeasible;
	if (status == HighsModelStatus::kInfeasible) {
		r.status = SolveStatus::INFEASIBLE;
		r.violated = ViolatedGroup(m, o);
		return r;
	}
	if (status == HighsModelStatus::kOptimal) {
		r.status = SolveStatus::OPTIMAL;
	} else if (has_solution && (status == HighsModelStatus::kTimeLimit || status == HighsModelStatus::kIterationLimit ||
	                            status == HighsModelStatus::kSolutionLimit || status == HighsModelStatus::kInterrupt)) {
		r.status = SolveStatus::FEASIBLE;
	} else {
		r.reason = "the solver stopped without a feasible answer: " + h.modelStatusToString(status);
		return r;
	}
	r.x = h.getSolution().col_value;
	r.objective = info.objective_function_value / scale;
	if (mip) {
		r.bound = info.mip_dual_bound / scale;
		r.has_bound = std::isfinite(info.mip_dual_bound) && std::fabs(info.mip_dual_bound) < kHighsInf;
		r.row_dual = FixedLpDuals(m, r.x, o);
	} else {
		r.bound = r.objective; // an optimal LP is its own bound
		r.has_bound = r.status == SolveStatus::OPTIMAL;
		if (h.getSolution().dual_valid) {
			r.row_dual = h.getSolution().row_dual;
			for (auto &d : r.row_dual) {
				d /= scale;
			}
		}
	}
	r.gap = r.has_bound ? RelativeGap(r.objective, r.bound) : 0.0;
	// HiGHS' "optimal" is a claim within its tolerances, and with a positive
	// mip_gap within that gap: neither is a proof. A MIP is reported OPTIMAL
	// only when its own dual bound meets the objective (relative, no absolute
	// floor); otherwise FEASIBLE with the real bound and gap.
	if (r.status == SolveStatus::OPTIMAL) {
		if (!mip || (r.has_bound && Agrees(r.objective, r.bound, SOLVER_CERTIFY_TOLERANCE))) {
			r.bound = r.objective;
			r.gap = 0.0;
		} else {
			r.status = SolveStatus::FEASIBLE;
		}
	}
	return r;
}

} // namespace

SolveResult Solve(const LinearTemplate &model, const SolveOptions &options) {
	return Run(model, options, false);
}

SolveResult SolveRelaxation(const LinearTemplate &model, const SolveOptions &options) {
	return Run(model, options, true);
}

} // namespace solver
} // namespace duckdb
