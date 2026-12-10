#pragma once

// The certificate every result carries (#38): what kind of claim the answer
// makes, and the proven bound and gap behind it, so that a caller (or an
// agent, or anofox-evolve) can refuse to present a heuristic answer as optimal.
//
//   guarantee  'exact'      proven optimal: gap = 0
//              'feasible'   valid answer with a proven bound, gap > 0 (a solver
//                           stopped at its time or gap limit)
//              'heuristic'  valid answer, optimality not proven; a bound may
//                           still be shown when one is known
//              'refused'    no answer: the instance is outside documented
//                           limits; every other field of the result is NULL
//   An INFEASIBLE result (status 'infeasible', no plan) uses the same field:
//   'exact' when infeasibility is proven (by a solver or an exhaustive method),
//   'heuristic' when only a heuristic failed to find a plan; bound/gap NULL.
//   bound      a proven bound on the optimum of the family's PRIMARY objective
//              (each description names it); NULL when none is known
//   gap        |objective - bound| / max(|objective|, 1); NULL without a bound
//              'exact' is decided by solver::Agrees (relative, no floor), not
//              by gap: on values far below 1 a gap can be tiny and still real.
//
// The three fields are always the LAST three children of a result STRUCT, so
// existing child indices and field access are unchanged.

#include "duckdb.hpp"
#include "duckdb_compat.hpp"
#include "duckdb_compat/struct_vector.hpp"
#include "solver/highs_model.hpp"

#include <cmath>

namespace duckdb {

enum class Guarantee { EXACT, FEASIBLE, HEURISTIC, REFUSED };

inline const char *GuaranteeName(Guarantee g) {
	switch (g) {
	case Guarantee::EXACT:
		return "exact";
	case Guarantee::FEASIBLE:
		return "feasible";
	case Guarantee::HEURISTIC:
		return "heuristic";
	default:
		return "refused";
	}
}

struct Certificate {
	Guarantee guarantee = Guarantee::HEURISTIC;
	double bound = NAN; // NAN -> SQL NULL
	double gap = NAN;   // NAN -> SQL NULL

	//! A heuristic answer with an optional proven bound.
	static Certificate Heuristic(double objective, double bound = NAN) {
		Certificate c;
		c.guarantee = Guarantee::HEURISTIC;
		if (std::isfinite(bound)) {
			c.bound = bound;
			c.gap = solver::RelativeGap(objective, bound);
			// A heuristic answer that meets a proven bound IS optimal: say so.
			// Relative only (solver::Agrees): an absolute floor made every answer
			// on a small-valued instance "meet" its bound.
			if (solver::Agrees(objective, bound)) {
				return Exact(objective);
			}
		}
		return c;
	}
	static Certificate Exact(double objective) {
		Certificate c;
		c.guarantee = Guarantee::EXACT;
		c.bound = objective;
		c.gap = 0.0;
		return c;
	}
	//! Infeasibility proven: no plan exists.
	static Certificate ProvenInfeasible() {
		Certificate c;
		c.guarantee = Guarantee::EXACT;
		return c;
	}
	static Certificate Refused() {
		Certificate c;
		c.guarantee = Guarantee::REFUSED;
		return c;
	}
	static Certificate FromSolve(const solver::SolveResult &r) {
		Certificate c;
		switch (r.status) {
		case solver::SolveStatus::OPTIMAL:
			return Exact(r.objective);
		case solver::SolveStatus::FEASIBLE:
			c.guarantee = Guarantee::FEASIBLE;
			if (r.has_bound) {
				c.bound = r.bound;
				c.gap = r.gap;
			}
			return c;
		case solver::SolveStatus::INFEASIBLE:
			return ProvenInfeasible();
		default:
			return Refused();
		}
	}
};

//! Append the three certificate fields to a result STRUCT's children.
inline void AppendCertificateFields(child_list_t<LogicalType> &children) {
	children.emplace_back("guarantee", LogicalType::VARCHAR);
	children.emplace_back("bound", LogicalType::DOUBLE);
	children.emplace_back("gap", LogicalType::DOUBLE);
}

//! Write `c` into row `row` of a result STRUCT whose certificate fields start
//! at child `first` (normally entries.size() - 3).
//! `Entries` is whatever StructVector::GetEntries returns on this DuckDB line.
template <class Entries>
void WriteCertificate(Entries &entries, idx_t first, idx_t row, const Certificate &c) {
	auto &g = duckdb_compat::StructChild(entries[first]);
	auto &b = duckdb_compat::StructChild(entries[first + 1]);
	auto &p = duckdb_compat::StructChild(entries[first + 2]);
	duckdb_compat::FlatData<string_t>(g)[row] = StringVector::AddString(g, GuaranteeName(c.guarantee));
	if (std::isfinite(c.bound)) {
		duckdb_compat::FlatData<double>(b)[row] = c.bound;
	} else {
		FlatVector::SetNull(b, row, true);
	}
	if (std::isfinite(c.gap)) {
		duckdb_compat::FlatData<double>(p)[row] = c.gap;
	} else {
		FlatVector::SetNull(p, row, true);
	}
}

} // namespace duckdb
