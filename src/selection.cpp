#include "selection.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include "certificate_row.hpp"
#include "register_alias.hpp"
#include "duckdb_compat/list_vector.hpp"
#include "duckdb_compat/struct_vector.hpp"

#ifdef ANOFOX_TELEMETRY_ENABLED
#include "telemetry.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

namespace duckdb {

namespace {

// ---------------------------------------------------------------- P5 --

struct Assortment {
	vector<bool> listed;
	double captured_margin = 0;
};

//! An assortment objective: what a listed set is worth. Two genuinely
//! different real decisions share this shape, and they are close to
//! opposites, so which one a caller wants is never inferable from the
//! inputs — the caller names it with demand_on_delist.
using AssortmentObjective = double (*)(const vector<double> &, const vector<double> &,
                                       const vector<double> &, idx_t, const vector<bool> &);

//! CANNIBALIZE objective: each listed product earns
//! margin * (base_demand - demand lost to the OTHER LISTED products).
//! The decision is "these products steal from each other, so do not
//! shelf near-duplicates". The quadratic term is what a separable
//! knapsack cannot represent.
double CapturedMargin(const vector<double> &margin, const vector<double> &demand,
                      const vector<double> &sub, idx_t n, const vector<bool> &listed) {
	double total = 0;
	for (idx_t i = 0; i < n; i++) {
		if (!listed[i]) {
			continue;
		}
		double d = demand[i];
		for (idx_t j = 0; j < n; j++) {
			if (j != i && listed[j]) {
				d -= sub[j * n + i] * demand[j];
			}
		}
		total += margin[i] * std::max(0.0, d);
	}
	return total;
}

//! RECAPTURE objective: every listed product keeps its own margin *
//! base_demand in full, and additionally earns the demand that DELISTED
//! products hand to it, captured at the LISTED product's own margin.
//! The decision is "we must drop products; which survivors soak up the
//! orphaned demand most profitably".
//!
//! This is not a variant of the cannibalization objective, it is close
//! to its opposite: there, listed neighbours are a liability; here, a
//! listed product is worth MORE when the products it substitutes for are
//! delisted. A high-margin, low-demand product can be worth listing
//! purely as a recapture sink — which is precisely the choice a
//! margin*demand ranking cannot see.
double RecapturedMargin(const vector<double> &margin, const vector<double> &demand,
                        const vector<double> &sub, idx_t n, const vector<bool> &listed) {
	double total = 0;
	for (idx_t i = 0; i < n; i++) {
		if (listed[i]) {
			total += margin[i] * demand[i];
		}
	}
	for (idx_t j = 0; j < n; j++) {
		if (listed[j]) {
			continue;
		}
		for (idx_t i = 0; i < n; i++) {
			if (i != j && listed[i]) {
				total += demand[j] * sub[j * n + i] * margin[i];
			}
		}
	}
	return total;
}

Assortment Score(AssortmentObjective obj, const vector<double> &margin,
                 const vector<double> &demand, const vector<double> &sub, idx_t n,
                 vector<bool> listed) {
	Assortment a;
	a.captured_margin = obj(margin, demand, sub, n, listed);
	a.listed = std::move(listed);
	return a;
}

//! Top-K by standalone margin*demand, ignoring cannibalization. The
//! obvious rule, and the one that overstates its own result — a search
//! needs it present to have something to beat.
Assortment TopMargin(AssortmentObjective obj, const vector<double> &margin,
                     const vector<double> &demand, const vector<double> &sub, idx_t n,
                     idx_t max_listed) {
	vector<idx_t> order(n);
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(),
	                 [&](idx_t a, idx_t b) { return margin[a] * demand[a] > margin[b] * demand[b]; });
	vector<bool> listed(n, false);
	for (idx_t k = 0; k < std::min(max_listed, n); k++) {
		listed[order[k]] = true;
	}
	return Score(obj, margin, demand, sub, n, std::move(listed));
}

//! Add whichever product raises TOTAL captured margin most, accounting
//! for what it takes from the products already listed. Stops when no
//! addition helps, even below the shelf limit — listing a pure
//! cannibalizer loses money.
Assortment GreedyMarginal(AssortmentObjective obj, const vector<double> &margin,
                          const vector<double> &demand, const vector<double> &sub, idx_t n,
                          idx_t max_listed) {
	vector<bool> listed(n, false);
	// The empty set is not worth zero under every objective (recapture
	// pays nothing when nothing is listed, but the baseline must still
	// come from the objective, not be assumed).
	double best_total = obj(margin, demand, sub, n, listed);
	for (idx_t k = 0; k < std::min(max_listed, n); k++) {
		idx_t best_item = n;
		double best_gain = 0;
		for (idx_t i = 0; i < n; i++) {
			if (listed[i]) {
				continue;
			}
			listed[i] = true;
			const double total = obj(margin, demand, sub, n, listed);
			listed[i] = false;
			if (total - best_total > best_gain + 1e-12) {
				best_gain = total - best_total;
				best_item = i;
			}
		}
		if (best_item == n) {
			break;
		}
		listed[best_item] = true;
		best_total += best_gain;
	}
	return Score(obj, margin, demand, sub, n, std::move(listed));
}

//! Greedy, then swap a listed product for an unlisted one while it helps.
Assortment SelectionLocalSearch(AssortmentObjective obj, const vector<double> &margin,
                                const vector<double> &demand, const vector<double> &sub, idx_t n,
                                idx_t max_listed) {
	auto best = GreedyMarginal(obj, margin, demand, sub, n, max_listed);
	bool improved = true;
	while (improved) {
		improved = false;
		for (idx_t i = 0; i < n && !improved; i++) {
			if (!best.listed[i]) {
				continue;
			}
			for (idx_t j = 0; j < n; j++) {
				if (best.listed[j]) {
					continue;
				}
				auto trial = best.listed;
				trial[i] = false;
				trial[j] = true;
				const double total = obj(margin, demand, sub, n, trial);
				if (total > best.captured_margin + 1e-12) {
					best.listed = std::move(trial);
					best.captured_margin = total;
					improved = true;
					break;
				}
			}
		}
	}
	return best;
}

Assortment BestOfAssortment(AssortmentObjective obj, const vector<double> &margin,
                            const vector<double> &demand, const vector<double> &sub, idx_t n,
                            idx_t max_listed) {
	auto best = SelectionLocalSearch(obj, margin, demand, sub, n, max_listed);
	for (auto c : {GreedyMarginal(obj, margin, demand, sub, n, max_listed),
	               TopMargin(obj, margin, demand, sub, n, max_listed)}) {
		if (c.captured_margin > best.captured_margin) {
			best = c;
		}
	}
	return best;
}

//! The economics a caller names with demand_on_delist. The algorithms above
//! are shared verbatim by both, so a fix to the search benefits both models
//! and neither can silently drift from the other; only the objective differs.
struct AssortmentModel {
	const char *name;
	AssortmentObjective objective;
};
constexpr AssortmentModel ASSORTMENT_MODELS[] = {{"cannibalize", CapturedMargin}, {"recapture", RecapturedMargin}};

//! demand_on_delist, trimmed and case-folded; anything but the two names is an
//! error. There is no default: the data cannot say which economics is meant.
const AssortmentModel &ReadAssortmentModel(const string_t &raw) {
	const auto given = raw.GetString();
	auto key = given;
	StringUtil::Trim(key);
	key = StringUtil::Lower(key);
	for (auto &m : ASSORTMENT_MODELS) {
		if (key == m.name) {
			return m;
		}
	}
	throw InvalidInputException(
	    "demand_on_delist must be 'cannibalize' or 'recapture', got '%s'. 'cannibalize': listed products take "
	    "demand from each other; 'recapture': the demand of delisted products moves to the listed ones.",
	    given);
}

using AssortmentMember = Assortment (*)(AssortmentObjective, const vector<double> &, const vector<double> &,
                                        const vector<double> &, idx_t, idx_t);

vector<double> ReadDoubles(Vector &v, idx_t count, idx_t row, const char *what, idx_t expect) {
	UnifiedVectorFormat data;
	duckdb_compat::ToUnifiedFormat(v, count, data);
	auto lists = UnifiedVectorFormat::GetData<list_entry_t>(data);
	const auto li = data.sel->get_index(row);
	if (!data.validity.RowIsValid(li)) {
		throw InvalidInputException("%s must not be NULL", what);
	}
	auto &child = ListVector::GetEntry(v);
	UnifiedVectorFormat cd;
	duckdb_compat::ToUnifiedFormat(child, ListVector::GetListSize(v), cd);
	auto values = UnifiedVectorFormat::GetData<double>(cd);
	const auto entry = lists[li];
	if (expect && entry.length != expect) {
		throw InvalidInputException("%s has %llu entries but %llu were required", what,
		                            static_cast<uint64_t>(entry.length),
		                            static_cast<uint64_t>(expect));
	}
	vector<double> out;
	out.reserve(entry.length);
	for (idx_t i = 0; i < entry.length; i++) {
		const auto ci = cd.sel->get_index(entry.offset + i);
		if (!cd.validity.RowIsValid(ci)) {
			throw InvalidInputException("%s entry %llu is NULL — a NULL cannot be compared, so "
			                            "that item would be silently unselectable",
			                            what, static_cast<uint64_t>(i));
		}
		const double x = values[ci];
		if (!std::isfinite(x)) {
			throw InvalidInputException("%s entry %llu is %f — values must be finite", what,
			                            static_cast<uint64_t>(i), x);
		}
		out.push_back(x);
	}
	return out;
}

// ---------------------------------------------------------------- P7 --

struct Portfolio {
	vector<double> weights;
	double expected_return = 0;
	double volatility = 0;
	double sharpe = 0;
};

double PortfolioVariance(const vector<double> &cov, idx_t n, const vector<double> &w) {
	double v = 0;
	for (idx_t i = 0; i < n; i++) {
		if (w[i] == 0) {
			continue;
		}
		for (idx_t j = 0; j < n; j++) {
			v += w[i] * w[j] * cov[i * n + j];
		}
	}
	return v;
}

Portfolio ScorePortfolio(const vector<double> &ret, const vector<double> &cov, idx_t n,
                         vector<double> w) {
	Portfolio p;
	p.weights = std::move(w);
	for (idx_t i = 0; i < n; i++) {
		p.expected_return += p.weights[i] * ret[i];
	}
	p.volatility = std::sqrt(std::max(0.0, PortfolioVariance(cov, n, p.weights)));
	p.sharpe = p.volatility > 1e-12 ? p.expected_return / p.volatility : 0.0;
	return p;
}

//! Project onto {sum w = 1, 0 <= w <= cap} over a fixed support.
vector<double> ProjectWeights(vector<double> w, const vector<idx_t> &support, double cap) {
	for (int iter = 0; iter < 200; iter++) {
		double total = 0;
		for (auto i : support) {
			w[i] = std::min(cap, std::max(0.0, w[i]));
			total += w[i];
		}
		if (std::fabs(total - 1.0) < 1e-12) {
			break;
		}
		const double adjust = (1.0 - total) / static_cast<double>(support.size());
		for (auto i : support) {
			w[i] += adjust;
		}
	}
	return w;
}

//! Maximise Sharpe over a FIXED support by projected gradient ascent.
Portfolio OptimiseSupport(const vector<double> &ret, const vector<double> &cov, idx_t n,
                          const vector<idx_t> &support, double cap) {
	vector<double> w(n, 0.0);
	for (auto i : support) {
		w[i] = 1.0 / static_cast<double>(support.size());
	}
	w = ProjectWeights(std::move(w), support, cap);
	double step = 0.05;
	auto best = ScorePortfolio(ret, cov, n, w);
	for (int iter = 0; iter < 400; iter++) {
		const double var = std::max(1e-18, PortfolioVariance(cov, n, w));
		const double vol = std::sqrt(var);
		const double mu = best.expected_return;
		vector<double> grad(n, 0.0);
		for (auto i : support) {
			double cw = 0;
			for (idx_t j = 0; j < n; j++) {
				cw += cov[i * n + j] * w[j];
			}
			grad[i] = ret[i] / vol - mu * cw / (var * vol);
		}
		auto trial = w;
		for (auto i : support) {
			trial[i] += step * grad[i];
		}
		trial = ProjectWeights(std::move(trial), support, cap);
		auto scored = ScorePortfolio(ret, cov, n, trial);
		if (scored.sharpe > best.sharpe) {
			best = scored;
			w = std::move(trial);
		} else {
			step *= 0.7;
			if (step < 1e-9) {
				break;
			}
		}
	}
	return best;
}

vector<idx_t> TopKByReturn(const vector<double> &ret, idx_t n, idx_t k) {
	vector<idx_t> order(n);
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) { return ret[a] > ret[b]; });
	order.resize(std::min(k, n));
	return order;
}

//! Top-K by expected return, equally weighted. Ignores covariance
//! entirely, so it happily buys K assets that all move together.
Portfolio TopReturnEqualWeight(const vector<double> &ret, const vector<double> &cov, idx_t n,
                               idx_t k, double cap) {
	auto support = TopKByReturn(ret, n, k);
	if (support.empty()) {
		return Portfolio {vector<double>(n, 0.0), 0, 0, 0};
	}
	vector<double> w(n, 0.0);
	for (auto i : support) {
		w[i] = 1.0 / static_cast<double>(support.size());
	}
	return ScorePortfolio(ret, cov, n, ProjectWeights(std::move(w), support, cap));
}

//! Top-K by return, then optimize the WEIGHTS on that support.
Portfolio TopReturnOptimised(const vector<double> &ret, const vector<double> &cov, idx_t n, idx_t k,
                             double cap) {
	auto support = TopKByReturn(ret, n, k);
	if (support.empty()) {
		return Portfolio {vector<double>(n, 0.0), 0, 0, 0};
	}
	return OptimiseSupport(ret, cov, n, support, cap);
}

//! Grow the support greedily by whichever asset most improves Sharpe
//! after re-optimizing weights — so it can pick a lower-return asset
//! that diversifies. This is the member that uses the covariance.
Portfolio GreedySharpe(const vector<double> &ret, const vector<double> &cov, idx_t n, idx_t k,
                       double cap) {
	const idx_t limit = std::min(k, n);
	if (limit == 0) {
		return Portfolio {vector<double>(n, 0.0), 0, 0, 0};
	}
	// Weights sum to 1 and none may exceed `cap`, so no support smaller
	// than ceil(1/cap) can hold a feasible portfolio at all. Sharpe is
	// meaningless below that size, so the set is grown by expected return
	// until it is feasible and only then greedily on Sharpe.
	//
	// Testing feasibility on every INTERMEDIATE support instead skipped
	// every single-asset candidate on the first step and returned an
	// empty portfolio scoring 0 — caught by the family-spread check.
	const idx_t min_support =
	    static_cast<idx_t>(std::ceil(1.0 / cap - 1e-9));
	vector<idx_t> support;
	auto by_return = TopKByReturn(ret, n, n);
	for (auto i : by_return) {
		if (support.size() >= std::min(min_support, limit)) {
			break;
		}
		support.push_back(i);
	}
	if (support.size() < min_support) {
		// Cannot be made feasible within the holding limit; the caller-facing
		// guard rejects this before we get here, so this is defence only.
		return Portfolio {vector<double>(n, 0.0), 0, 0, 0};
	}
	Portfolio best = OptimiseSupport(ret, cov, n, support, cap);

	while (support.size() < limit) {
		idx_t best_add = n;
		Portfolio best_trial = best;
		for (idx_t i = 0; i < n; i++) {
			if (std::find(support.begin(), support.end(), i) != support.end()) {
				continue;
			}
			auto trial_support = support;
			trial_support.push_back(i);
			auto trial = OptimiseSupport(ret, cov, n, trial_support, cap);
			if (trial.sharpe > best_trial.sharpe + 1e-12) {
				best_trial = trial;
				best_add = i;
			}
		}
		if (best_add == n) {
			break;
		}
		support.push_back(best_add);
		best = best_trial;
	}

	// Then SWAP: replace a held asset with an unheld one while that
	// improves Sharpe. Growth alone is not enough — when the holding
	// limit equals the minimum feasible support (k=2 at a 0.6 cap, say)
	// there is no room to grow, so a purely additive greedy can only ever
	// return its return-ranked seed and ties the naive member exactly.
	// Substitution is what lets it drop a high-return asset for a hedge.
	bool improved = true;
	while (improved) {
		improved = false;
		for (idx_t si = 0; si < support.size() && !improved; si++) {
			for (idx_t j = 0; j < n; j++) {
				if (std::find(support.begin(), support.end(), j) != support.end()) {
					continue;
				}
				auto trial_support = support;
				trial_support[si] = j;
				auto trial = OptimiseSupport(ret, cov, n, trial_support, cap);
				if (trial.sharpe > best.sharpe + 1e-12) {
					support = std::move(trial_support);
					best = trial;
					improved = true;
					break;
				}
			}
		}
	}
	return best;
}

Portfolio BestOfPortfolio(const vector<double> &ret, const vector<double> &cov, idx_t n, idx_t k,
                          double cap) {
	auto best = GreedySharpe(ret, cov, n, k, cap);
	for (auto c : {TopReturnOptimised(ret, cov, n, k, cap),
	               TopReturnEqualWeight(ret, cov, n, k, cap)}) {
		if (c.sharpe > best.sharpe) {
			best = c;
		}
	}
	return best;
}

} // namespace

static void AddPortfolioFunction(ExtensionLoader &loader, const string &name,
                                 Portfolio (*fn)(const vector<double> &, const vector<double> &,
                                                 idx_t, idx_t, double),
                                 const string &description, const string &example, const string &alias_of) {
	auto return_type = StructWithCertificate({{"weights", LogicalType::LIST(LogicalType::DOUBLE)},
	                                          {"expected_return", LogicalType::DOUBLE},
	                                          {"volatility", LogicalType::DOUBLE},
	                                          {"sharpe", LogicalType::DOUBLE}});
	ScalarFunction function(
	    duckdb_compat::FunctionName(name),
	    {LogicalType::LIST(LogicalType::DOUBLE), LogicalType::LIST(LogicalType::DOUBLE),
	     LogicalType::BIGINT, LogicalType::DOUBLE},
	    return_type, [fn, name](DataChunk &args, ExpressionState &, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		    PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		    const idx_t count = args.size();
		    result.SetVectorType(VectorType::FLAT_VECTOR);
		    UnifiedVectorFormat k_data, cap_data;
		    duckdb_compat::ToUnifiedFormat(args.data[2], count, k_data);
		    duckdb_compat::ToUnifiedFormat(args.data[3], count, cap_data);
		    auto ks = UnifiedVectorFormat::GetData<int64_t>(k_data);
		    auto caps = UnifiedVectorFormat::GetData<double>(cap_data);

		    auto &entries = StructVector::GetEntries(result);
		    auto &w_vec = duckdb_compat::StructChild(entries[0]);
		    auto w_out = duckdb_compat::FlatData<list_entry_t>(w_vec);
		    auto ret_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[1]));
		    auto vol_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[2]));
		    auto sharpe_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[3]));
		    idx_t offset = 0;

		    for (idx_t row = 0; row < count; row++) {
			    const auto ki = k_data.sel->get_index(row);
			    const auto ci = cap_data.sel->get_index(row);
			    if (!k_data.validity.RowIsValid(ki) || !cap_data.validity.RowIsValid(ci)) {
				    FlatVector::SetNull(result, row, true);
				    w_out[row].offset = offset;
				    w_out[row].length = 0;
				    ret_out[row] = vol_out[row] = sharpe_out[row] = 0;
				    continue;
			    }
			    if (ks[ki] < 0) {
				    throw InvalidInputException("max_holdings must be >= 0, got %lld",
				                                static_cast<long long>(ks[ki]));
			    }
			    const double cap = caps[ci];
			    if (!std::isfinite(cap) || cap <= 0 || cap > 1.0) {
				    throw InvalidInputException(
				        "max_position_size must be in (0,1], got %f — weights sum to 1, so a "
				        "cap outside that range is either unsatisfiable or no constraint",
				        cap);
			    }
			    auto ret = ReadDoubles(args.data[0], count, row, "expected_returns", 0);
			    const idx_t n = ret.size();
			    auto cov = ReadDoubles(args.data[1], count, row, "covariance matrix", n * n);
			    const idx_t k = static_cast<idx_t>(ks[ki]);
			    if (n > 0 && static_cast<double>(std::min(k, n)) * cap < 1.0 - 1e-12) {
				    throw InvalidInputException(
				        "max_holdings %llu at max_position_size %f can hold at most %f of the "
				        "portfolio — weights must sum to 1, so no feasible portfolio exists",
				        static_cast<uint64_t>(k), cap, static_cast<double>(std::min(k, n)) * cap);
			    }

			    const auto p = n == 0 ? Portfolio {} : fn(ret, cov, n, k, cap);
			    ret_out[row] = p.expected_return;
			    vol_out[row] = p.volatility;
			    sharpe_out[row] = p.sharpe;
			    w_out[row].offset = offset;
			    w_out[row].length = p.weights.size();
			    ListVector::Reserve(w_vec, offset + p.weights.size());
			    auto child = duckdb_compat::FlatData<double>(ListVector::GetEntry(w_vec));
			    for (idx_t i = 0; i < p.weights.size(); i++) {
				    child[offset + i] = p.weights[i];
			    }
			    offset += p.weights.size();
			    // No member proves anything about Sharpe: heuristic, no bound.
			    PutCertificate(entries, row, Certificate::Heuristic(p.sharpe));
		    }
		    duckdb_compat::MutableValidity(ListVector::GetEntry(w_vec)).SetAllValid(offset);
		    ListVector::SetListSize(w_vec, offset);
		    FinishResult(args, result);
	    });

	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of,
	                      {"expected_returns", "covariance_matrix", "max_holdings", "max_position_size"},
	                      {"optimize", "portfolio"});
}

static void AddPortfolioFamily(ExtensionLoader &loader, const string &short_name,
                               Portfolio (*fn)(const vector<double> &, const vector<double> &,
                                               idx_t, idx_t, double),
                               const string &description, const string &example) {
	const string canonical = "anofox_optimize_" + short_name;
	AddPortfolioFunction(loader, canonical, fn, description, "anofox_optimize_" + example, "");
	AddPortfolioFunction(loader, "opt_" + short_name, fn, description, "opt_" + example, canonical);
}

static void AddAssortmentFunction(ExtensionLoader &loader, const string &name, AssortmentMember fn,
                                  const string &description, const string &example, const string &alias_of) {
	auto return_type = StructWithCertificate({{"listed", LogicalType::LIST(LogicalType::BOOLEAN)},
	                                          {"captured_margin", LogicalType::DOUBLE},
	                                          {"demand_on_delist", LogicalType::VARCHAR}});
	ScalarFunction function(
	    duckdb_compat::FunctionName(name),
	    {LogicalType::LIST(LogicalType::DOUBLE), LogicalType::LIST(LogicalType::DOUBLE),
	     LogicalType::LIST(LogicalType::DOUBLE), LogicalType::BIGINT, LogicalType::VARCHAR},
	    return_type, [fn, name](DataChunk &args, ExpressionState &, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		    PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		    const idx_t count = args.size();
		    result.SetVectorType(VectorType::FLAT_VECTOR);
		    UnifiedVectorFormat k_data, model_data;
		    duckdb_compat::ToUnifiedFormat(args.data[3], count, k_data);
		    duckdb_compat::ToUnifiedFormat(args.data[4], count, model_data);
		    auto ks = UnifiedVectorFormat::GetData<int64_t>(k_data);
		    auto models = UnifiedVectorFormat::GetData<string_t>(model_data);

		    auto &entries = StructVector::GetEntries(result);
		    auto &listed_vec = duckdb_compat::StructChild(entries[0]);
		    auto listed_out = duckdb_compat::FlatData<list_entry_t>(listed_vec);
		    auto margin_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[1]));
		    auto &model_vec = duckdb_compat::StructChild(entries[2]);
		    auto model_out = duckdb_compat::FlatData<string_t>(model_vec);
		    idx_t offset = 0;

		    for (idx_t row = 0; row < count; row++) {
			    const auto ki = k_data.sel->get_index(row);
			    const auto mi = model_data.sel->get_index(row);
			    // A NULL argument gives a NULL row, as everywhere in this extension; a NULL result
			    // cannot be mistaken for a shelf.
			    if (!k_data.validity.RowIsValid(ki) || !model_data.validity.RowIsValid(mi)) {
				    FlatVector::SetNull(result, row, true);
				    listed_out[row].offset = offset;
				    listed_out[row].length = 0;
				    margin_out[row] = 0;
				    continue;
			    }
			    const auto &model = ReadAssortmentModel(models[mi]);
			    if (ks[ki] < 0) {
				    throw InvalidInputException("max_listed must be >= 0, got %lld",
				                                static_cast<long long>(ks[ki]));
			    }
			    auto margin = ReadDoubles(args.data[0], count, row, "margins", 0);
			    const idx_t n = margin.size();
			    auto demand = ReadDoubles(args.data[1], count, row, "base_demands", n);
			    auto sub = ReadDoubles(args.data[2], count, row, "substitution matrix", n * n);
			    for (auto s : sub) {
				    if (s < 0 || s > 1) {
					    throw InvalidInputException(
					        "substitution entries must be in [0,1], got %f — an entry outside "
					        "that range would create or destroy demand rather than move it",
					        s);
				    }
			    }

			    const auto a = n == 0 ? Assortment {}
			                          : fn(model.objective, margin, demand, sub, n, static_cast<idx_t>(ks[ki]));
			    margin_out[row] = a.captured_margin;
			    FlatVector::SetNull(model_vec, row, false);
			    model_out[row] = StringVector::AddString(model_vec, model.name);
			    listed_out[row].offset = offset;
			    listed_out[row].length = a.listed.size();
			    ListVector::Reserve(listed_vec, offset + a.listed.size());
			    auto child = duckdb_compat::FlatData<bool>(ListVector::GetEntry(listed_vec));
			    for (idx_t i = 0; i < a.listed.size(); i++) {
				    child[offset + i] = a.listed[i];
			    }
			    offset += a.listed.size();
			    // No member enumerates: heuristic, no bound.
			    PutCertificate(entries, row, Certificate::Heuristic(a.captured_margin));
		    }
		    duckdb_compat::MutableValidity(ListVector::GetEntry(listed_vec)).SetAllValid(offset);
		    ListVector::SetListSize(listed_vec, offset);
		    FinishResult(args, result);
	    });

	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of,
	                      {"margins", "base_demands", "substitution_matrix", "max_listed", "demand_on_delist"},
	                      {"optimize", "assortment"});
}

static void AddAssortmentFamily(ExtensionLoader &loader, const string &short_name, AssortmentMember fn,
                                const string &description, const string &example) {
	const string canonical = "anofox_optimize_" + short_name;
	AddAssortmentFunction(loader, canonical, fn, description, "anofox_optimize_" + example, "");
	AddAssortmentFunction(loader, "opt_" + short_name, fn, description, "opt_" + example, canonical);
}

void RegisterSelectionFunctions(ExtensionLoader &loader) {
	// ONE family, two economics. The two models take identical data and are
	// close to opposites, and nothing in the data says which one a caller
	// means (AGENTS.md: a family must name its objective). Until #39 they were
	// two families with identical signatures, and a live search called the
	// wrong one in 6 of 6 runs. Now the economics is a required argument, and
	// the description states both models in full.
	const string shape =
	    " MODEL: CANNIBALIZE (demand_on_delist := 'cannibalize') — each listed product earns margin * "
	    "(base_demand minus the demand the OTHER LISTED products take from it); listing near-duplicates destroys "
	    "value. MODEL: RECAPTURE (demand_on_delist := 'recapture') — each listed product keeps margin * "
	    "base_demand IN FULL and additionally earns the demand handed to it by DELISTED products, valued at the "
	    "LISTED product's own margin; a high-margin, low-demand product can be worth listing purely as a "
	    "recapture sink. The two models disagree, and optimizing the wrong one can score below the plain "
	    "margin*demand ranking, so demand_on_delist is required and has no default; it is matched ignoring case "
	    "and surrounding blanks, anything else is an error, and the result echoes it."
	    " Takes margins and base_demands (one per product) plus the substitution matrix "
	    "flattened ROW-MAJOR — substitution[j*n+i] is the fraction of product j's demand "
	    "that moves to product i — a shelf limit and demand_on_delist. Returns a boolean per product, "
	    "the captured margin under the chosen model and demand_on_delist. The result ends with guarantee, bound "
	    "and gap: no member proves optimality or computes a bound, so guarantee is always 'heuristic' and bound "
	    "and gap are NULL.";
	const string ex = "([5.0,4.0],[100.0,90.0],[0.0,0.6,0.6,0.0], 2, 'cannibalize')";

	AddAssortmentFamily(loader, "assortment_top_margin", TopMargin,
	                    "Lists the top products by standalone margin*demand, IGNORING where demand moves: "
	                    "under 'cannibalize' it overstates its own result whenever listed products substitute "
	                    "for each other, under 'recapture' it never lists a small-demand product that would soak "
	                    "up orphaned demand at a high margin. The obvious rule, included so a search has "
	                    "something to beat." + shape,
	                    "assortment_top_margin" + ex);
	AddAssortmentFamily(loader, "assortment_greedy_marginal", GreedyMarginal,
	                    "Lists products one at a time, each time adding whichever raises the TOTAL captured "
	                    "margin most under the chosen model, given the products already listed. Stops early "
	                    "when no addition helps, even below the shelf limit." + shape,
	                    "assortment_greedy_marginal" + ex);
	AddAssortmentFamily(loader, "assortment_local_search", SelectionLocalSearch,
	                    "Greedy marginal, then swaps a listed product for an unlisted one "
	                    "while that raises captured margin. Escapes the greedy ordering, at "
	                    "O(n^2) evaluations per improving pass, but stops at a local optimum." + shape,
	                    "assortment_local_search" + ex);
	AddAssortmentFamily(loader, "assortment_best_of", BestOfAssortment,
	                    "Runs every assortment algorithm in this family under the chosen model and returns "
	                    "whichever captured the most margin." + shape,
	                    "assortment_best_of" + ex);

	const string pshape =
	    " Takes expected_returns (one per asset) and the covariance matrix flattened "
	    "ROW-MAJOR, a maximum number of holdings, and a per-asset weight cap. Weights "
	    "sum to 1 over the chosen assets. Returns the weight vector, expected return, "
	    "volatility and Sharpe ratio (return/volatility). The result ends with guarantee, bound and gap: no "
	    "member proves optimality or computes a bound on Sharpe, so guarantee is always 'heuristic' and bound "
	    "and gap are NULL.";
	const string pex = "([0.12,0.10,0.10],[0.04,0.036,-0.01,0.036,0.04,-0.01,-0.01,-0.01,0.04], 2, 0.6)";

	AddPortfolioFamily(loader, "portfolio_top_return", TopReturnEqualWeight,
	                   "Picks the highest-expected-return assets up to the holding limit and "
	                   "weights them EQUALLY, ignoring covariance entirely — so it will "
	                   "happily buy assets that all move together. The naive rule, included "
	                   "so a search has something to beat." + pshape,
	                   "portfolio_top_return" + pex);
	AddPortfolioFamily(loader, "portfolio_top_return_optimized", TopReturnOptimised,
	                   "Picks the highest-expected-return assets up to the holding limit, then "
	                   "OPTIMISES THE WEIGHTS on that fixed set by projected gradient ascent "
	                   "on Sharpe. Better than equal weighting, but still cannot choose a "
	                   "lower-return asset that would diversify." + pshape,
	                   "portfolio_top_return_optimized" + pex);
	AddPortfolioFamily(loader, "portfolio_greedy_sharpe", GreedySharpe,
	                   "Grows the holding set one asset at a time, each time adding whichever "
	                   "most improves Sharpe AFTER re-optimizing the weights — so it can pick "
	                   "a lower-return asset because it diversifies — then SWAPS held assets "
	                   "for unheld ones while that improves Sharpe, which is what lets it "
	                   "choose a different set when the holding limit leaves no room to grow. "
	                   "The member that actually uses the covariance to choose WHICH assets, "
	                   "not just how much of them." + pshape,
	                   "portfolio_greedy_sharpe" + pex);
	AddPortfolioFamily(loader, "portfolio_best_of", BestOfPortfolio,
	                   "Runs every portfolio algorithm in this family and returns whichever "
	                   "achieved the highest Sharpe ratio." + pshape,
	                   "portfolio_best_of" + pex);
}

} // namespace duckdb
