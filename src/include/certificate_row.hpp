#pragma once

// Writing a result row's certificate (guarantee.hpp) from a family's scalar
// callback: the three fields are the LAST three children of the result
// STRUCT. The fields are first marked valid, so a result vector reused across
// chunks never carries a stale NULL from an earlier row into a finite bound.
// A NULL result row needs nothing: FlatVector::SetNull on the STRUCT already
// sets every child NULL.

// guarantee.hpp uses duckdb_compat::StructChild without including it.
#include "duckdb_compat/struct_vector.hpp"
#include "guarantee.hpp"

#include <algorithm>
#include <cmath>

namespace duckdb {

template <class Entries>
void PutCertificate(Entries &entries, idx_t row, const Certificate &c) {
	const idx_t first = entries.size() - 3;
	for (idx_t k = 0; k < 3; k++) {
		FlatVector::SetNull(duckdb_compat::StructChild(entries[first + k]), row, false);
	}
	WriteCertificate(entries, first, row, c);
}

//! A heuristic answer with a proven bound that was summed in another order than
//! the objective: a bound on the wrong side of the objective by rounding noise
//! only (1e-9 relative) means the answer meets it, and is reported so. A bound
//! further on the wrong side is left as it is, so a broken bound stays visible.
inline Certificate CertifyMinimum(double objective, double lower_bound) {
	if (std::isfinite(lower_bound) && lower_bound > objective &&
	    lower_bound - objective <= 1e-9 * std::max(1.0, std::fabs(objective))) {
		lower_bound = objective;
	}
	return Certificate::Heuristic(objective, lower_bound);
}
inline Certificate CertifyMaximum(double objective, double upper_bound) {
	if (std::isfinite(upper_bound) && upper_bound < objective &&
	    objective - upper_bound <= 1e-9 * std::max(1.0, std::fabs(objective))) {
		upper_bound = objective;
	}
	return Certificate::Heuristic(objective, upper_bound);
}

//! The result STRUCT `fields` followed by the certificate fields.
inline LogicalType StructWithCertificate(child_list_t<LogicalType> fields) {
	AppendCertificateFields(fields);
	return LogicalType::STRUCT(std::move(fields));
}

} // namespace duckdb
