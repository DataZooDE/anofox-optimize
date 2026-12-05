#pragma once
#include "duckdb.hpp"

namespace duckdb {
// Selection where the items INTERACT — the value of a set is not the sum
// of its parts.
//
// * assortment (P5): listing a product cannibalizes demand from the
//   other listed products ('cannibalize'), or keeps it and catches what
//   delisted products hand over ('recapture'); demand_on_delist names
//   which. A top-N-by-margin rule misses both. Plain knapsack cannot
//   express either: its objective is separable and these are quadratic.
// * portfolio (P7): choosing at most K assets and their weights to
//   maximise Sharpe, where risk depends on the covariance BETWEEN the
//   chosen assets.
void RegisterSelectionFunctions(ExtensionLoader &loader);
} // namespace duckdb
